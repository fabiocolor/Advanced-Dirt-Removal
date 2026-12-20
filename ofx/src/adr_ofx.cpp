// Advanced Dirt Removal: OFX image-effect adapter for the linked engine
// (Metal, CUDA, OpenCL or CPU). Fetches temporal source frames from the host,
// streams them through the engine and writes the repaired frame.
#include <cctype>
#include "ofxImageEffect.h"
#include "ofxProperty.h"
#include "ofxTimeLine.h"
#include "ofxProgress.h"
#include "adr/adr.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <future>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>
#include <filesystem>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sys/stat.h>
#include "../../engine/tools/sha256.h"
#include "diagnostic_log.h"
#include "ofxInteract.h"
#include "paint.h"
#include "paint_source.h"
#include "paint_input.h"
#include "paint_gl.h"
#include "paint_navigation.h"
#include "recovery_feedback.h"
#include "frame_cache.h"
#include "cadence.h"
#include "paint_cache.h"
#ifdef _WIN32
#include <process.h>
#include <direct.h>
#else
#include <unistd.h>
#endif
#ifndef ADR_PLUGIN_VERSION
#define ADR_PLUGIN_VERSION "dev"
#endif
// Side-by-side test builds can use another identity (-DADR_PLUGIN_ID=... -DADR_PLUGIN_LABEL=...).
#ifndef ADR_PLUGIN_ID
#define ADR_PLUGIN_ID "com.fabiocolor.advanceddirtremoval"
#endif
#ifndef ADR_PLUGIN_LABEL
#define ADR_PLUGIN_LABEL "Advanced Dirt Removal"
#endif
#ifndef ADR_PLUGIN_VERSION_MINOR
#define ADR_PLUGIN_VERSION_MINOR 0
#endif
#ifndef ADR_SOURCE_REVISION
#define ADR_SOURCE_REVISION "unknown"
#endif
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#if ADR_HOST_METAL_TRANSPORT
#include "host_metal.h"
#elif ADR_HOST_GPU_TRANSPORT
#include "host_gpu.h"
#endif
namespace {
OfxHost* host=nullptr;
OfxImageEffectSuiteV1* fx=nullptr;
OfxPropertySuiteV1* prop=nullptr;
OfxParameterSuiteV1* params=nullptr;
OfxMessageSuiteV1* messages=nullptr;
OfxMessageSuiteV2* persistentMessages=nullptr;
OfxInteractSuiteV1* interacts=nullptr;
OfxTimeLineSuiteV1* timeline=nullptr;  // stroke navigation moves the playhead (optional)  // viewer painting (Resolve only)
OfxProgressSuiteV1* progressV1=nullptr;
OfxProgressSuiteV2* progressV2=nullptr;
std::mutex mutex;
std::mutex liveInstancesMutex;
std::set<OfxImageEffectHandle> liveInstances;
#if ADR_HOST_METAL_TRANSPORT
// Image fetches (including recovery and prefetch) execute on the host render
// thread. Nested upstream renders restore its previous transport context.
thread_local void* hostMetalQueue=nullptr;
struct HostMetalScope {
 void* previous=hostMetalQueue;
 explicit HostMetalScope(OfxPropertySetHandle in) {
  int enabled=0;prop->propGetInt(in,"OfxImageEffectPropMetalEnabled",0,&enabled);
  hostMetalQueue=nullptr;
  if(enabled) {
   void* queue=nullptr;
   if(prop->propGetPointer(in,"OfxImageEffectPropMetalCommandQueue",0,&queue)!=kOfxStatOK||!queue) {
    hostMetalQueue=previous;
    throw std::runtime_error("Metal host transport: missing render command queue");
   }
   hostMetalQueue=queue;
  }
 }
 ~HostMetalScope(){hostMetalQueue=previous;}
};
#endif
#if ADR_HOST_GPU_TRANSPORT
struct HostGpuScope:adr_host::GpuScope {
 struct Request {adr_host::GpuBackend backend;void* queue;};
 static Request request(OfxPropertySetHandle in){
  int cuda=0,cl=0,metal=0;
  prop->propGetInt(in,"OfxImageEffectPropCudaEnabled",0,&cuda);
  prop->propGetInt(in,"OfxImageEffectPropOpenCLEnabled",0,&cl);
  prop->propGetInt(in,"OfxImageEffectPropMetalEnabled",0,&metal);
  if(metal||(cuda&&cl))throw std::runtime_error("Unsupported or conflicting host GPU transport request");
  void* queue=nullptr;
  if(cuda||cl){const char* key=cuda?"OfxImageEffectPropCudaStream":"OfxImageEffectPropOpenCLCommandQueue";
   if(prop->propGetPointer(in,key,0,&queue)!=kOfxStatOK||(cl&&!queue))throw std::runtime_error("GPU host transport: missing host stream/queue");}
  return {cuda?adr_host::GpuBackend::Cuda:cl?adr_host::GpuBackend::OpenCL:adr_host::GpuBackend::Cpu,queue};
 }
 explicit HostGpuScope(Request r):adr_host::GpuScope(r.backend,r.queue){}
 explicit HostGpuScope(OfxPropertySetHandle in):HostGpuScope(request(in)){}
};
#endif
// Instance actions and other instances' lifecycle actions can overlap. Protect
// only set membership here; never hold this lock while calling the host/log.
bool isLiveInstance(OfxImageEffectHandle e){std::lock_guard<std::mutex> guard(liveInstancesMutex);return liveInstances.count(e)!=0;}
void trackInstance(OfxImageEffectHandle e){std::lock_guard<std::mutex> guard(liveInstancesMutex);liveInstances.insert(e);}
void untrackInstance(OfxImageEffectHandle e){std::lock_guard<std::mutex> guard(liveInstancesMutex);liveInstances.erase(e);}
struct Error:std::runtime_error { OfxStatus status; Error(OfxStatus s,const std::string&m):std::runtime_error(m),status(s){} };
void require(bool ok,const std::string&m,OfxStatus s=kOfxStatErrFormat){if(!ok)throw Error(s,std::string(m)+" (OFX status="+std::to_string(s)+")");}
// Literal guard messages must not construct a temporary std::string per pixel.
// Build the identical diagnostic only on failure; dynamic strings retain their overload.
void require(bool ok,const char*m,OfxStatus s=kOfxStatErrFormat){if(!ok)throw Error(s,std::string(m)+" (OFX status="+std::to_string(s)+")");}
void check(OfxStatus s,const char*m){if(s!=kOfxStatOK)throw Error(s,std::string(m)+" (OFX status="+std::to_string(s)+")");}
void releaseHostImage(OfxPropertySetHandle image){
 const auto status=fx->clipReleaseImage(image);
#if ADR_HOST_GPU_TRANSPORT
 adr_host::gpuHostReleaseStatus(status);
#else
 (void)status;
#endif
}
std::string str(OfxPropertySetHandle p,const char*k){char*v=nullptr;check(prop->propGetString(p,k,0,&v),k);return v?v:"";}
int integer(OfxPropertySetHandle p,const char*k,int i=0){int v=0;check(prop->propGetInt(p,k,i,&v),k);return v;}
double number(OfxPropertySetHandle p,const char*k,int i=0){double v=0;check(prop->propGetDouble(p,k,i,&v),k);require(std::isfinite(v),std::string("nonfinite property ")+k);return v;}
void si(OfxPropertySetHandle p,const char*k,int v){check(prop->propSetInt(p,k,0,v),k);}
void ss(OfxPropertySetHandle p,const char*k,const char*v,int i=0){check(prop->propSetString(p,k,i,v),k);}
OfxPropertySetHandle properties(OfxImageEffectHandle e){OfxPropertySetHandle p;check(fx->getPropertySet(e,&p),"effect properties");return p;}
int frameTime(OfxPropertySetHandle p){double t=number(p,kOfxPropTime);require(t==std::round(t)&&std::abs(t)<=1e9,"fractional frame times are unsupported");return int(t);}
// GetFramesNeeded only guarantees time. Without an optional scale, declare
// conservative temporal dependencies so later proxy renders may fetch them.
bool nativeScale(OfxPropertySetHandle p){double x=0,y=0;return prop->propGetDouble(p,kOfxImageEffectPropRenderScale,0,&x)==kOfxStatOK&&prop->propGetDouble(p,kOfxImageEffectPropRenderScale,1,&y)==kOfxStatOK&&x==1.&&y==1.;}
void scaleOne(OfxPropertySetHandle p){double x=number(p,kOfxImageEffectPropRenderScale,0),y=number(p,kOfxImageEffectPropRenderScale,1);require(x==1.&&y==1.,"proxy/renderScale other than 1 is unsupported ("+std::to_string(x)+","+std::to_string(y)+")");}
float decodeShort(uint16_t value){return float(value)/65535.f;}
uint16_t encodeShort(float value){
 require(std::isfinite(value),"nonfinite Short output");
 double scaled=std::clamp(double(value),0.,1.)*65535.;
 double lower=std::floor(scaled),fraction=scaled-lower;
 uint32_t rounded=uint32_t(lower);
 if(fraction>.5||(fraction==.5&&(rounded&1)))++rounded;
 return uint16_t(rounded);
}
// IEEE 754 binary16 transport; bit operations make rounding independent of
// the host's floating-point rounding mode. No [0,1] clamp is applied to HALF.
enum class PixelDepth {Float, Half, Short};
float decodeHalf(uint16_t value){
 uint32_t sign=uint32_t(value&0x8000u)<<16,exponent=(value>>10)&31u,mantissa=value&1023u,bits=sign;
 require(exponent!=31u,"nonfinite Half input");
 if(exponent){bits|=(exponent+112u)<<23;bits|=mantissa<<13;}
 else if(mantissa){int power=-14;while(!(mantissa&1024u)){mantissa<<=1;--power;}bits|=uint32_t(power+127)<<23;bits|=(mantissa&1023u)<<13;}
 float result;std::memcpy(&result,&bits,4);return result;
}
uint16_t encodeHalf(float value){
 require(std::isfinite(value),"nonfinite Half output");
 uint32_t bits;std::memcpy(&bits,&value,4);uint16_t sign=uint16_t((bits>>16)&0x8000u);
 uint32_t magnitude=bits&0x7fffffffu,mantissa=magnitude&0x7fffffu;
 if(magnitude==0)return sign;
 int power=int(magnitude>>23)-127;
 if(power < -25)return sign;
 uint32_t rounded=0;
 if(power < -14){
  unsigned shift=unsigned(-power-1);uint32_t significand=0x800000u|mantissa;
  rounded=significand>>shift;uint32_t remainder=significand&((1u<<shift)-1u),tie=1u<<(shift-1u);
  if(remainder>tie||(remainder==tie&&(rounded&1u)))++rounded;
  return uint16_t(sign|rounded); // A rounded subnormal may become 0x0400.
 }
 require(power<=15,"Half output exceeds finite binary16 range");
 uint32_t exponent=uint32_t(power+15);rounded=mantissa>>13;uint32_t remainder=mantissa&8191u;
 if(remainder>4096u||(remainder==4096u&&(rounded&1u)))++rounded;
 if(rounded==1024u){rounded=0;++exponent;}
 require(exponent<31u,"Half output rounds to infinity");
 return uint16_t(sign|(exponent<<10)|rounded);
}
// Whole-shot passes in Resolve run on its UI thread, outside any render. Inside
// one render Resolve keeps every frame fetched on the GPU until the render ends;
// when that memory runs out (about 220 frames at 2K on a 24 GB card) it returns
// the frame being rendered instead of the frame asked for. Fetches made on the UI
// thread are host images, released one by one. This flag marks such a pass.
thread_local bool uiFetch=false;
struct UiFetchScope {
 bool previous;
 UiFetchScope():previous(uiFetch){uiFetch=true;}
 ~UiFetchScope(){uiFetch=previous;}
 UiFetchScope(const UiFetchScope&)=delete;
};
struct Image {
 OfxPropertySetHandle handle=nullptr; char*data=nullptr; std::array<int,4>b{};int stride=0,channels=0,sampleBytes=0;PixelDepth depth=PixelDepth::Float;bool premult=false;
 void* rawGpuPtr=nullptr; size_t rawGpuBytes=0;
#if ADR_HOST_METAL_TRANSPORT
 std::unique_ptr<adr_host::MetalImage> metalImage;
#elif ADR_HOST_GPU_TRANSPORT
 std::unique_ptr<adr_host::GpuImage> gpuImage;
#endif
 Image(OfxImageClipHandle clip,int t,OfxImageEffectHandle=nullptr,const char*role="probe",bool preview=false,const OfxRectD* region=nullptr,bool deferStage=false){
#if ADR_HOST_GPU_TRANSPORT
  adr_host::HostContextScope hostContext;
#endif
  // Outside a render the host needs the region: ask for the whole frame.
  OfxRectD wholeFrame{};
  if(uiFetch&&!region){check(fx->clipGetRegionOfDefinition(clip,t,&wholeFrame),"source region");region=&wholeFrame;}
  if(auto status=fx->clipGetImage(clip,t,region,&handle);status!=kOfxStatOK)throw Error(status,std::string("host failed to provide required in-range image: ")+role+" frame "+std::to_string(t)+" (OFX status="+std::to_string(status)+")");
  try {
   require(handle,"null host image");
   auto token=str(handle,kOfxImageEffectPropPixelDepth);require(token==kOfxBitDepthFloat||token==kOfxBitDepthHalf||token==kOfxBitDepthShort,"Float, Half or unsigned Short RGB/RGBA required");depth=token==kOfxBitDepthFloat?PixelDepth::Float:token==kOfxBitDepthHalf?PixelDepth::Half:PixelDepth::Short;sampleBytes=depth==PixelDepth::Float?4:2;
   auto c=str(handle,kOfxImageEffectPropComponents);channels=c==kOfxImageComponentRGB?3:c==kOfxImageComponentRGBA?4:0;require(channels,"RGB/RGBA required");
   premult=channels==4&&str(handle,kOfxImageEffectPropPreMultiplication)==kOfxImagePreMultiplied;
   try{if(!preview)scaleOne(handle);else{double sx=number(handle,kOfxImageEffectPropRenderScale,0),sy=number(handle,kOfxImageEffectPropRenderScale,1);require(sx>0&&sx<=1&&sy>0&&sy<=1,"Invalid preview image scale");}}catch(const std::exception&ex){throw std::runtime_error(std::string(role)+" image: "+ex.what());}auto field=str(handle,kOfxImagePropField);
   // Some hosts label progressive full frames "Both"; accept that only when the clip itself is progressive.
   if(field!=kOfxImageFieldNone){OfxPropertySetHandle cp=nullptr;check(fx->clipGetPropertySet(clip,&cp),"image clip fields");auto order=str(cp,kOfxImageClipPropFieldOrder);require((field.empty()||field==kOfxImageFieldBoth)&&order==kOfxImageFieldNone,"Fielded image unsupported: image="+field+", clip="+order);}

   // Any pixel aspect: the effect works on the stored pixel grid (PAL/NTSC SD, anamorphic scans).
   check(prop->propGetIntN(handle,kOfxImagePropBounds,4,b.data()),"image bounds");stride=integer(handle,kOfxImagePropRowBytes);
   void*p=nullptr;check(prop->propGetPointer(handle,kOfxImagePropData,0,&p),"image pixels");data=static_cast<char*>(p);
   require(data&&b[2]>b[0]&&b[3]>b[1]&&int64_t(b[2])-b[0]<=16384&&int64_t(b[3])-b[1]<=16384,"invalid image bounds/data");
   require(std::abs(int64_t(stride))>=int64_t(width())*channels*sampleBytes,"insufficient rowBytes");
   std::array<int,4>rod{};check(prop->propGetIntN(handle,kOfxImagePropRegionOfDefinition,4,rod.data()),"image RoD");require(rod==b,"full-frame host images required");
#if ADR_HOST_METAL_TRANSPORT
   if(hostMetalQueue) {
    require(stride>0,"Metal host transport requires positive rowBytes");
    const size_t bytes=size_t(height()-1)*size_t(stride)+size_t(width())*channels*sampleBytes;
    rawGpuPtr=data;rawGpuBytes=bytes;
    if(!deferStage||depth!=PixelDepth::Float||(stride&3)!=0) {
     metalImage=adr_host::stageMetalImage(hostMetalQueue,data,bytes,std::strcmp(role,"output")!=0);
     data=metalImage->data();
    }
   }
#elif ADR_HOST_GPU_TRANSPORT
   if(adr_host::gpuTransportActive()){
    require(stride>0,"GPU host transport requires positive rowBytes");
    const size_t bytes=size_t(height()-1)*size_t(stride)+size_t(width())*channels*sampleBytes;
    rawGpuPtr=data;rawGpuBytes=bytes;
    if(!deferStage||depth!=PixelDepth::Float||(stride&3)!=0){
     gpuImage=adr_host::stageGpuImage(data,bytes,std::strcmp(role,"output")!=0);data=gpuImage->data();
    }
   }
#else
   (void)deferStage;
#endif
  }catch(...){if(handle)releaseHostImage(handle);handle=nullptr;throw;}
 }
 void ensureStaged(bool download) {
#if ADR_HOST_METAL_TRANSPORT
  if(rawGpuPtr&&!metalImage&&hostMetalQueue) {
   metalImage=adr_host::stageMetalImage(hostMetalQueue,rawGpuPtr,rawGpuBytes,download);
   data=metalImage->data();
  }
#elif ADR_HOST_GPU_TRANSPORT
  if(rawGpuPtr&&!gpuImage&&adr_host::gpuTransportActive()) {
   gpuImage=adr_host::stageGpuImage(rawGpuPtr,rawGpuBytes,download);
   data=gpuImage->data();
  }
#else
  (void)download;
#endif
 }
 ~Image(){
#if ADR_HOST_GPU_TRANSPORT
  // Destruction cannot throw while unwinding an acquisition/render error.
  try{adr_host::HostContextScope hostContext;if(handle)releaseHostImage(handle);}catch(...){if(handle)releaseHostImage(handle);}
#else
  if(handle)releaseHostImage(handle);
#endif
 } Image(const Image&)=delete;
 int width()const{return b[2]-b[0];}int height()const{return b[3]-b[1];}
 char*row(int topdown)const{return data+int64_t(height()-1-topdown)*stride;}
 char*sample(int x,int y,int c)const{return row(y)+(int64_t(x)*channels+c)*sampleBytes;}
 float read(int x,int y,int c)const{if(sampleBytes==4){float v;std::memcpy(&v,sample(x,y,c),4);return v;}uint16_t v;std::memcpy(&v,sample(x,y,c),2);return depth==PixelDepth::Half?decodeHalf(v):decodeShort(v);}
 bool opaque(int x,int y)const{if(sampleBytes==4)return read(x,y,3)==1.f;uint16_t v;std::memcpy(&v,sample(x,y,3),2);return v==(depth==PixelDepth::Half?0x3c00u:65535u);}
 void write(int x,int y,int c,float v)const{if(sampleBytes==4)std::memcpy(sample(x,y,c),&v,4);else{auto q=depth==PixelDepth::Half?encodeHalf(v):encodeShort(v);std::memcpy(sample(x,y,c),&q,2);}}
 void publish(const std::array<int,4>& window) {
#if ADR_HOST_METAL_TRANSPORT
  if(metalImage) {
   const size_t start=size_t(window[1]-b[1])*size_t(stride)+size_t(window[0]-b[0])*channels*sampleBytes;
   metalImage->uploadRows(start,size_t(stride),size_t(window[2]-window[0])*channels*sampleBytes,size_t(window[3]-window[1]));
  }
#elif ADR_HOST_GPU_TRANSPORT
  if(gpuImage){
   const size_t start=size_t(window[1]-b[1])*size_t(stride)+size_t(window[0]-b[0])*channels*sampleBytes;
   gpuImage->uploadRows(start,size_t(stride),size_t(window[2]-window[0])*channels*sampleBytes,size_t(window[3]-window[1]));
  }
#else
  (void)window;
#endif
 }
};
struct Control {const char*name;const char*label;bool boolean;double initial,maximum;int minimum=0;const char*const* choices=nullptr;bool integral=false;const char*hint=nullptr;const char*group=nullptr;};
const char*const analyseChoices[]={"Luma","RGB"};
const char*const shotChoices[]={"Off","Guard","Skip"};
// UI order and groups. Names are stable identifiers saved in host projects; labels may change.
// Core everyday controls sit in "cleaning_group"; expert tuning sits in "advanced_cleaning_group".
struct Group {const char*name;const char*label;};
[[maybe_unused]] const Group groups[]={{"cleaning_group","Cleaning"},{"advanced_cleaning_group","Advanced cleaning"}};
const Control controls[]={
 {"enabled","Enabled",true,1,1,0,nullptr,false,"Off passes the source through unchanged.",nullptr},
 {"analyse","Analyse",false,0,1,0,analyseChoices,true,"Luma finds spots in brightness; RGB also finds spots that differ only in colour.","cleaning_group"},
 {"remove_dark","Remove dark spots",true,1,1,0,nullptr,false,"Repair spots darker than their surroundings (dust on a print, emulsion specks).","advanced_cleaning_group"},
 {"remove_light","Remove light spots",true,1,1,0,nullptr,false,"Repair spots brighter than their surroundings (dirt on a negative, scratches through to the base).","advanced_cleaning_group"},
 {"sensitivity","Sensitivity",false,.75,1,0,nullptr,false,"How aggressively temporary spots are treated as dirt. Raise if dirt remains; lower if real detail is touched.","cleaning_group"},
 {"extra_sensitivity","Extra sensitivity",true,0,1,0,nullptr,false,"For heavily damaged material: drop detail preservation wherever enough neighbouring frames agree. Can remove real detail.","advanced_cleaning_group"},
 {"analysis_detail","Analysis detail",false,.5,1,0,nullptr,false,"Balance of fine versus coarse analysis when separating dirt from grain and noise.","advanced_cleaning_group"},
 {"limit_spot_size","Limit spot size",true,0,1,0,nullptr,false,"Ignore spots larger than Largest spot.","advanced_cleaning_group"},
 {"largest_spot","Largest spot (px)",false,25,256,1,nullptr,true,"Largest spot diameter repaired when Limit spot size is on.","advanced_cleaning_group"},
 {"extended_range","Extended-range input",true,0,1,0,nullptr,false,"Analyse values below 0 or above 1 (scene-referred or log-to-linear material) instead of the normal display range.","advanced_cleaning_group"},
 {"repair_amount","Repair amount",false,1,2,0,nullptr,false,"How strongly detected spots are replaced from neighbouring frames.","advanced_cleaning_group"},
 {"blend_repairs","Blend repairs",true,1,1,0,nullptr,false,"Soften the edges of repairs so they blend with grain.","advanced_cleaning_group"},
 {"blend_amount","Blend amount",false,.5,1,0,nullptr,false,"How much repair edges are softened.","advanced_cleaning_group"},
 {"motion_guard","Motion guard",false,.25,1,0,nullptr,false,"Protect moving detail from being mistaken for dirt. Higher protects more and cleans less in motion.","cleaning_group"},
 {"shot_changes","Shot changes",false,1,2,0,shotChoices,true,"Frames from another shot are never used for repair. Off: no extra care. Guard: repair frames next to a shot change more cautiously. Skip: leave frames next to a shot change unrepaired.","advanced_cleaning_group"},
 {"shot_guard","Shot-change guard",false,.75,1,0,nullptr,false,"How cautious Guard is next to a shot change.","advanced_cleaning_group"},
 {"flash_guard","Flash guard",true,0,1,0,nullptr,false,"Leave frames detected as single-frame flashes unrepaired.","advanced_cleaning_group"},
 {"detail_guard","Detail guard (high frequency)",true,0,1,0,nullptr,false,"Fast automatic detail protection: checks repaired spots in high frequency against neighbouring frames and puts back real grain, edges and highlights. Works live with no pre-calculation. Leave off on stain-damaged colour negative.","cleaning_group"}};
bool isExtraParam(const char*name);
// ADR_HASH_LOG=<folder>: append the SHA-256 of every float32 RGB frame handed to and returned
// by the engine (top-down, interleaved), so a render in any host, including GUI-only ones, can be
// checked against adr_bench afterwards. Off unless the variable is set.
const char* hashLogDir(){static const char* d=std::getenv("ADR_HASH_LOG");return d&&*d?d:nullptr;}
void hashLog(const std::string& line){
 static std::mutex m;std::lock_guard<std::mutex> l(m);
#ifdef _WIN32
 static const std::string path=std::string(hashLogDir())+"/adr-hashes-"+std::to_string(_getpid())+".log";
#else
 static const std::string path=std::string(hashLogDir())+"/adr-hashes-"+std::to_string(getpid())+".log";
#endif
 if(FILE*f=std::fopen(path.c_str(),"a")){std::fputs((line+"\n").c_str(),f);std::fclose(f);}
}
// ADR_DUMP_DIR=<folder> (diagnostic, with the hash log): also write each logged frame as raw
// float32 RGB, <what>-<frame>.f32, so a host's delivered input can be replayed through the engine.
const char* dumpDir(){static const char* d=std::getenv("ADR_DUMP_DIR");return d&&*d?d:nullptr;}
void hashFrame(const char* what,int frame,const float* rgb,size_t samples){
 if(!hashLogDir())return;
 adr_tools::Sha256 s;s.update(rgb,samples*sizeof(float));hashLog(std::string(what)+" "+std::to_string(frame)+" "+s.hex());
 if(dumpDir()){
  char name[32];std::snprintf(name,sizeof name,"/%s-%05d.f32",what,frame);
  if(FILE*f=std::fopen((std::string(dumpDir())+name).c_str(),"wb")){std::fwrite(rgb,sizeof(float),samples,f);std::fclose(f);}
 }
}
// One process-wide GPU context, shared by every instance. Renders are already
// serialized by the plugin lock; the context also locks internally.
adr_context* engineContext=nullptr;
std::string engineBackend;
// Persistent worker pool for row-parallel host image conversion (avoids per-frame thread creation).
struct RowPool {
 std::mutex lock;
 std::condition_variable cv,doneCv;
 std::vector<std::thread> workers;
 std::function<void(int,int)> task;
 int height=0,threads=1,generation=0,remaining=0;
 bool stop=false;
 RowPool() {
  threads=std::max(1,std::min<int>(16,int(std::thread::hardware_concurrency())));
  workers.reserve(size_t(threads-1));
  for(int id=1;id<threads;++id) {
   workers.emplace_back([this,id]{
    int seen=0;
    for(;;) {
     std::function<void(int,int)> fn;
     int h=0,n=1;
     {
      std::unique_lock<std::mutex> ul(lock);
      cv.wait(ul,[&]{return stop||generation!=seen;});
      if(stop)return;
      seen=generation;fn=task;h=height;n=threads;
     }
     const int step=(h+n-1)/n,a=id*step,b=std::min(h,a+step);
     if(a<b)fn(a,b);
     std::lock_guard<std::mutex> g(lock);
     if(--remaining==0)doneCv.notify_one();
    }
   });
  }
 }
 ~RowPool() {
  {std::lock_guard<std::mutex> g(lock);stop=true;}
  cv.notify_all();
  for(auto& t:workers)if(t.joinable())t.join();
 }
 void run(int h,const std::function<void(int,int)>& fn) {
  if(threads==1||h<64){fn(0,h);return;}
  std::unique_lock<std::mutex> ul(lock);
  // Nested or concurrent calls fall back inline so we never deadlock on the shared pool.
  if(remaining>0){ul.unlock();fn(0,h);return;}
  task=fn;height=h;remaining=threads-1;++generation;
  ul.unlock();
  cv.notify_all();
  const int step=(h+threads-1)/threads;
  fn(0,std::min(h,step));
  ul.lock();
  doneCv.wait(ul,[&]{return remaining==0;});
  task=nullptr;
 }
};
RowPool& rowPool(){static RowPool pool;return pool;}
template<class F> void parallelRows(int h,F f){
 if(h<64){f(0,h);return;}
 rowPool().run(h,[&](int a,int b){f(a,b);});
}
// Reusable float-vector pool so 150 MB 4K frames recycle already-faulted pages
// instead of hitting OS VirtualAlloc/VirtualFree page faults every frame.
struct FloatPool {
 std::mutex lock;
 std::vector<std::vector<float>> entries;
 size_t totalBytes=0;
 static constexpr size_t kMaxBytes=1024u*1024u*1024u;
 static constexpr size_t kMaxEntries=6;
 std::vector<float> acquire(size_t n) {
  std::vector<float> v;
  {
   std::lock_guard<std::mutex> g(lock);
   size_t bestIdx=entries.size(),bestCap=std::numeric_limits<size_t>::max();
   for(size_t k=0;k<entries.size();++k) {
    const size_t cap=entries[k].capacity();
    if(cap>=n&&cap<=n*2+65536&&cap<bestCap){bestCap=cap;bestIdx=k;}
   }
   if(bestIdx<entries.size()) {
    v=std::move(entries[bestIdx]);
    totalBytes-=v.capacity()*sizeof(float);
    entries.erase(entries.begin()+ptrdiff_t(bestIdx));
   }
  }
  v.resize(n);
  return v;
 }
 void release(std::vector<float>&& v) {
  const size_t capBytes=v.capacity()*sizeof(float);
  if(capBytes<65536||capBytes>kMaxBytes)return;
  std::lock_guard<std::mutex> g(lock);
  while((totalBytes+capBytes>kMaxBytes||entries.size()>=kMaxEntries)&&!entries.empty()) {
   totalBytes-=entries.front().capacity()*sizeof(float);
   entries.erase(entries.begin());
  }
  totalBytes+=capBytes;
  entries.push_back(std::move(v));
 }
 void clear() {
  std::lock_guard<std::mutex> g(lock);
  entries.clear();totalBytes=0;
 }
};
const std::shared_ptr<FloatPool>& floatPool(){static auto p=std::make_shared<FloatPool>();return p;}
frame_cache::Cache::Frame makeRecycledFrame(std::vector<float>&& v) {
 std::weak_ptr<FloatPool> wp=floatPool();
 auto* raw=new std::vector<float>(std::move(v));
 return std::shared_ptr<const std::vector<float>>(raw,[wp](const std::vector<float>* ptr) {
  if(auto sp=wp.lock()){auto* mut=const_cast<std::vector<float>*>(ptr);sp->release(std::move(*mut));}
  delete ptr;
 });
}
// Persistent 1-slot worker thread so sequential renders overlap adr_sequence_pull
// with host prefetch without spawning/joining an OS thread every frame.
struct PullWorker {
 std::mutex lock;
 std::condition_variable cv,doneCv;
 std::thread worker;
 std::function<int()> fn;
 int result=0;
 std::exception_ptr ex;
 bool busy=false,stop=false,started=false;
 void start(std::function<int()> job) {
  std::unique_lock<std::mutex> ul(lock);
  if(!started) {
   started=true;
   worker=std::thread([this]{
    for(;;) {
     std::function<int()> cur;
     {
      std::unique_lock<std::mutex> wl(lock);
      cv.wait(wl,[&]{return stop||busy;});
      if(stop)return;
      cur=std::move(fn);
     }
     int r=0;std::exception_ptr e;
     try{r=cur();}catch(...){e=std::current_exception();}
     {
      std::lock_guard<std::mutex> g(lock);
      result=r;ex=e;busy=false;
     }
     doneCv.notify_one();
    }
   });
  }
  fn=std::move(job);ex=nullptr;busy=true;
  ul.unlock();
  cv.notify_one();
 }
 int wait() {
  std::unique_lock<std::mutex> ul(lock);
  doneCv.wait(ul,[&]{return !busy;});
  auto e=ex;ex=nullptr;
  int r=result;
  ul.unlock();
  if(e)std::rethrow_exception(e);
  return r;
 }
 ~PullWorker() {
  if(!started)return;
  {std::lock_guard<std::mutex> g(lock);stop=true;}
  cv.notify_all();
  if(worker.joinable())worker.join();
 }
};
inline bool finiteBits(float v){uint32_t b;std::memcpy(&b,&v,4);return (b&0x7f800000u)!=0x7f800000u;}
// ADR_TRACE=<file>: append one line per render request
// (instance, time, live sequence position, action, milliseconds).
void trace(const void* instance,int time,int live,const char* what,double ms,double fetch=0,double engine=0){
 static const char* path=std::getenv("ADR_TRACE");if(!path||!*path)return;
 static std::mutex m;std::lock_guard<std::mutex> g(m);
 if(FILE* f=std::fopen(path,"a")){std::fprintf(f,"%p %d %d %s %.2f fetch=%.2f engine=%.2f\n",instance,time,live,what,ms,fetch,engine);std::fclose(f);}
}
std::mutex contextMutex;
adr_context* context(){
 std::lock_guard<std::mutex> guard(contextMutex);
 if(engineContext)return engineContext;
 const char*choice=std::getenv("ADR_BACKEND");
 char error[1024]={};
 const auto t0=std::chrono::steady_clock::now();
 if(choice&&*choice)engineContext=adr_context_create(choice,error,sizeof(error));
 else{
  // "auto", one backend at a time in the engine's own order, so the log records why each one was skipped.
  for(const char*backend:{"metal","cuda","opencl","cpu"}){
   error[0]=0;engineContext=adr_context_create(backend,error,sizeof(error));
   if(engineContext)break;
   if(std::strstr(error,"not built"))continue;
   adrlog::info(std::string("GPU backend ")+backend+" unavailable: "+error);
  }
 }
 if(!engineContext){adrlog::error(std::string("no usable GPU or CPU backend: ")+error);require(false,std::string("Advanced Dirt Removal could not start a GPU or CPU engine: ")+error,kOfxStatFailed);}
 engineBackend=std::string(adr_context_backend(engineContext))+" / "+adr_context_device_name(engineContext);
 if(!std::strcmp(adr_context_backend(engineContext),"cpu"))adrlog::warn("no usable GPU: running on the CPU, which is much slower (set ADR_BACKEND to choose a backend)");
 adrlog::info("GPU: "+engineBackend+" (requested "+(choice&&*choice?choice:"auto")+", ready in "+std::to_string(int(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count()))+" ms); CPU table "+(adr_reciprocal_table()?adr_reciprocal_table():"?"));
 return engineContext;
}
struct CleaningProfileUI {
 int previousMode=0,depth=0;
 bool modeChanged=false,userMode=false,controlsRestored=false,profilesRestored=false;
};
using GpuFramePtr=std::shared_ptr<adr_gpu_frame>;
inline GpuFramePtr makeGpuFrame(adr_gpu_frame* f){return GpuFramePtr(f,adr_gpu_frame_destroy);}
struct Instance {
 OfxImageClipHandle source=nullptr,output=nullptr,mask=nullptr,original=nullptr;
 std::map<std::string,OfxParamHandle> parameters;
 adr_sequence* sequence=nullptr;
 adr_history* history=nullptr; // motion-history checkpoints for key
 std::string key;            // controls, range and geometry of the live sequence
 int first=0;
 std::atomic<uint64_t> generation{0};
 std::map<int,uint64_t> sourcePrints; // validate local hits too, including after an upstream edit
 // Frames fetched ahead of the frame being rendered, by host time. When the host later
 // delivers a different picture at that time, its neighbouring frames depend on the
 // frame being rendered (Resolve does this for a clip whose frame rate differs from the
 // timeline), so every frame is cleaned from a window fetched during its own render.
 std::map<int,uint64_t> fetchedPrints;
 bool relativeNeighbours=false;
 int cachedFrame=std::numeric_limits<int>::min();
 std::atomic<int> frameW{0},frameH{0}; // last rendered size, so frames-needed can find a cached Spanish clean
 frame_cache::Cache::Frame cached;  // immutable shared output, top-down packed RGB
 GpuFramePtr cachedGpu;             // GPU-resident cleaned frame (lazily downloaded if CPU finishing needed)
 // Bounded per-node LRU window of cleaned frames, keyed by cleanKeyFor(...).
 // Protected by pinLock so GetFramesNeeded can inspect and pin cached frames
 // without taking the render lock.
 struct RecentEntry {uint64_t print=0;frame_cache::Cache::Frame frame;size_t bytes=0;uint64_t used=0;};
 std::map<std::string,RecentEntry> recent;
 struct RecentGpuEntry {uint64_t print=0;GpuFramePtr frame;size_t bytes=0;uint64_t used=0;};
 std::map<std::string,RecentGpuEntry> recentGpu;
 size_t recentGpuBytes=0;
 uint64_t recentClock=0;
 struct ProbCacheEntry {std::shared_ptr<const std::vector<uint8_t>> data;uint64_t used=0;};
 std::mutex probCacheLock;
 std::map<std::string,ProbCacheEntry> probCache;
 size_t probCacheBytes=0;
 uint64_t probCacheClock=0;
 std::atomic<size_t> recentBytes{0};  // this instance's share of the process-wide window budget
 void recentClear();
 // A cleaned frame that frames-needed promised to reuse ([t,t] declared),
 // held so eviction cannot leave the render without its frames.
 // Released by that frame's render or a purge; at most 8 (oldest evicted if
 // the host queries more without rendering).
 struct Pin {uint64_t print=0;frame_cache::Cache::Frame frame;uint64_t order=0;GpuFramePtr gpuFrame;};
 std::mutex pinLock;std::map<std::string,Pin> pins;uint64_t pinOrder=0;
 void clearPins(){std::lock_guard<std::mutex> g(pinLock);pins.clear();}
 paint::LayerCache paintLayers;
 paint_source::FrameCache originalSource;
 paint_source::PairCache preparedFrames;
 std::vector<float> scratch;
 std::vector<float> currentSourceBuf,rgbBuf,linBuf,encBuf,finishedBuf;
 std::vector<float> prefetch;  // next source frame, fetched while the GPU renders
 GpuFramePtr prefetchGpu;
 bool prefetchGpuAll10Bit=false;
 uint64_t prefetchPrint=0;
 int prefetchTime=std::numeric_limits<int>::min();
 std::string prefetchKey;
 PullWorker pullWorker;
 bool directGpuLogged=false;
 std::mutex lock;            // serializes this instance's actions
 std::string recoveryId,recoveryIdFor; // auto-recovery shot folder and what it was computed for
 std::mutex recoveryIdLock;           // a UI-thread calculation may read them beside a render
 // Repeated frames: the shot's grouping (cadence.h) and the settings it was
 // made for. Frames-needed reads it without the render lock: swapped atomically.
 // stale: Detect could not read the shot inside a render; shown as Off until
 // Detect runs again from the Inspector (see shotCadence).
 struct CadenceEntry{std::string key;cadence::Map map;bool stale=false;};
 std::shared_ptr<const CadenceEntry> cadenceCache;
 // UI callbacks must never wait for the render lock: fetching an image can
 // itself need the UI thread. Analysis requests/status cross that boundary
 // through atomics; host parameter writes stay in UI/interact callbacks.
 enum RecoveryState {Idle,Queued,Running,Complete,Cancelled,Failed};
 std::atomic<bool> calculateRequested{false},cancelCalculation{false};
 std::atomic<int> recoveryState{Idle},recoveryDone{0},recoveryTotal{0};
 std::atomic<double> recoverySeconds{0};
 std::atomic<int> recoveryPreviousAuto{0};
 std::atomic<bool> restoreAutoOnCancel{false};
 // Dirt check needs a whole-shot calculation that Resolve could not serve inside a render.
 std::atomic<bool> dirtCheckPending{false};
 std::shared_ptr<recovery_feedback::State> recoveryFeedback;
 std::shared_ptr<recovery_feedback::State> prepareFeedback;
 std::atomic<bool> prepareRequested{false};
 CleaningProfileUI cleaningProfile;  // UI callbacks only; saved values live in host parameters
 // Diagnostic log: instance number and the live sequence's statistics.
 int id=0;
 std::string label()const{return "instance #"+std::to_string(id);}
 int sharedReason=-1;  // last logged shared-cache decision
 int rendered=0,servedCached=0;double renderMs=0;float sourceMin=0,sourceMax=0;bool sourceSeen=false,flatWarned=false,rangeWarned=false,originalLogged=false,originalWarned=false;int comparedFrame=std::numeric_limits<int>::min(),compareState=-1;
 void summary(const char*why){
  if(sequence&&(rendered||servedCached)){
   std::ostringstream s;s.precision(4);
   s<<label()<<" sequence ended ("<<why<<"): "<<rendered<<" frames rendered, "<<servedCached<<" served from cache, "<<(rendered?renderMs/rendered:0.)<<" ms/frame";
   if(sourceSeen)s<<", source values "<<sourceMin<<".."<<sourceMax;
   if(engineContext){uint64_t a=0,p=0;adr_context_memory(engineContext,&a,&p);s<<", GPU memory peak "<<(p>>20)<<" MiB";}
   adrlog::info(s.str());
  }
  rendered=servedCached=0;renderMs=0;sourceSeen=flatWarned=rangeWarned=false;
 }
 void close(){sourcePrints.clear();fetchedPrints.clear();originalSource.clear();preparedFrames.clear();summary("closed");prefetchTime=std::numeric_limits<int>::min();prefetchPrint=0;prefetchGpu.reset();prefetchGpuAll10Bit=false;const bool live=sequence!=nullptr;if(sequence)adr_sequence_destroy(sequence);sequence=nullptr;if(history)adr_history_destroy(history);history=nullptr;key.clear();cachedFrame=std::numeric_limits<int>::min();cached.reset();cachedGpu.reset();recentClear();clearPins();{std::lock_guard<std::mutex> g(probCacheLock);probCache.clear();probCacheBytes=0;}{std::lock_guard<std::mutex> g(recoveryIdLock);recoveryIdFor.clear();}
  // A closed sequence (new settings or clip, error, instance gone) leaves its
  // buffers in the engine's reuse pool. Release them: the next sequence may use
  // other sizes, and on unified-memory Macs pooled buffers are system RAM.
  if(live&&engineContext)adr_context_trim(engineContext);}
 // Host memory purges drop frames and GPU buffers but keep the few-KB
 // motion-history checkpoints, which stay valid for the same key.
 void purge(){fetchedPrints.clear();originalSource.clear();preparedFrames.clear();summary("host purged caches");prefetchTime=std::numeric_limits<int>::min();prefetchPrint=0;prefetchGpu.reset();prefetchGpuAll10Bit=false;prefetch.clear();prefetch.shrink_to_fit();currentSourceBuf.clear();currentSourceBuf.shrink_to_fit();rgbBuf.clear();rgbBuf.shrink_to_fit();linBuf.clear();linBuf.shrink_to_fit();encBuf.clear();encBuf.shrink_to_fit();finishedBuf.clear();finishedBuf.shrink_to_fit();if(sequence)adr_sequence_destroy(sequence);sequence=nullptr;if(engineContext)adr_context_trim(engineContext);cachedFrame=std::numeric_limits<int>::min();cached.reset();cachedGpu.reset();paintLayers.clear();recentClear();clearPins();scratch.clear();scratch.shrink_to_fit();}
 ~Instance(){recentClear();auto preparation=std::atomic_load(&prepareFeedback);if(preparation){preparation->cancel=true;if(preparation->phase<recovery_feedback::State::Complete)preparation->phase=recovery_feedback::State::Cancelled;}auto feedback=std::atomic_load(&recoveryFeedback);if(feedback){int busy=recovery_feedback::State::Queued;if(!feedback->phase.compare_exchange_strong(busy,recovery_feedback::State::Cancelled)){busy=recovery_feedback::State::Running;feedback->phase.compare_exchange_strong(busy,recovery_feedback::State::Cancelled);}feedback->cancel=true;}close();}
};
// All nodes' frame windows share one budget, so many nodes cannot add up to
// the memory growth of issue #9.
std::atomic<size_t> recentTotalBytes{0};
size_t recentBudget(){const size_t shared=frame_cache::shared().capacity();return std::min<size_t>(size_t(2)<<30,std::max<size_t>(size_t(512)<<20,shared));}
void Instance::recentClear(){std::lock_guard<std::mutex> g(pinLock);const size_t prev=recentBytes.exchange(0);recentTotalBytes-=prev;recent.clear();recentGpu.clear();recentGpuBytes=0;}
Instance& instance(OfxImageEffectHandle e){void*p=nullptr;check(prop->propGetPointer(properties(e),kOfxPropInstanceData,0,&p),"instance data");require(p,"missing instance",kOfxStatErrBadHandle);return *static_cast<Instance*>(p);}
void updateRecoveryEnabled(Instance&);
void refreshRecoveryUI(OfxImageEffectHandle);
bool paintHost();
std::array<int,2> sourceRange(Instance&);
paint::Document calculateFigue(Instance&,int);
paint::Document calculateFigueShot(OfxImageEffectHandle,Instance&,bool& cancelled,int& framesChecked,int& stoppedAtFrame);
#include "paint_ui.h"
#include "cleaning_profiles.h"
#include "user_defaults.h"
std::array<int,2> sourceRange(Instance&i){
 OfxPropertySetHandle p;check(fx->clipGetPropertySet(i.source,&p),"source properties");
 double first=std::ceil(number(p,kOfxImageEffectPropFrameRange,0)),last=std::floor(number(p,kOfxImageEffectPropFrameRange,1));
 require(first>=-1e9&&last<=1e9&&first<=last&&last-first<1000000,"invalid source frame range");return {int(first),int(last)};
}
adr_controls readControls(Instance&i,double time,std::string&identity){
 adr_controls c;adr_controls_default(&c);std::ostringstream out;out.precision(17);
 for(auto&k:controls){
  if(k.boolean||k.integral){int v=0;check(params->paramGetValueAtTime(i.parameters.at(k.name),time,&v),"integer control");require(v>=k.minimum&&v<=k.maximum,"invalid integer control");
   // Detail guard off keeps the identity (and every saved auto-recovery folder) as before.
   if(std::string(k.name)!="detail_guard"||v)out<<k.name<<'='<<v<<';';
   std::string n=k.name;
   if(n=="enabled")c.enabled=v;else if(n=="analyse")c.mode=v;else if(n=="largest_spot")c.largest_spot=v;else if(n=="shot_changes")c.shot_changes=v;
   else if(n=="extended_range")c.extended_range=v;else if(n=="flash_guard")c.flash_guard=v;else if(n=="detail_guard")c.detail_guard=v;else if(n=="limit_spot_size")c.limit_spot_size=v;
   else if(n=="extra_sensitivity")c.extra_sensitivity=v;else if(n=="remove_dark")c.remove_dark=v;else if(n=="remove_light")c.remove_light=v;else if(n=="blend_repairs")c.blend_repairs=v;
  }else{double v=0;check(params->paramGetValueAtTime(i.parameters.at(k.name),time,&v),"numeric control");require(std::isfinite(v)&&v>=0&&v<=k.maximum,"invalid numeric control");
   // The engine evaluates controls in float32.
   float f=float(v);out<<k.name<<'='<<f<<';';std::string n=k.name;
   if(n=="repair_amount")c.repair_amount=f;else if(n=="analysis_detail")c.analysis_detail=f;else if(n=="sensitivity")c.sensitivity=f;
   else if(n=="motion_guard")c.motion_guard=f;else if(n=="shot_guard")c.shot_guard=f;else if(n=="blend_amount")c.blend_amount=f;}
 }
 // Repeated frames change which frames the engine compares; with them off the
 // identity (and every saved auto-recovery folder) stays as before.
 {int mode=0,n=2,phase=0;double tolerance=0;auto get=[&](const char*k,auto&v){auto it=i.parameters.find(k);if(it!=i.parameters.end())params->paramGetValueAtTime(it->second,time,&v);};
  get("repeat_mode",mode);if(mode==1){get("repeat_count",n);get("repeat_phase",phase);out<<"repeat=every"<<n<<"+"<<phase<<';';}
  else if(mode==2){get("repeat_tolerance",tolerance);out<<"repeat=detect"<<float(tolerance)<<';';}}
 identity=out.str();return c;
}
void recordSourceDiagnostics(Instance&i,Image&image,int time,float lo,float hi,double hostMs,double convertMs){
 if(uiFetch)return;
 if(!i.sourceSeen){
  i.sourceMin=lo;i.sourceMax=hi;i.sourceSeen=true;
  adrlog::info(i.label()+" source frames are "+(image.depth==PixelDepth::Float?"float":image.depth==PixelDepth::Half?"half":"16-bit")+(image.channels==4?" RGBA":" RGB")+(image.premult?" premultiplied":"")+", first fetch "+std::to_string(int(hostMs))+" ms from the host");
 }else{i.sourceMin=std::min(i.sourceMin,lo);i.sourceMax=std::max(i.sourceMax,hi);}
 if(lo==hi&&!i.flatWarned){i.flatWarned=true;adrlog::warn(i.label()+" source frame "+std::to_string(time)+" is flat (every value "+std::to_string(lo)+"): the host may have delivered no picture");}
 if((lo<0.f||hi>1.f)&&!i.rangeWarned){i.rangeWarned=true;adrlog::info(i.label()+" source frame "+std::to_string(time)+" has values outside 0..1 ("+std::to_string(lo)+".."+std::to_string(hi)+"); processed as delivered");}
 trace(&i,time,-1,image.depth==PixelDepth::Float?(image.channels==4?"fetch-float-rgba":"fetch-float-rgb"):"fetch-other",hostMs,convertMs,0);
}
// Packs a fetched source frame as top-down float RGB, validates it, and computes
// its exact frame_cache::fingerprint() in the same cache-hot pass.
uint64_t packSource(Instance&i,OfxImageEffectHandle e,Image&image,int time,int w,int h,std::vector<float>&rgb,double hostMs,bool* allAlphaOne=nullptr){
 image.ensureStaged(true);
 require(image.width()==w&&image.height()==h,"source geometry changed");
 auto tc=std::chrono::steady_clock::now();
 rgb.resize(size_t(w)*h*3);
 require(!fx->abort(e),"render aborted",kOfxStatFailed);
 // RGB is processed exactly as delivered and alpha passes through. Hosts
 // label alpha inconsistently (Nuke: alpha 0 marked opaque, then
 // premultiplied downstream), so premultiplication is not enforced here;
 // unpremultiply genuinely semi-transparent content upstream. Finite
 // excursions (superwhites, negatives) are processed as delivered.
 std::atomic<bool> finite{true};
 std::atomic<bool> alphaOne{image.depth==PixelDepth::Float&&image.channels==4};
 std::mutex rangeLock;float lo=std::numeric_limits<float>::infinity(),hi=-lo;
 std::vector<uint64_t> rowHashes(size_t(h),0);
 const size_t perRow=size_t(w)*3;
 parallelRows(h,[&](int y0,int y1){
  bool ok=true,aOne=(image.depth==PixelDepth::Float&&image.channels==4);
  float mn=std::numeric_limits<float>::infinity(),mx=-mn;
  for(int y=y0;y<y1;++y){
   float*row=rgb.data()+size_t(y)*perRow;
   if(image.depth==PixelDepth::Float){
    const float*src=reinterpret_cast<const float*>(image.row(y));const int ch=image.channels;
    if(ch==4){
     for(int x=0;x<w;++x){
      const float r=src[size_t(x)*4+0],g=src[size_t(x)*4+1],b=src[size_t(x)*4+2];
      row[size_t(x)*3+0]=r;row[size_t(x)*3+1]=g;row[size_t(x)*3+2]=b;
      ok&=finiteBits(r)&finiteBits(g)&finiteBits(b);
      if(aOne){uint32_t ab;std::memcpy(&ab,src+size_t(x)*4+3,4);aOne&=(ab==0x3f800000u);}
      mn=std::min(mn,std::min(r,std::min(g,b)));mx=std::max(mx,std::max(r,std::max(g,b)));
     }
    }else{
     std::memcpy(row,src,size_t(w)*12);
     for(size_t k=0;k<perRow;++k){
      const float v=row[k];
      ok&=finiteBits(v);mn=std::min(mn,v);mx=std::max(mx,v);
     }
    }
   }else{
    for(int x=0;x<w;++x)for(int c=0;c<3;++c){
     const float v=image.read(x,y,c);
     row[size_t(x)*3+c]=v;ok&=finiteBits(v);mn=std::min(mn,v);mx=std::max(mx,v);
    }
   }
   rowHashes[size_t(y)]=frame_cache::hashRow(row,perRow,y);
  }
  if(!ok)finite=false;
  if(!aOne)alphaOne=false;
  std::lock_guard<std::mutex> g(rangeLock);lo=std::min(lo,mn);hi=std::max(hi,mx);
 });
 if(!finite.load())adrlog::error(i.label()+" source frame "+std::to_string(time)+" contains NaN or infinity");
 require(finite.load(),"Advanced Dirt Removal requires finite RGB input (NaN or infinity found)");
 if(allAlphaOne)*allAlphaOne=alphaOne.load();
 recordSourceDiagnostics(i,image,time,lo,hi,hostMs,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tc).count());
 return frame_cache::combineRows(rowHashes,size_t(w)*h*3);
}
// Validates and computes the exact frame_cache::fingerprint() directly on the host
// Image without allocating or writing a full-frame packed RGB buffer (48 KB L1 row scratch).
uint64_t scanAndFingerprintSource(Instance&i,OfxImageEffectHandle e,Image&image,int time,int w,int h,double hostMs,bool* allAlphaOne=nullptr){
 image.ensureStaged(true);
 require(image.width()==w&&image.height()==h,"source geometry changed");
 auto tc=std::chrono::steady_clock::now();
 require(!fx->abort(e),"render aborted",kOfxStatFailed);
 std::atomic<bool> finite{true};
 std::atomic<bool> alphaOne{image.depth==PixelDepth::Float&&image.channels==4};
 std::mutex rangeLock;float lo=std::numeric_limits<float>::infinity(),hi=-lo;
 std::vector<uint64_t> rowHashes(size_t(h),0);
 const size_t perRow=size_t(w)*3;
 parallelRows(h,[&](int y0,int y1){
  bool ok=true,aOne=(image.depth==PixelDepth::Float&&image.channels==4);
  float mn=std::numeric_limits<float>::infinity(),mx=-mn;
  std::vector<float> rowBuf;
  if(image.depth!=PixelDepth::Float||image.channels!=3)rowBuf.resize(perRow);
  for(int y=y0;y<y1;++y){
   const float* rowPtr=nullptr;
   if(image.depth==PixelDepth::Float){
    const float*src=reinterpret_cast<const float*>(image.row(y));const int ch=image.channels;
    if(ch==4){
     float*row=rowBuf.data();
     for(int x=0;x<w;++x){
      const float r=src[size_t(x)*4+0],g=src[size_t(x)*4+1],b=src[size_t(x)*4+2];
      row[size_t(x)*3+0]=r;row[size_t(x)*3+1]=g;row[size_t(x)*3+2]=b;
      ok&=finiteBits(r)&finiteBits(g)&finiteBits(b);
      if(aOne){uint32_t ab;std::memcpy(&ab,src+size_t(x)*4+3,4);aOne&=(ab==0x3f800000u);}
      mn=std::min(mn,std::min(r,std::min(g,b)));mx=std::max(mx,std::max(r,std::max(g,b)));
     }
     rowPtr=row;
    }else{
     for(size_t k=0;k<perRow;++k){
      const float v=src[k];
      ok&=finiteBits(v);mn=std::min(mn,v);mx=std::max(mx,v);
     }
     rowPtr=src;
    }
   }else{
    float*row=rowBuf.data();
    for(int x=0;x<w;++x)for(int c=0;c<3;++c){
     const float v=image.read(x,y,c);
     row[size_t(x)*3+c]=v;ok&=finiteBits(v);mn=std::min(mn,v);mx=std::max(mx,v);
    }
    rowPtr=row;
   }
   rowHashes[size_t(y)]=frame_cache::hashRow(rowPtr,perRow,y);
  }
  if(!ok)finite=false;
  if(!aOne)alphaOne=false;
  std::lock_guard<std::mutex> g(rangeLock);lo=std::min(lo,mn);hi=std::max(hi,mx);
 });
 if(!finite.load())adrlog::error(i.label()+" source frame "+std::to_string(time)+" contains NaN or infinity");
 require(finite.load(),"Advanced Dirt Removal requires finite RGB input (NaN or infinity found)");
 if(allAlphaOne)*allAlphaOne=alphaOne.load();
 recordSourceDiagnostics(i,image,time,lo,hi,hostMs,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tc).count());
 return frame_cache::combineRows(rowHashes,size_t(w)*h*3);
}
// Reads one temporal source frame from the host as packed top-down float RGB and returns its fingerprint.
uint64_t readSource(Instance&i,OfxImageEffectHandle e,int time,int w,int h,const std::array<int,4>&bounds,std::vector<float>&rgb){
 auto th=std::chrono::steady_clock::now();
 Image image(i.source,time,e,"temporal source");require(image.b==bounds,"source geometry changed");
 return packSource(i,e,image,time,w,h,rgb,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-th).count());
}
// Zero-copy GPU variant: unpacks a host GPU source frame directly into an engine GPU frame.
GpuFramePtr readSourceGpu(Instance&i,OfxImageEffectHandle e,int time,int w,int h,const std::array<int,4>&bounds,void* hostQueue,bool checkCineon,uint64_t& outPrint,bool& outAll10Bit){
 auto th=std::chrono::steady_clock::now();
 Image image(i.source,time,e,"temporal source",false,nullptr,true);
 require(image.b==bounds,"source geometry changed");
 const double hostMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-th).count();
 require(image.rawGpuPtr&&image.depth==PixelDepth::Float&&(image.stride&3)==0,"GPU temporal source format changed");
 auto tc=std::chrono::steady_clock::now();
 require(!fx->abort(e),"render aborted",kOfxStatFailed);
 char error[1024]={};float lo=0,hi=0;int aOne=0,a10=0;uint64_t print=0;
 adr_gpu_frame* f=adr_gpu_unpack_host_image(context(),image.rawGpuPtr,image.rawGpuBytes,hostQueue,w,h,image.stride,image.channels,checkCineon?1:0,&print,&lo,&hi,&aOne,&a10,error,sizeof(error));
 require(f!=nullptr,std::string(error[0]?error:"GPU host unpack failed"),kOfxStatFailed);
 recordSourceDiagnostics(i,image,time,lo,hi,hostMs,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tc).count());
 outPrint=print;outAll10Bit=(a10!=0);
 return makeGpuFrame(f);
}
// The Additional source input (the aligned original of a processed picture), packed RGB like readSource.
bool clipConnected(OfxImageClipHandle clip){
 if(!clip)return false;OfxPropertySetHandle cp=nullptr;if(fx->clipGetPropertySet(clip,&cp)!=kOfxStatOK)return false;
 int connected=0;prop->propGetInt(cp,kOfxImageClipPropConnected,0,&connected);return connected!=0;
}
// The additional source arrives on the Additional source input; when a host
// connects the picture to the second (mask) input instead, that is used.
OfxImageClipHandle additionalClip(Instance&i){return clipConnected(i.original)?i.original:clipConnected(i.mask)?i.mask:nullptr;}
bool originalConnected(Instance&i){return additionalClip(i)!=nullptr;}
std::shared_ptr<const std::vector<float>> readOriginal(Instance&i,OfxImageEffectHandle e,int time,int w,int h){
 Image image(additionalClip(i),time,e,"additional source");
 require(image.width()==w&&image.height()==h,"The additional source is "+std::to_string(image.width())+"x"+std::to_string(image.height())+"; it must match the processed picture ("+std::to_string(w)+"x"+std::to_string(h)+")");
 auto rgb=std::make_shared<std::vector<float>>(size_t(w)*h*3);std::atomic<bool> finite{true};
 parallelRows(h,[&](int y0,int y1){bool ok=true;for(int y=y0;y<y1;++y){float*row=rgb->data()+size_t(y)*w*3;
  if(image.depth==PixelDepth::Float){const float*src=reinterpret_cast<const float*>(image.row(y));const int ch=image.channels;for(int x=0;x<w;++x){const float*p=src+size_t(x)*ch;float*q=row+size_t(x)*3;q[0]=p[0];q[1]=p[1];q[2]=p[2];ok&=finiteBits(p[0])&finiteBits(p[1])&finiteBits(p[2]);}}
  else for(int x=0;x<w;++x)for(int c=0;c<3;++c){float v=image.read(x,y,c);row[size_t(x)*3+c]=v;ok&=finiteBits(v);}}
  if(!ok)finite=false;});
 require(finite.load(),"The additional source contains NaN or infinity");
 return rgb;
}
// Startup summary for the diagnostic log: plugin build, host, machine and overrides.
std::string hostText(const char*k){char*v=nullptr;return host&&host->host&&prop->propGetString(host->host,k,0,&v)==kOfxStatOK&&v?v:"";}
// Resolve and Fusion are resolution-independent: a mask made at another resolution covers the same picture.
// Other hosts place every image on one pixel canvas, and may hand the mask over cropped to its data window.
bool positionMappedMasks(){std::string n=hostText(kOfxPropName);for(char&c:n)c=char(std::tolower((unsigned char)c));return n.find("resolve")!=std::string::npos||n.find("fusion")!=std::string::npos||n.find("blackmagic")!=std::string::npos;}
// Viewer painting needs the host's overlay suite; it is offered in DaVinci Resolve,
// where the Color and Edit pages have no mask paint tool of their own.
bool paintHost(){if(!interacts)return false;std::string n=hostText(kOfxPropName);for(char&c:n)c=char(std::tolower((unsigned char)c));return n.find("resolve")!=std::string::npos;}
void logStartup(){
 std::array<int,3> version{};if(host&&host->host)prop->propGetIntN(host->host,kOfxPropVersion,3,version.data());
 adrlog::info(std::string("Advanced Dirt Removal ")+ADR_PLUGIN_VERSION+" (source "+ADR_SOURCE_REVISION+", built "+__DATE__+" "+__TIME__+"), engine "+adr_version()+", kernels "+std::string(adr_kernel_source_sha256()).substr(0,12));
 adrlog::info("plugin binary: "+adrlog::pluginPath());
 adrlog::info("shared cleaned-frame cache budget: "+std::to_string(frame_cache::shared().capacity()>>20)+" MiB (ADR_FRAME_CACHE_MB overrides; 0 disables)");
 adrlog::info("host: "+hostText(kOfxPropName)+" / "+hostText(kOfxPropLabel)+" "+hostText(kOfxPropVersionLabel)+" ("+std::to_string(version[0])+"."+std::to_string(version[1])+"."+std::to_string(version[2])+"), process "+adrlog::executablePath());
 char memory[32];std::snprintf(memory,sizeof memory,"%.1f GB RAM",adrlog::memoryGiB());
 adrlog::info("system: "+adrlog::osName()+"; "+adrlog::cpuName()+", "+std::to_string(std::thread::hardware_concurrency())+" threads, "+memory);
 adrlog::info("environment overrides: "+adrlog::overrides());
 if(hashLogDir())adrlog::info(std::string("frame hash log on: ")+hashLogDir()+(dumpDir()?std::string(", raw frames to ")+dumpDir():std::string()));
}
std::string who(OfxImageEffectHandle e){if(!e||!isLiveInstance(e))return "plugin";try{return instance(e).label();}catch(...){return "plugin";}}
void reportError(OfxImageEffectHandle e,const char*text){
 // Descriptor and Load actions do not have instance handles. Some hosts
 // dereference an instance in their message suite even for a descriptor.
 if(!e||!isLiveInstance(e))return;
 const std::string log=adrlog::path();const std::string full=log.empty()?std::string(text):std::string(text)+"\nDetails in the Advanced Dirt Removal log: "+log;
 if(persistentMessages&&e)persistentMessages->setPersistentMessage(e,kOfxMessageError,"adr","%s",full.c_str());
 else if(messages)messages->message(e,kOfxMessageLog,"adr","%s",full.c_str());
}
bool invalidatesHistory(OfxPropertySetHandle in){
 if(!in)return true;
 char*type=nullptr;char*name=nullptr;
 if(prop->propGetString(in,kOfxPropType,0,&type)==kOfxStatOK&&type&&std::strcmp(type,kOfxTypeParameter)==0&&prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name){
  // Every render sends every control value. The adapter keys its sequence by
  // those exact values, so even genuine parameter edits safely replay.
  // Some hosts resend every value per frame; notifications alone are not edits.
  for(auto&control:controls)if(std::strcmp(name,control.name)==0)return false;
  if(isExtraParam(name))return false;
 }
 char*reason=nullptr;auto status=prop->propGetString(in,kOfxPropChangeReason,0,&reason);
 // Controls are non-animated and the stream already binds frame indices.
 // Timeline cursor notifications do not alter source content or settings.
 return status!=kOfxStatOK||!reason||std::strcmp(reason,kOfxChangeTime)!=0;
}
// Progressive renders may arrive labelled "Both" fields; accepted only when both
// clips are progressive. Some hosts then report an inclusive render window
// (one pixel short on the right and top) while image bounds stay exclusive;
// that exact full-frame case is widened to the bounds.
std::array<int,4> renderWindow(OfxImageEffectHandle e,OfxPropertySetHandle in,const std::array<int,4>&bounds){
 std::array<int,4> window{};check(prop->propGetIntN(in,kOfxImageEffectPropRenderWindow,4,window.data()),"render window");
 auto field=str(in,kOfxImageEffectPropFieldToRender);
 if(field!=kOfxImageFieldNone){
  require(field==kOfxImageFieldBoth,"field renders unsupported");
  for(auto role:{"Source","Output"}){OfxImageClipHandle clip=nullptr;OfxPropertySetHandle cp=nullptr;
   check(fx->clipGetHandle(e,role,&clip,&cp),"progressive clip");
   if(!cp)check(fx->clipGetPropertySet(clip,&cp),"progressive clip properties");
   require(cp&&str(cp,kOfxImageClipPropFieldOrder)==kOfxImageFieldNone,"field renders unsupported: progressive clips required");}
  if(window==std::array<int,4>{bounds[0],bounds[1],bounds[2]-1,bounds[3]-1})window=bounds;
 }
 require(window[0]>=bounds[0]&&window[1]>=bounds[1]&&window[2]<=bounds[2]&&window[3]<=bounds[3]&&window[0]<=window[2]&&window[1]<=window[3],"invalid render window");
 return window;
}
// ---- Encoding, auto recovery, recovery mask, limits and views ------------------
// Everything after the cleaning engine: none of these controls changes the cleaning
// itself (except Input encoding, which is part of the sequence key).
//
// Auto recovery: a classifier trained on restorers' decisions marks the repaired spots
// that were real picture detail. "Calculate" stores a per-frame probability map for the
// shot (keyed by the shot and its cleaning controls); renders turn it into a matte at
// the chosen confidence. The Mask input edits it: unpainted areas follow the matte,
// white strokes give the original back, black strokes keep the repair.
const char*const spanishRecoveryError="Auto recovery cannot be used with Spanish dirt removal. Set Auto recovery to Off, or turn Spanish dirt removal off.";
const char*const encodingChoices[]={"Video","Cineon log"};
const char*const recoveryModeChoices[]={"Off","On"};
const char*const maskModeChoices[]={"Recovery","Spanish dirt removal"};
const char*const repeatModeChoices[]={"Off","Every N frames","Detect"};
const char*const viewChoices[]={"Restored","Red difference","True difference","Auto recovery matte","High frequency"};
// View choice -> internal view (0 restored, 1 original, 2 wipe, 3 true difference, 4 red, 5 eligibility, 6 changed, 7 matte, 8 high frequency).
const int viewOfChoice[]={0,4,3,7,8};
constexpr int kViewChoices=int(sizeof viewOfChoice/sizeof*viewOfChoice);
struct Extra{const char*name;const char*label;const char*hint;const char*group;int kind;double initial,minimum,maximum;const char*const*choices=nullptr;int count=0;};
enum{ExtraChoice,ExtraBool,ExtraDouble,ExtraInt,ExtraString,ExtraButton};
const Extra extras[]={
 {"mask_mode","Mode","Recovery keeps original detail inside the mask. Spanish dirt removal repairs only inside the mask. In Resolve, each method remembers its own cleaning settings.","auto_recovery_group",ExtraChoice,0,0,1,maskModeChoices,2},
 {"recovery_calculate","Calculate recovery","Calculate the auto-recovery matte for the whole shot. Progress is shown during calculation; click again to cancel. Valid saved mattes are reused.","auto_recovery_group",ExtraButton,0,0,0},
 {"recovery_status","Calculation","Status and timing of this instance's whole-shot recovery calculation.","auto_recovery_group",ExtraString,0,0,0},
 {"recovery_request","Recovery request","Internal: changed by Calculate recovery so the host renders again.","auto_recovery_group",ExtraInt,0,0,1000000},
 {"auto_recovery","Auto recovery (AI)","Model-based detail protection: a trained neural network inspects repaired spots and saves an editable matte for the shot (Calculate recovery does the whole shot at once). Slower than Detail guard (high frequency); can be used instead of or alongside it.","auto_recovery_group",ExtraChoice,0,0,1,recoveryModeChoices,2},
 {"figue_check","Dirt check","On: after Auto recovery (AI) has given detail back, a second model that recognises dirt looks at the result with its neighbouring frames and keeps the repair on the spots it recognises as dirt. Needs a build that includes the dirt detection model. The matte is then calculated for the whole shot at once.","auto_recovery_group",ExtraChoice,0,0,1,recoveryModeChoices,2},
 {"recovery_confidence","Confidence","Give back only spots the AI model is at least this sure were real picture detail. Higher gives back less. Lower it if real picture is being removed; raise it if dirt comes back.","auto_recovery_group",ExtraDouble,.5,.2,.99},
 {"recovery_folder","Matte folder","Where calculated mattes are stored. Empty: the user's application data folder.","auto_recovery_group",ExtraString,0,0,0},
 {"cleaning_profiles","Saved cleaning configurations","Internal: independent Automatic/Recovery and Spanish cleaning settings.","auto_recovery_group",ExtraString,0,0,0},
 {"cleaning_default_save","Save as my default","Save the selected method's cleaning settings for this user, for explicit reuse across nodes and projects.","cleaning_defaults_group",ExtraButton,0,0,0},
 {"cleaning_default_load","Load my default","Load this user's saved cleaning settings for the selected method into this node. Other mode settings and shared controls are kept.","cleaning_defaults_group",ExtraButton,0,0,0},
 {"cleaning_default_factory","Use factory settings","Restore the selected method's factory cleaning settings in this node. Saved user defaults are kept; use Save as my default to replace them.","cleaning_defaults_group",ExtraButton,0,0,0},
 {"cleaning_default_status","Defaults","Feedback for the selected method's user defaults.","cleaning_defaults_group",ExtraString,0,0,0},
 {"view","View","Restored: the result. Red difference: grey picture with every repair in red. True difference: the change, amplified. Auto recovery matte: where auto recovery gives back the original. High frequency: check fine detail and residual dirt while painting in Spanish dirt removal. Shows the result minus a Gaussian blur around 0.5 grey.",nullptr,ExtraChoice,0,0,kViewChoices-1,viewChoices,kViewChoices},
 {"difference_threshold","Difference threshold (%)","Red difference: changes smaller than this are not shown in red. The engine moves unrepaired pixels by less than one 10-bit code, so 0.1% shows only real repairs.","view_group",ExtraDouble,.1,0,100},
 {"red_intensity","Red difference intensity","Brightness of the red highlights.","view_group",ExtraDouble,8,0,100},
 {"red_opacity","Red highlight opacity","Opacity of the red highlights.","view_group",ExtraDouble,.85,0,1},
 {"gray_background","Grayscale background","Brightness of the grey picture behind the red highlights (0 = black).","view_group",ExtraDouble,1,0,1},
 {"difference_gain","Difference gain","Gain of the True difference view.","view_group",ExtraDouble,4,0,100},
 {"hf_sigma","High frequency sigma (px)","High frequency view: size of the Gaussian blur subtracted from the picture, in full-resolution pixels. Display only.","view_group",ExtraDouble,6,.5,50},
 {"hf_gain","High frequency gain","High frequency view: gain of the detail around 0.5 grey. Display only.","view_group",ExtraDouble,4,0,20},
 // Repeated frames: clean each film frame once when the shot repeats frames (16 or 18 fps film on a 24 fps timeline).
 {"repeat_mode","Repeated frames","Off: every frame is a different picture. Every N frames: each film frame appears N times (12 fps on 24). Detect: finds the copies by comparing neighbouring frames, for uneven patterns such as 16 or 18 fps on 24. The effect cleans each film frame once, from the other film frames, and gives every copy exactly the same cleaned picture.","repeat_group",ExtraChoice,0,0,2,repeatModeChoices,3},
 {"repeat_count","Copies per frame","Every N frames: how many times each film frame appears in a row.","repeat_group",ExtraInt,2,2,8},
 {"repeat_phase","First new frame","Every N frames: the frame of the shot (counting from 0) where the first complete group of copies starts. 0 when the shot starts on a new film frame.","repeat_group",ExtraInt,0,0,7},
 {"repeat_tolerance","Copy tolerance (%)","Detect: largest average difference between a frame and the one before it for the two to count as copies. 0 finds it automatically. Raise it for compressed footage whose copies differ slightly.","repeat_group",ExtraDouble,0,0,5},
 {"repeat_groups","Repeated frame groups","Internal: the copies Detect found, saved with the project so the shot is compared once.","repeat_group",ExtraString,0,0,0},
};
bool isExtraParam(const char*name){if(!std::strcmp(name,"encoding")||paint_ui::isParam(name))return true;for(auto&x:extras)if(!std::strcmp(x.name,name))return true;return false;}
void defineEncodingParam(OfxParamSetHandle ps,const char*parent=nullptr){
 OfxPropertySetHandle p;check(params->paramDefine(ps,kOfxParamTypeChoice,"encoding",&p),"define encoding");
 ss(p,kOfxPropLabel,"Input encoding");if(parent)ss(p,kOfxParamPropParent,parent);ss(p,kOfxParamPropHint,"Video / already converted: values as delivered. Cineon log: Cineon-encoded film scans; cleaning works on linear values and the repair is put back in log, so untouched pixels keep their exact values.");
 si(p,kOfxParamPropAnimates,0);for(int k=0;k<2;++k)ss(p,kOfxParamPropChoiceOption,encodingChoices[k],k);si(p,kOfxParamPropDefault,0);
}
// Defines one group of extras (nullptr: the top-level ones) in display order.
void defineExtraParam(OfxParamSetHandle ps,const Extra&x,const char*parent,const char*label=nullptr){
 OfxPropertySetHandle p;
 const char*type=x.kind==ExtraChoice?kOfxParamTypeChoice:x.kind==ExtraBool?kOfxParamTypeBoolean:x.kind==ExtraDouble?kOfxParamTypeDouble:x.kind==ExtraInt?kOfxParamTypeInteger:x.kind==ExtraString?kOfxParamTypeString:kOfxParamTypePushButton;
  check(params->paramDefine(ps,type,x.name,&p),"define extra control");ss(p,kOfxPropLabel,label?label:x.label);ss(p,kOfxParamPropHint,x.hint);if(parent)ss(p,kOfxParamPropParent,parent);
  if(label&&!std::strcmp(x.name,"mask_mode"))ss(p,kOfxParamPropHint,"Recovery: paint original detail back over automatic cleanup. Spanish dirt removal: apply cleanup only where painted. Each method remembers its Cleaning and Advanced cleaning settings.");
  if(x.kind==ExtraButton)return;
  si(p,kOfxParamPropAnimates,0);
  if(x.kind==ExtraChoice){for(int k=0;k<x.count;++k)ss(p,kOfxParamPropChoiceOption,x.choices[k],k);si(p,kOfxParamPropDefault,int(x.initial));}
  else if(x.kind==ExtraBool)si(p,kOfxParamPropDefault,int(x.initial));
  else if(x.kind==ExtraInt){if(!std::strcmp(x.name,"recovery_request")){si(p,kOfxParamPropSecret,1);si(p,kOfxParamPropEvaluateOnChange,1);}si(p,kOfxParamPropDefault,int(x.initial));for(auto k:{kOfxParamPropMin,kOfxParamPropDisplayMin})si(p,k,int(x.minimum));for(auto k:{kOfxParamPropMax,kOfxParamPropDisplayMax})si(p,k,int(x.maximum));}
  else if(x.kind==ExtraDouble){for(auto v:{std::make_pair(kOfxParamPropDefault,x.initial),{kOfxParamPropMin,x.minimum},{kOfxParamPropMax,x.maximum},{kOfxParamPropDisplayMin,x.minimum},{kOfxParamPropDisplayMax,x.maximum}})check(prop->propSetDouble(p,v.first,0,v.second),"extra range");}
  else if(x.kind==ExtraString){
   const bool defaultStatus=!std::strcmp(x.name,"cleaning_default_status");
   const bool status=!std::strcmp(x.name,"recovery_status")||defaultStatus;
   const bool profiles=!std::strcmp(x.name,"cleaning_profiles");
   const bool groups=!std::strcmp(x.name,"repeat_groups");
   ss(p,kOfxParamPropStringMode,status?kOfxParamStringIsLabel:profiles||groups?kOfxParamStringIsMultiLine:kOfxParamStringIsDirectoryPath);
   ss(p,kOfxParamPropDefault,defaultStatus?"Save or load defaults for the selected method":status?"Not calculated in this session":"");
   if(status){si(p,kOfxParamPropEvaluateOnChange,0);si(p,kOfxParamPropCanUndo,0);si(p,kOfxParamPropPersistant,0);}
   if(profiles){si(p,kOfxParamPropSecret,1);si(p,kOfxParamPropEvaluateOnChange,0);si(p,kOfxParamPropCanUndo,1);si(p,kOfxParamPropPersistant,1);}
   if(groups){si(p,kOfxParamPropSecret,1);si(p,kOfxParamPropEvaluateOnChange,1);si(p,kOfxParamPropCanUndo,0);si(p,kOfxParamPropPersistant,1);}
  }
}
void defineExtraParams(OfxParamSetHandle ps,const char*group){
 if(group){OfxPropertySetHandle p;check(params->paramDefine(ps,kOfxParamTypeGroup,group,&p),"define group");ss(p,kOfxPropLabel,!std::strcmp(group,"auto_recovery_group")?"Auto recovery (AI)":!std::strcmp(group,"repeat_group")?"Repeated frames":"View options");si(p,kOfxParamPropGroupOpen,0);}
 for(auto&x:extras){const bool top=!x.group;if(group?(top||std::strcmp(x.group,group)):!top)continue;defineExtraParam(ps,x,x.group);}
}
void defineUserDefaults(OfxParamSetHandle ps,const char*parent=nullptr){
 OfxPropertySetHandle p;check(params->paramDefine(ps,kOfxParamTypeGroup,"cleaning_defaults_group",&p),"define cleaning defaults");
 ss(p,kOfxPropLabel,"Cleaning defaults");si(p,kOfxParamPropGroupOpen,0);
 if(parent)ss(p,kOfxParamPropParent,parent);else si(p,kOfxParamPropSecret,1);
 for(const auto&x:extras)if(x.group&&!std::strcmp(x.group,"cleaning_defaults_group")){
  defineExtraParam(ps,x,x.group);
  if(!parent){OfxParamHandle h=nullptr;check(params->paramGetHandle(ps,x.name,&h,&p),"default control");si(p,kOfxParamPropSecret,1);}
 }
}
// Display order for cleaning controls (independent of controls[], which keys caches and profiles).
const char*const coreCleaningOrder[]={"sensitivity","motion_guard","detail_guard","analyse"};
const char*const advancedCleaningOrder[]={
 "remove_dark","remove_light","repair_amount","blend_repairs","blend_amount",
 "extra_sensitivity","analysis_detail","limit_spot_size","largest_spot",
 "shot_changes","shot_guard","flash_guard","extended_range"
};
// Inspector tabs (OFX pages). Children are listed in display order.
void definePages(OfxParamSetHandle ps,bool paintHost){
 std::vector<std::string> cleaning={"encoding","view"};
 for(auto name:coreCleaningOrder)cleaning.push_back(name);
 for(auto name:advancedCleaningOrder)cleaning.push_back(name);
 for(auto name:{"repeat_mode","repeat_count","repeat_phase","repeat_tolerance"})cleaning.push_back(name);
 if(paintHost)for(auto&x:extras)if(x.group&&!std::strcmp(x.group,"cleaning_defaults_group"))cleaning.push_back(x.name);
 std::vector<std::string> recovery={"auto_recovery","figue_check","recovery_confidence","recovery_calculate","recovery_status","recovery_folder"};
 if(!paintHost)recovery.insert(recovery.begin(),"mask_mode");
 const std::vector<std::string> view={"difference_threshold","red_intensity","red_opacity","gray_background","difference_gain","hf_sigma","hf_gain"};
 struct Page{const char*name;const char*label;const std::vector<std::string>*kids;};
 const std::vector<std::string> paintPage={
  "mask_mode","paint","paint_outlines","paint_tool","paint_shape","paint_size","paint_softness","paint_undo","paint_redo",
  "paint_stroke_info","paint_previous","paint_next","paint_delete","paint_resume","paint_hold","paint_stroke_on","paint_rect_width","paint_rect_height",
  "paint_figue_generate","paint_figue_generate_shot","paint_figue_status",
  "paint_opacity","paint_smoothing","paint_pressure","paint_keys",
  "paint_source_kind","paint_source_folder","paint_source_offset","prepare_shot","prepare_folder"
 };
 const Page pages[]={{"page_cleaning","Cleaning",&cleaning},{"page_recovery","Auto recovery (AI)",&recovery},{"page_paint","Paint",&paintPage},{"page_view","View",&view}};
 for(auto&pg:pages){
  if(pg.kids==&paintPage&&!paintHost)continue;
  OfxPropertySetHandle p;check(params->paramDefine(ps,kOfxParamTypePage,pg.name,&p),"define page");ss(p,kOfxPropLabel,pg.label);
  for(size_t k=0;k<pg.kids->size();++k)ss(p,kOfxParamPropPageChild,(*pg.kids)[k].c_str(),int(k));
 }
}
// Display order is independent of controls[]: that array also keys recovery caches.
void defineCleaningControl(OfxParamSetHandle ps,const Control&c,const char*parent){
 OfxPropertySetHandle p;check(params->paramDefine(ps,c.boolean?kOfxParamTypeBoolean:c.choices?kOfxParamTypeChoice:c.integral?kOfxParamTypeInteger:kOfxParamTypeDouble,c.name,&p),"define control");ss(p,kOfxPropLabel,c.label);if(parent)ss(p,kOfxParamPropParent,parent);if(!std::strcmp(c.name,"enabled"))si(p,kOfxParamPropSecret,1);if(c.hint)ss(p,kOfxParamPropHint,c.hint);si(p,kOfxParamPropAnimates,0);if(c.boolean||c.integral){si(p,kOfxParamPropDefault,int(c.initial));if(c.choices){for(int index=0;index<=int(c.maximum);++index)ss(p,kOfxParamPropChoiceOption,c.choices[index],index);}else if(c.integral){for(auto key:{kOfxParamPropMin,kOfxParamPropDisplayMin})si(p,key,c.minimum);for(auto key:{kOfxParamPropMax,kOfxParamPropDisplayMax})si(p,key,int(c.maximum));}}else{for(auto v:{std::make_pair(kOfxParamPropDefault,c.initial),{kOfxParamPropMin,0.},{kOfxParamPropMax,c.maximum},{kOfxParamPropDisplayMin,0.},{kOfxParamPropDisplayMax,c.maximum}})check(prop->propSetDouble(p,v.first,0,v.second),"control range");}
}
const Control& findControlDef(const char*name){
 for(const auto&c:controls)if(!std::strcmp(c.name,name))return c;
 require(false,std::string("missing cleaning control: ")+name);
 return controls[0];
}
void defineControlPresentation(OfxParamSetHandle ps){
 auto group=[&](const char*name,const char*label,bool open,const char*parent=nullptr){
  OfxPropertySetHandle p;check(params->paramDefine(ps,kOfxParamTypeGroup,name,&p),"define group");
  ss(p,kOfxPropLabel,label);si(p,kOfxParamPropGroupOpen,open);if(parent)ss(p,kOfxParamPropParent,parent);
 };
 auto extra=[&](const char*name,const char*parent){for(auto&x:extras)if(!std::strcmp(name,x.name)){defineExtraParam(ps,x,parent,!std::strcmp(name,"mask_mode")&&paintHost()?"Method":nullptr);return;}require(false,"missing display extra");};
 defineEncodingParam(ps);
 extra("view",nullptr);
 defineCleaningControl(ps,findControlDef("enabled"),nullptr);
 group("cleaning_group","Cleaning",true);
 for(auto name:coreCleaningOrder)defineCleaningControl(ps,findControlDef(name),"cleaning_group");
 group("auto_recovery_group","Auto recovery (AI)",false);
 if(!paintHost())extra("mask_mode","auto_recovery_group");
 for(auto name:{"auto_recovery","figue_check","recovery_confidence","recovery_calculate","recovery_status","recovery_request","recovery_folder","cleaning_profiles"})extra(name,"auto_recovery_group");
 if(paintHost()){
  group("paint_group","Paint",true);
  extra("mask_mode","paint_group");
  paint_ui::define(ps,true,true);
 }else{
  paint_ui::define(ps,false);
 }
 group("advanced_cleaning_group","Advanced cleaning",false);
 for(auto name:advancedCleaningOrder)defineCleaningControl(ps,findControlDef(name),"advanced_cleaning_group");
 defineUserDefaults(ps,paintHost()?"advanced_cleaning_group":nullptr);
 defineExtraParams(ps,"repeat_group");
 defineExtraParams(ps,"view_group");
 definePages(ps,paintHost());
}
// Spanish dirt removal makes auto recovery irrelevant: grey its controls out while it is on.
void updateRecoveryEnabled(Instance&i){
 int spanish=0,prepared=0;if(params->paramGetValue(i.parameters.at("mask_mode"),&spanish)!=kOfxStatOK)return;params->paramGetValue(i.parameters.at("paint_source_kind"),&prepared);
 if((spanish||prepared)&&(i.recoveryState==Instance::Queued||i.recoveryState==Instance::Running)){
  i.cancelCalculation=true;i.calculateRequested=false;if(i.recoveryState==Instance::Queued)i.recoveryState=Instance::Cancelled;
 }
 if(!params->paramGetPropertySet)return;
 for(auto&c:controls){OfxPropertySetHandle ph=nullptr;if(params->paramGetPropertySet(i.parameters.at(c.name),&ph)==kOfxStatOK&&ph)prop->propSetInt(ph,kOfxParamPropEnabled,0,prepared?0:1);}
 for(auto n:{"auto_recovery","figue_check","recovery_calculate","recovery_confidence","recovery_folder"}){if(!std::strcmp(n,"auto_recovery")&&!paintHost())continue;OfxPropertySetHandle ph=nullptr;
  if(params->paramGetPropertySet(i.parameters.at(n),&ph)==kOfxStatOK&&ph)prop->propSetInt(ph,kOfxParamPropEnabled,0,(spanish||prepared)?0:1);}
}
struct Settings{
 int encoding=0,mode=0,maskMode=1,view=0,first=0,last=0;bool rect=false,frames=false;
 double confidence=.5,amount=1,ax=.5,ay=.5,aw=.25,ah=.25,feather=.01,threshold=.1,redIntensity=8,redOpacity=.85,gray=1,gain=4,wipe=.5;std::string folder;
 // High frequency view: sigma in full-resolution pixels, scaled by renderScale for previews.
 double hfSigma=6,hfGain=4,renderScale=1;
 int repeatMode=0,repeatCount=2,repeatPhase=0;double repeatTolerance=0;  // repeated frames (cadence.h)
 int figue=0;  // Figue check after auto recovery
};
Settings readSettings(Instance&i,double time){
 Settings s;auto I=[&](const char*n,int&v){int x;if(params->paramGetValueAtTime(i.parameters.at(n),time,&x)==kOfxStatOK)v=x;};
 auto D=[&](const char*n,double&v){double x;if(params->paramGetValueAtTime(i.parameters.at(n),time,&x)==kOfxStatOK&&std::isfinite(x))v=x;};
 I("encoding",s.encoding);I("auto_recovery",s.mode);int choice=0;I("view",choice);
 int maskChoice=0;I("mask_mode",maskChoice);const bool spanish=maskChoice==1;
 D("recovery_confidence",s.confidence);I("figue_check",s.figue);s.figue=s.figue>0?1:0;
 I("repeat_mode",s.repeatMode);I("repeat_count",s.repeatCount);I("repeat_phase",s.repeatPhase);D("repeat_tolerance",s.repeatTolerance);
 s.repeatMode=std::max(0,std::min(2,s.repeatMode));s.repeatCount=std::max(2,std::min(8,s.repeatCount));s.repeatPhase=std::max(0,std::min(7,s.repeatPhase))%s.repeatCount;s.repeatTolerance=std::max(0.,std::min(5.,s.repeatTolerance));
 D("difference_threshold",s.threshold);D("red_intensity",s.redIntensity);D("red_opacity",s.redOpacity);D("gray_background",s.gray);D("difference_gain",s.gain);D("hf_sigma",s.hfSigma);D("hf_gain",s.hfGain);
 s.maskMode=spanish?2:1;s.view=viewOfChoice[std::max(0,std::min(kViewChoices-1,choice))];
 // Spanish painting and prepared exports own their finishing route. Keep the
 // saved automatic-recovery setting for when ordinary recovery is resumed.
 int prepared=0;I("paint_source_kind",prepared);
 if(paintHost()&&(spanish||prepared))s.mode=0;
 char*str=nullptr;if(params->paramGetValueAtTime(i.parameters.at("recovery_folder"),time,&str)==kOfxStatOK&&str)s.folder=str;
 s.encoding=s.encoding==1;s.mode=s.mode>0?1:0;s.view=std::max(0,std::min(8,s.view));s.hfSigma=std::max(.5,std::min(50.,s.hfSigma));s.hfGain=std::max(0.,std::min(20.,s.hfGain));s.confidence=std::max(.2,std::min(.99,s.confidence));
 return s;
}
// Frames that Resolve swapped for the frame being rendered (see uiFetch).
struct StaleFrames:Error{using Error::Error;};
constexpr int kNoRenderTime=std::numeric_limits<int>::min();
// Inside a render, a frame more than one group of copies away from the frame
// being rendered that arrives as exactly that frame's picture was not the frame
// asked for. Repeats are at most 8 copies, so nearer frames are not judged.
// Only Resolve does this; a long held frame there that trips it only sends the
// user to the Inspector, whose passes run outside the render without this check.
void requireFetched(int time,int renderTime,const std::vector<float>&picture,const std::vector<float>&rendered,const char*what){
 if(renderTime==kNoRenderTime||rendered.empty()||std::abs(time-renderTime)<=8||picture.size()!=rendered.size()||!paintHost())return;
 if(std::memcmp(picture.data(),rendered.data(),picture.size()*sizeof(float)))return;
 adrlog::warn(std::string(what)+": Resolve returned frame "+std::to_string(renderTime)+" when asked for frame "+std::to_string(time)+" (its GPU memory is full)");
 throw StaleFrames(kOfxStatFailed,std::string(what)+": Resolve returned the wrong frames while reading this shot inside a render.");
}
// Detect's groups as saved with the project: "v1 first last tolerance" and the
// first frame of every group (or "none" when nothing repeats).
std::string encodeGroups(const std::array<int,2>&range,double tolerance,const cadence::Map&m){
 std::ostringstream o;o<<"v1 "<<range[0]<<' '<<range[1]<<' ';char t[32];std::snprintf(t,sizeof t,"%.9g",tolerance);o<<t;
 if(m.starts.empty())o<<" none";else for(int f:m.starts)o<<' '<<f;
 return o.str();
}
bool decodeGroups(const char*text,const std::array<int,2>&range,double tolerance,cadence::Map&m){
 std::istringstream in(text?text:"");std::string version,first;int a=0,b=0;double t=0;
 if(!(in>>version>>a>>b>>t)||version!="v1"||a!=range[0]||b!=range[1]||float(t)!=float(tolerance))return false;
 std::vector<int> starts;std::string word;
 while(in>>word){
  if(word=="none"){m=cadence::identity(a,b);return starts.empty();}
  char*endp=nullptr;const long f=std::strtol(word.c_str(),&endp,10);
  if(!endp||*endp||f<a||f>b||(!starts.empty()&&f<=starts.back())||(starts.empty()&&f!=a))return false;
  starts.push_back(int(f));
 }
 if(starts.empty())return false;
 m=cadence::fromStarts(a,b,starts);return true;
}
std::string cadenceKey(Instance&i,const Settings&s,const std::array<int,2>&range){
 std::ostringstream k;k<<s.repeatMode<<'|'<<range[0]<<'|'<<range[1];
 if(s.repeatMode==1)k<<'|'<<s.repeatCount<<'|'<<s.repeatPhase;
 if(s.repeatMode==2)k<<'|'<<float(s.repeatTolerance)<<'|'<<i.generation.load();
 return k.str();
}
// The shot's repeated-frame grouping. Off: every frame stands alone. Every N
// frames: from the count and phase. Detect: the groups saved with the project,
// or one pass over the shot comparing each frame with the one before it (each
// frame fetched once), kept until the shot range, the tolerance or the source
// changes. With scan false (metadata actions, which must not fetch images) an
// undetected shot returns null. On Resolve's UI thread progress shows the
// pass (null when cancelled); inside a render, renderTime guards its frames.
std::shared_ptr<const Instance::CadenceEntry> shotCadence(Instance&i,OfxImageEffectHandle e,const Settings&s,const std::array<int,2>&range,bool scan,recovery_feedback::State*progress=nullptr,int renderTime=kNoRenderTime){
 const std::string key=cadenceKey(i,s,range);
 auto cached=std::atomic_load(&i.cadenceCache);
 if(cached&&cached->key==key&&!(cached->stale&&uiFetch))return cached;
 auto entry=std::make_shared<Instance::CadenceEntry>();entry->key=key;
 if(s.repeatMode==0)entry->map=cadence::identity(range[0],range[1]);
 else if(s.repeatMode==1){
  entry->map=cadence::fixed(range[0],range[1],s.repeatCount,s.repeatPhase);
  adrlog::info(i.label()+" repeated frames, every "+std::to_string(s.repeatCount)+" frames from frame "+std::to_string(s.repeatPhase)+": "+entry->map.summary());
 }else{
  char*saved=nullptr;cadence::Map m;
  if(params->paramGetValue(i.parameters.at("repeat_groups"),&saved)==kOfxStatOK&&saved&&*saved&&decodeGroups(saved,range,s.repeatTolerance,m)){
   entry->map=std::move(m);
   adrlog::info(i.label()+" repeated frames, saved with the project: "+entry->map.summary());
  }else{
   if(!scan)return nullptr;
   const auto t0=std::chrono::steady_clock::now();
   std::array<int,4> bounds;int w,h;{Image first(i.source,range[0],e,"repeat detection");bounds=first.b;w=first.width();h=first.height();}
   require(w>=256&&w<=16384&&h>=256&&h<=16384,"Advanced Dirt Removal needs full frames of 256 to 16384 pixels per side");
   adrlog::info(i.label()+" repeated frames: comparing frames "+std::to_string(range[0])+".."+std::to_string(range[1])+" to find the copies"+(uiFetch?" (outside the render)":""));
   std::vector<float> rendered;if(renderTime!=kNoRenderTime&&!uiFetch)readSource(i,e,renderTime,w,h,bounds,rendered);
   if(progress){progress->done=0;progress->total=range[1]-range[0]+1;progress->phase=recovery_feedback::State::Running;}
   std::vector<double> diffs(size_t(range[1]-range[0]+1),0.);std::vector<float> previous,current;
   for(int t=range[0];t<=range[1];++t){
    if(progress){progress->done=t-range[0];recovery_feedback::pump();if(progress->cancel)return nullptr;}
    require(!fx->abort(e),"render aborted",kOfxStatFailed);
    readSource(i,e,t,w,h,bounds,current);
    // Resolve's GPU memory filled up: remember the failure for this shot so
    // later renders do not read it again, and show copies as Off until Detect
    // is chosen again in the Inspector (which compares outside the render).
    try{requireFetched(t,renderTime,current,rendered,"Repeated frames");}
    catch(const StaleFrames&){
     entry->map=cadence::identity(range[0],range[1]);entry->stale=true;
     adrlog::warn(i.label()+" repeated frames: shown as Off until Detect is chosen again in the Inspector");
     std::shared_ptr<const Instance::CadenceEntry> failed=entry;std::atomic_store(&i.cadenceCache,failed);return failed;
    }
    if(t>range[0])diffs[size_t(t-range[0])]=cadence::difference(previous.data(),current.data(),w,h);
    previous.swap(current);
   }
   double used=0;entry->map=cadence::detect(range[0],range[1],diffs,s.repeatTolerance,&used);
   if(progress)progress->done=range[1]-range[0]+1;
   char line[200];std::snprintf(line,sizeof line," repeated frames detected in %.1f s (copy threshold %.3g%%%s): ",std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count(),used<0?0.:used*100,s.repeatTolerance>0?", set by Copy tolerance":", automatic");
   adrlog::info(i.label()+line+entry->map.summary());
  }
 }
 std::shared_ptr<const Instance::CadenceEntry> result=entry;
 std::atomic_store(&i.cadenceCache,result);
 return result;
}
// A stroke drawn on any copy applies to the whole group: the cleaned picture is
// rendered once, for the group's first frame, and copied to the others.
paint::Document groupStrokes(paint::Document d,const cadence::Map&m){
 if(m.identity())return d;
 for(auto&s:d.strokes){
  const int a=std::max(s.first,m.first),b=std::min(s.last,m.last);if(a>b)continue;
  s.first=m.representative(a);s.last=m.hostSpan(m.toVirtual(b),m.toVirtual(b))[1];
 }
 return d;
}
// A request cancelled from its panel before any render started ends here, from
// any action, without needing the full render the host may never make (for
// example with Bypass on). Only atomics change, so metadata actions may call it.
bool dropCancelledRequest(Instance&i){
 auto feedback=std::atomic_load(&i.recoveryFeedback);
 if(!feedback||!feedback->cancel||i.recoveryState.load()!=Instance::Queued)return false;
 int queued=Instance::Queued;if(!i.recoveryState.compare_exchange_strong(queued,Instance::Cancelled))return false;
 i.calculateRequested=false;i.cancelCalculation=true;feedback->phase=recovery_feedback::State::Cancelled;
 adrlog::info(i.label()+" auto recovery: request cancelled before Resolve started it");
 return true;
}
void syncRecoveryFeedback(Instance&i){
 auto feedback=std::atomic_load(&i.recoveryFeedback);if(!feedback)return;
 dropCancelledRequest(i);
 if(feedback->cancel)i.cancelCalculation=true;
 feedback->done=i.recoveryDone.load();feedback->total=i.recoveryTotal.load();feedback->seconds=i.recoverySeconds.load();
 const int state=i.recoveryState.load();
 feedback->phase=state==Instance::Queued?recovery_feedback::State::Queued:state==Instance::Running?recovery_feedback::State::Running:state==Instance::Complete?recovery_feedback::State::Complete:state==Instance::Cancelled?recovery_feedback::State::Cancelled:recovery_feedback::State::Failed;
}
// Called only from InstanceChanged/interact actions, where OFX permits writes.
// A render only updates atomics and the optional host progress suite.
void refreshRecoveryUI(OfxImageEffectHandle e){
 // Some hosts immediately re-enter InstanceChanged before publishing the new value.
 static thread_local bool refreshing=false;
 if(refreshing||!params->paramSetValue||!isLiveInstance(e))return;
 struct RefreshScope {
  bool& active;
  explicit RefreshScope(bool& flag):active(flag){active=true;}
  ~RefreshScope(){active=false;}
 } scope(refreshing);
 auto&i=instance(e);syncRecoveryFeedback(i);const int state=i.recoveryState.load();
 if((state==Instance::Cancelled||state==Instance::Failed)&&i.restoreAutoOnCancel.exchange(false)){
  int current=0;auto h=i.parameters.at("auto_recovery");params->paramGetValue(h,&current);
  if(current!=i.recoveryPreviousAuto)params->paramSetValue(h,i.recoveryPreviousAuto.load());
 }
 const int done=i.recoveryDone.load(),total=i.recoveryTotal.load();const double secs=i.recoverySeconds.load();
 char text[256];
 switch(state){
  case Instance::Queued:std::snprintf(text,sizeof text,"Queued: waiting for Resolve to render this node (is Bypass off?)");break;
  case Instance::Running:std::snprintf(text,sizeof text,"%s %d/%d frames (%.0f%%), %.1f s",i.cancelCalculation?"Cancelling":"Calculating",done,total,100.*done/std::max(1,total),secs);break;
  case Instance::Complete:std::snprintf(text,sizeof text,"Complete: %d frames in %.1f s (%.2f s/frame)",done,secs,secs/std::max(1,done));break;
  case Instance::Cancelled:std::snprintf(text,sizeof text,"Cancelled: %d/%d frames saved",done,total);break;
  case Instance::Failed:std::snprintf(text,sizeof text,"Calculation failed: see Resolve's error and the diagnostic log");break;
  default:std::snprintf(text,sizeof text,"%s",i.dirtCheckPending?"Dirt check needs the whole shot: click Calculate recovery":"Not calculated in this session");break;
 }
 char*previous=nullptr;auto h=i.parameters.at("recovery_status");
 if(params->paramGetValue(h,&previous)==kOfxStatOK&&(!previous||std::strcmp(previous,text)))params->paramSetValue(h,text);
 if(params->paramGetPropertySet){OfxPropertySetHandle p=nullptr;
  if(params->paramGetPropertySet(i.parameters.at("recovery_calculate"),&p)==kOfxStatOK&&p){
   const char*label=state==Instance::Queued||state==Instance::Running?"Cancel calculation":"Calculate recovery";char*previousLabel=nullptr;
   if(prop->propGetString(p,kOfxPropLabel,0,&previousLabel)!=kOfxStatOK||!previousLabel||std::strcmp(previousLabel,label))prop->propSetString(p,kOfxPropLabel,0,label);
  }
 }
}
paint::Document frameStrokes(Instance&i,int time){
 char*text=nullptr;
 if(params->paramGetValueAtTime(i.parameters.at("paint_data"),time,&text)==kOfxStatOK&&text&&*text)return paint::decode(text);
 return {};
}
// Bounded lookback window for cold mid-shot jumps, previews, and Spanish passes.
// Sequential renders from frame 0 still keep one continuous sequence with full
// motion history. 8 frames back matched full-shot output exactly across fast
// pans and cuts, while preventing multi-node Resolve pipelines from replaying
// hundreds of upstream frames from frame 0 on every seek or stacked render.
constexpr int kWarmupBack=8,kLookAhead=4;
constexpr int kSpanishBack=8,kSpanishAhead=3;
bool spanishWindow(OfxImageEffectHandle e,int time){
 auto&i=instance(e);
 return paintHost()&&paint_ui::getInt(e,"paint_source_kind")==0&&!i.prepareRequested&&readSettings(i,time).maskMode==2;
}
// Frames cleaned from a fresh window around them instead of the shot's sequence.
bool cleansByWindow(OfxImageEffectHandle e,int time){return instance(e).relativeNeighbours||spanishWindow(e,time);}
// Key of a cleaned frame in the shared cache and per-node LRU window (without strokes).
std::string cleanKeyFor(Instance&i,const std::string&identity,const std::array<int,2>&range,int w,int h,int encoding,bool windowed,int time){
 std::ostringstream ck;ck<<i.id<<'|'<<i.generation<<'|'<<identity<<'|'<<range[0]<<'|'<<range[1]<<'|'<<w<<'x'<<h<<"|enc"<<encoding<<(windowed?"|spanish-window":"")<<"|frame"<<time;return ck.str();
}
// Any frame whose clean is already cached (in this node's LRU window or the
// shared cache) needs only its own frame from the host. Without this Resolve
// re-renders upstream nodes on every stroke edit, UI refresh, and stacked pass.
bool frameCleanCached(OfxImageEffectHandle e,int time,bool windowed){
 auto&i=instance(e);const int w=i.frameW.load(),h=i.frameH.load();if(!w||!h)return false;
 {const auto entry=shotCadence(i,e,readSettings(i,time),sourceRange(i),false);if(!entry)return false;time=entry->map.representative(time);}
 std::string identity;readControls(i,time,identity);
 const std::string key=cleanKeyFor(i,identity,sourceRange(i),w,h,readSettings(i,time).encoding,windowed,time);
 frame_cache::Cache::Frame frame;GpuFramePtr gpuFrame;uint64_t print=0;
 {
  std::lock_guard<std::mutex> g(i.pinLock);
  auto it=i.recent.find(key);
  if(it!=i.recent.end()){frame=it->second.frame;print=it->second.print;}
  else if(auto git=i.recentGpu.find(key);git!=i.recentGpu.end()){gpuFrame=git->second.frame;print=git->second.print;}
 }
 if(!frame&&!gpuFrame&&frame_cache::shared().capacity()>0){
  auto entry=frame_cache::shared().peek(key);
  frame=entry.first;print=entry.second;
 }
 if(!frame&&!gpuFrame)return false;
 // Keep this exact clean until the render that relies on the [t,t] promise.
 // Bound the hold table at 8 entries (evicting the oldest unrendered hold if
 // the host queried ahead while scrubbing and abandoned earlier frames).
 std::lock_guard<std::mutex> g(i.pinLock);
 if(i.pins.size()>=8&&!i.pins.count(key)){
  auto oldest=i.pins.begin();
  for(auto it=i.pins.begin();it!=i.pins.end();++it)if(it->second.order<oldest->second.order)oldest=it;
  i.pins.erase(oldest);
 }
 i.pins[key]=Instance::Pin{print,std::move(frame),++i.pinOrder,std::move(gpuFrame)};return true;
}
bool untouchedSpanish(OfxImageEffectHandle e,int time){
 auto&i=instance(e);
 if(readSettings(i,time).repeatMode)return false;  // a copy shows its group's first frame, never its own source
 if(!paintHost()||(paint_ui::getInt(e,"paint_source_kind")!=0||i.prepareRequested)||readSettings(i,time).maskMode!=2)return false;
 int on=0;params->paramGetValueAtTime(i.parameters.at("paint"),time,&on);
 const auto doc=frameStrokes(i,time);
 return (on||!doc.strokes.empty())&&!paint::anyOn(doc,time);
}
// Cineon log (black 95, white 685, film gamma 0.6) <-> linear; values as code / 1023.
const double cineonOffset=std::pow(10.0,(95.0-685.0)*0.002/0.6),cineonGain=1.0/(1.0-cineonOffset);
inline float cineonToLinearExact(float v){return float(cineonGain*std::pow(10.0,(double(v)*1023.0-685.0)*0.002/0.6)-(cineonGain-1.0));}
inline float linearToCineon(float v){return float((685.0+std::log10(std::max((double(v)+cineonGain-1.0)/cineonGain,1e-10))*0.6/0.002)/1023.0);}
struct Cineon10BitLut {
 uint32_t inBits[1024];
 float lin[1024];
 float logOfLin[1024];
 Cineon10BitLut() {
  for(int k=0;k<1024;++k) {
   const float vf=float(k)/1023.f;
   std::memcpy(&inBits[k],&vf,4);
   lin[k]=cineonToLinearExact(vf);
   logOfLin[k]=linearToCineon(lin[k]);
  }
 }
};
inline const Cineon10BitLut& cineonLut(){static const Cineon10BitLut lut;return lut;}
void toLinear(const float*in,size_t n,std::vector<float>&out){
 out.resize(n);
 const auto& lut=cineonLut();
 parallelRows(int(n/3/1024)+1,[&](int a,int b){
  const size_t k0=size_t(a)*3072,k1=std::min(n,size_t(b)*3072);
  for(size_t k=k0;k<k1;++k){
   const float v=in[k];
   if(v>=0.f&&v<=1.f){
    const int idx=int(v*1023.f+0.5f);
    uint32_t vb;std::memcpy(&vb,&v,4);
    if(vb==lut.inBits[idx]){out[k]=lut.lin[idx];continue;}
   }
   out[k]=cineonToLinearExact(v);
  }
 });
}
void toLinear(const std::vector<float>&in,std::vector<float>&out){toLinear(in.data(),in.size(),out);}
// Cineon: the engine's change, converted back to log, added to the original log values; exactly the source where nothing changed.
void cineonDelta(const std::vector<float>&src,const std::vector<float>&cleanedLinear,std::vector<float>&out){
 out.resize(src.size());
 const auto& lut=cineonLut();
 parallelRows(int(src.size()/3/1024)+1,[&](int a,int b){
  const size_t k0=size_t(a)*3072,k1=std::min(src.size(),size_t(b)*3072);
  for(size_t k=k0;k<k1;++k){
   const float sv=src[k],c=cleanedLinear[k];
   float ref;int hit=-1;
   if(sv>=0.f&&sv<=1.f){
    const int idx=int(sv*1023.f+0.5f);
    uint32_t vb;std::memcpy(&vb,&sv,4);
    if(vb==lut.inBits[idx]){ref=lut.lin[idx];hit=idx;}else ref=cineonToLinearExact(sv);
   }else ref=cineonToLinearExact(sv);
   out[k]=c==ref?sv:sv+(linearToCineon(c)-(hit>=0?lut.logOfLin[hit]:linearToCineon(ref)));
  }
 });
}
std::string defaultRecoveryFolder(){
#ifdef _WIN32
 const char*b=std::getenv("LOCALAPPDATA");return b?std::string(b)+"\\FabioColor\\AdvancedDirtRemoval\\Recovery":"";
#elif defined(__APPLE__)
 const char*h=std::getenv("HOME");return h?std::string(h)+"/Library/Application Support/FabioColor/AdvancedDirtRemoval/Recovery":"";
#else
 const char*x=std::getenv("XDG_DATA_HOME");const char*h=std::getenv("HOME");return x&&*x?std::string(x)+"/fabiocolor/advanced-dirt-removal/recovery":h?std::string(h)+"/.local/share/fabiocolor/advanced-dirt-removal/recovery":"";
#endif
}
std::string modelResourcePath(const char* filename){
 std::string bin=adrlog::pluginPath();  // <bundle>/Contents/<arch>/AdvancedDirtRemoval.ofx
 for(int up=0;up<2;++up){auto k=bin.find_last_of("/\\");if(k==std::string::npos)return "";bin.resize(k);}
 return bin+"/Resources/"+filename;
}
std::string recoveryModelPath(){
 if(const char*m=std::getenv("ADR_RECOVERY_MODEL"))return m;
 return modelResourcePath("recovery-model.bin");
}
std::string figueModelPath(){
 if(const char*m=std::getenv("ADR_FIGUE_MODEL"))return m;
 return modelResourcePath("figue-model.bin");
}
// Forward declaration so brush generation shares the cached Figue model with Figue check.
adr_figue* figueModel();
std::array<int,2> recoveryNeighbours(int f,int first,int last);

constexpr double kFigueBrushSoftness = .25;

// Called from the button's InstanceChanged action. Fetch the source frames
// without holding an adapter or engine lock: the host may reenter OFX here.
paint::Document calculateFigue(Instance& i,int time) {
 OfxRectD region{};
 check(fx->clipGetRegionOfDefinition(i.source,time,&region),"Dirt detection source region");
 OfxPropertySetHandle clipProps=nullptr;
 check(fx->clipGetPropertySet(i.source,&clipProps),"Dirt detection source properties");
 double par=1;
 prop->propGetDouble(clipProps,kOfxImagePropPixelAspectRatio,0,&par);
 require(std::isfinite(par)&&par>0,"Invalid source pixel aspect ratio for dirt detection");
 const double width=(region.x2-region.x1)/par,height=region.y2-region.y1;
 require(width>=1&&width<=16384&&height>=1&&height<=16384,"Invalid source picture size for dirt detection");
 paint::Document result;
 result.width=int(std::lround(width));result.height=int(std::lround(height));

 int w=0,h=0;
 std::array<int,4> bounds{};
 std::array<double,2> scale{};
 auto pixels=[&](int frame,const char* role) {
  Image image(i.source,frame,nullptr,role,true,&region);
  const std::array<double,2> imageScale{number(image.handle,kOfxImageEffectPropRenderScale,0),
                                        number(image.handle,kOfxImageEffectPropRenderScale,1)};
  if(frame==time){
   w=image.width();h=image.height();bounds=image.b;scale=imageScale;
   require(std::abs(w-width*scale[0])<=2&&std::abs(h-height*scale[1])<=2,
           "Dirt detection needs the full source picture");
  }else require(image.b==bounds&&imageScale==scale,"Dirt detection needs neighbours at the same picture size");
  std::vector<float> out(size_t(w)*h*3);
  parallelRows(h,[&](int first,int end){
   for(int y=first;y<end;++y)for(int x=0;x<w;++x)for(int c=0;c<3;++c)
    out[(size_t(y)*w+x)*3+c]=image.read(x,y,c);
  });
  return out;
 };
 const auto current=pixels(time,"Dirt detection current");
 const auto previous=pixels(time-1,"Dirt detection previous");
 const auto next=pixels(time+1,"Dirt detection next");

 char diagnostic[1024]{};
 std::array<adr_figue_box,ADR_FIND_DIRT_MAX_BOXES> boxes{};
 const int count=adr_find_dirt(figueModel(),previous.data(),current.data(),next.data(),w,h,
                               boxes.data(),int(boxes.size()),diagnostic,sizeof diagnostic);
 require(count>=0,diagnostic);
 for(int n=0;n<count;++n){
  const auto& box=boxes[n];
  paint::Stroke stroke;
  stroke.id=result.nextId++;stroke.first=stroke.last=time;stroke.shape=paint::Shape::Rectangle;
  stroke.softness=kFigueBrushSoftness;
  stroke.diameter=std::max(double(box.x1-box.x0)*result.width/w,double(box.y1-box.y0)*result.height/h);
  stroke.points={{double(box.x0)/w,1.-double(box.y0)/h,1},{double(box.x1)/w,1.-double(box.y1)/h,1}};
  result.strokes.push_back(std::move(stroke));
 }
 paint::validate(result);
 adrlog::info(i.label()+" Dirt detection frame "+std::to_string(time)+": "+std::to_string(count)+" brush proposals");
 return result;
}

paint::Document calculateFigueShot(OfxImageEffectHandle e,Instance& i,bool& cancelled,int& framesChecked,int& stoppedAtFrame) {
 cancelled=false;framesChecked=0;stoppedAtFrame=-1;
 const auto range=sourceRange(i);
 require(range[1]>range[0],"Dirt detection needs at least two frames in this clip.");
 OfxRectD region{};
 check(fx->clipGetRegionOfDefinition(i.source,range[0],&region),"Dirt detection source region");
 OfxPropertySetHandle clipProps=nullptr;
 check(fx->clipGetPropertySet(i.source,&clipProps),"Dirt detection source properties");
 double par=1;
 prop->propGetDouble(clipProps,kOfxImagePropPixelAspectRatio,0,&par);
 require(std::isfinite(par)&&par>0,"Invalid source pixel aspect ratio for dirt detection");
 const double width=(region.x2-region.x1)/par,height=region.y2-region.y1;
 require(width>=1&&width<=16384&&height>=1&&height<=16384,"Invalid source picture size for dirt detection");
 paint::Document result;
 result.width=int(std::lround(width));result.height=int(std::lround(height));

 // A native panel shows progress and takes Cancel while this runs on the
 // host's UI thread, which cannot redraw the inspector until it returns.
 auto feedback=std::make_shared<recovery_feedback::State>();
 feedback->title="Advanced Dirt Removal — Finding dirt";feedback->action="Checking";
 feedback->cancelledText="Cancelled: no dirt brushes added";feedback->waitsForRender=false;
 feedback->total=range[1]-range[0]+1;feedback->phase=recovery_feedback::State::Running;
 struct FinishFeedback{
  recovery_feedback::State&s;std::chrono::steady_clock::time_point t0;
  ~FinishFeedback(){s.seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();
   int running=recovery_feedback::State::Running;s.phase.compare_exchange_strong(running,recovery_feedback::State::Failed);recovery_feedback::pump();}
 } finishFeedback{*feedback,std::chrono::steady_clock::now()};
 if(paintHost())recovery_feedback::show(feedback);
 auto stopRequested=[&]{recovery_feedback::pump();return fx->abort(e)||feedback->cancel.load();};
 auto stop=[&]{cancelled=true;feedback->phase=recovery_feedback::State::Cancelled;return result;};

 int w=0,h=0;
 std::array<int,4> bounds{};
 std::array<double,2> scale{};
 std::map<int,std::vector<float>> cache;
 auto readFrame=[&](int frame)->const std::vector<float>& {
  auto it=cache.find(frame);
  if(it!=cache.end())return it->second;
  Image image(i.source,frame,nullptr,"Dirt detection shot",true,&region);
  const std::array<double,2> imageScale{number(image.handle,kOfxImageEffectPropRenderScale,0),
                                        number(image.handle,kOfxImageEffectPropRenderScale,1)};
  if(w==0){
   w=image.width();h=image.height();bounds=image.b;scale=imageScale;
   require(std::abs(w-width*scale[0])<=2&&std::abs(h-height*scale[1])<=2,
           "Dirt detection needs the full source picture");
  }else require(image.b==bounds&&imageScale==scale,"Dirt detection needs frames at the same picture size");
  std::vector<float> out(size_t(w)*h*3);
  parallelRows(h,[&](int first,int end){
   for(int y=first;y<end;++y)for(int x=0;x<w;++x)for(int c=0;c<3;++c)
    out[(size_t(y)*w+x)*3+c]=image.read(x,y,c);
  });
  return cache.emplace(frame,std::move(out)).first->second;
 };

 // Respect repeated-frame cadence when enabled so each distinct film frame is
 // analysed once and its Figue brushes hold across all copies of that frame.
 const Settings s=readSettings(i,range[0]);
 cadence::Map cad=cadence::identity(range[0],range[1]);
 if(s.repeatMode==1){
  cad=cadence::fixed(range[0],range[1],s.repeatCount,s.repeatPhase);
 }else if(s.repeatMode==2){
  if(auto cached=shotCadence(i,e,s,range,false))cad=cached->map;
  else{
   std::vector<double> diffs(size_t(range[1]-range[0]+1),0.);
   std::vector<float> prev;
   for(int t=range[0];t<=range[1];++t){
    if(stopRequested())return stop();
    feedback->done=t-range[0];
    const auto& cur=readFrame(t);
    if(t>range[0])diffs[size_t(t-range[0])]=cadence::difference(prev.data(),cur.data(),w,h);
    prev=cur;
    cache.erase(t);
   }
   cad=cadence::detect(range[0],range[1],diffs,s.repeatTolerance);
  }
 }

 const int count=cad.count();
 const auto vrange=cad.virtualRange();
 feedback->done=0;feedback->total=count;
 bool progressActive=false,progressIsV2=false;
 if(progressV2&&progressV2->progressStart&&progressV2->progressUpdate&&progressV2->progressEnd){
  progressIsV2=true;progressActive=progressV2->progressStart(e,"Finding dirt","adr-figue-shot")==kOfxStatOK;
 }else if(progressV1&&progressV1->progressStart&&progressV1->progressUpdate&&progressV1->progressEnd){
  progressActive=progressV1->progressStart(e,"Finding dirt")==kOfxStatOK;
 }
 struct EndProgress{OfxImageEffectHandle e;bool active,v2;~EndProgress(){if(active){if(v2)progressV2->progressEnd(e);else progressV1->progressEnd(e);}}} endProgress{e,progressActive,progressIsV2};

 adr_figue* model=figueModel();
 char diagnostic[1024]{};
 std::array<adr_figue_box,ADR_FIND_DIRT_MAX_BOXES> boxes{};
 for(int k=0;k<count;++k){
  feedback->done=k;
  if(stopRequested())return stop();
  if(progressActive){
   const double frac=double(k)/std::max(1,count);
   const auto st=progressIsV2?progressV2->progressUpdate(e,frac):progressV1->progressUpdate(e,frac);
   if(st==kOfxStatReplyNo)return stop();
  }
  const int vf=vrange[0]+k;
  const auto nb=recoveryNeighbours(vf,vrange[0],vrange[1]);
  const int curT=cad.toHost(vf), prevT=cad.toHost(nb[0]), nextT=cad.toHost(nb[1]);
  const auto& cur=readFrame(curT);
  const auto& prev=readFrame(prevT);
  const auto& next=readFrame(nextT);
  const int nboxes=adr_find_dirt(model,prev.data(),cur.data(),next.data(),w,h,boxes.data(),int(boxes.size()),diagnostic,sizeof diagnostic);
  require(nboxes>=0,diagnostic);
  const auto span=cad.hostSpan(vf,vf);
  ++framesChecked;
  bool limitHit=false;
  for(int n=0;n<nboxes;++n){
   if(result.strokes.size()>=4096){stoppedAtFrame=span[0];limitHit=true;break;}
   const auto& box=boxes[n];
   paint::Stroke stroke;
   stroke.id=result.nextId++;stroke.first=span[0];stroke.last=span[1];stroke.shape=paint::Shape::Rectangle;
   stroke.softness=kFigueBrushSoftness;
   stroke.diameter=std::max(double(box.x1-box.x0)*result.width/w,double(box.y1-box.y0)*result.height/h);
   stroke.points={{double(box.x0)/w,1.-double(box.y0)/h,1},{double(box.x1)/w,1.-double(box.y1)/h,1}};
   result.strokes.push_back(std::move(stroke));
  }
  const int keepFrom=k>0?cad.toHost(vf):curT;
  for(auto it=cache.begin();it!=cache.end();)if(it->first<keepFrom)it=cache.erase(it);else ++it;
  if(limitHit)break;
 }
 if(progressActive){if(progressIsV2)progressV2->progressUpdate(e,1.0);else progressV1->progressUpdate(e,1.0);}
 feedback->done=framesChecked;feedback->total=framesChecked;feedback->phase=recovery_feedback::State::Complete;
 paint::validate(result);
 adrlog::info(i.label()+" Dirt detection shot "+std::to_string(range[0])+".."+std::to_string(range[1])+": "+std::to_string(result.strokes.size())+" brush proposals over "+std::to_string(framesChecked)+" frames");
 return result;
}
// Weight files are immutable during a host session; install updates with the
// host closed. Hash once per path, before looking up any saved probability map.
std::string modelIdentity(const std::string&path,const char*what){
 static std::mutex lock;static std::map<std::string,std::string> identities;
 std::lock_guard<std::mutex> guard(lock);
 auto known=identities.find(path);if(known!=identities.end())return known->second;
 std::ifstream file(path,std::ios::binary);require(bool(file),std::string(what)+" unavailable: "+path,kOfxStatFailed);
 adr_tools::Sha256 hash;std::array<char,65536> buffer{};
 while(file){file.read(buffer.data(),buffer.size());hash.update(buffer.data(),size_t(file.gcount()));}
 require(file.eof(),std::string(what)+" read failed: "+path,kOfxStatFailed);
 const auto digest=hash.hex();identities.emplace(path,digest);return digest;
}
std::string recoveryModelIdentity(){return modelIdentity(recoveryModelPath(),"auto recovery model");}
std::string figueModelIdentity(){return modelIdentity(figueModelPath(),"Dirt detection model (this build has none; turn Dirt check off)");}
std::mutex figueMutex;adr_figue* figueEngine=nullptr;
adr_figue* figueModel(){
 std::lock_guard<std::mutex> g(figueMutex);
 if(!figueEngine){char error[1024]={};const auto path=figueModelPath();figueEngine=adr_figue_create(context(),path.c_str(),error,sizeof error);
  require(figueEngine,std::string("Dirt check: the dirt detection model is unavailable (")+path+"): "+error+". Use a build that includes the dirt detection model, or turn Dirt check off.",kOfxStatFailed);
  adrlog::info("Dirt detection model loaded: "+path+", sha256 "+figueModelIdentity());}
 return figueEngine;
}
// Figue check: Figue looks at the picture auto recovery produced (this frame
// and its neighbours, as restored) and every spot it recognises as dirt keeps
// its repair: inside its boxes, repaired pixels get probability 0. Returns the
// number of boxes.
int figueCheck(const float*prev,const float*cur,const float*next,int w,int h,std::vector<uint8_t>&p,int&vetoed){
 std::array<adr_figue_box,ADR_FIGUE_MAX_BOXES> boxes{};char error[1024]={};
 const int count=adr_figue_frame(figueModel(),prev,cur,next,w,h,boxes.data(),error,sizeof error);
 require(count>=0,std::string("Dirt check: ")+error,kOfxStatFailed);
 vetoed=0;
 for(int n=0;n<count;++n){const auto&b=boxes[size_t(n)];
  for(int y=std::max(0,b.y0);y<std::min(h,b.y1);++y)for(int x=std::max(0,b.x0);x<std::min(w,b.x1);++x){
   auto&v=p[size_t(y)*w+x];if(v>1){v=1;++vetoed;}}}
 return count;
}
// The picture auto recovery gives at this confidence: the original where the
// matte gives it back, the repair elsewhere (input encoding).
void restoredPicture(const std::vector<float>&src,const float*cleaned,const std::vector<uint8_t>&p,double confidence,std::vector<float>&out){
 const uint8_t cut=uint8_t(1+std::nearbyint(confidence*254));out.resize(src.size());
 for(size_t k=0;k<p.size();++k)for(int c=0;c<3;++c)out[k*3+c]=p[k]>=cut?src[k*3+c]:cleaned[k*3+c];
}
std::mutex recoveryMutex;adr_recovery* recoveryEngine=nullptr;
adr_recovery* recoveryModel(){
 std::lock_guard<std::mutex> g(recoveryMutex);
 if(!recoveryEngine){char error[1024]={};const auto path=recoveryModelPath();recoveryEngine=adr_recovery_create(context(),path.c_str(),error,sizeof error);
  require(recoveryEngine,std::string("auto recovery model unavailable (")+path+"): "+error,kOfxStatFailed);adrlog::info("auto recovery model loaded: "+path+", sha256 "+recoveryModelIdentity());}
 return recoveryEngine;
}
bool makeDirs(const std::string&path){
 for(size_t k=1;k<=path.size();++k)if(k==path.size()||path[k]=='/'||path[k]=='\\'){const std::string cur=path.substr(0,k);
#ifdef _WIN32
  _mkdir(cur.c_str());
#else
  mkdir(cur.c_str(),0755);
#endif
 }
 struct stat st{};return stat(path.c_str(),&st)==0;
}
// One folder per model and shot: weight hash, cleaning controls, encoding,
// frame range, geometry and first source frame pixels. Old folders stay intact.
std::string recoveryShotFolder(Instance&i,OfxImageEffectHandle e,const Settings&s,const std::string&identity,const std::array<int,2>&range,int w,int h,const std::array<int,4>&bounds){
 std::ostringstream id;id<<identity<<'|'<<range[0]<<'|'<<range[1]<<'|'<<w<<'x'<<h<<"|enc"<<s.encoding<<"|model-sha256:"<<recoveryModelIdentity();
 // Figue check looks at the picture restored at this confidence.
 if(s.figue)id<<"|figue-sha256:"<<figueModelIdentity()<<"|confidence:"<<float(s.confidence);
 const std::string idText=id.str();std::string shot;
 {std::lock_guard<std::mutex> g(i.recoveryIdLock);if(i.recoveryIdFor==idText)shot=i.recoveryId;}
 if(shot.empty()){
  // The shot's first frame, coarsely: Resolve delivers the same frame with
  // differences of about 1e-5 inside and outside a render, so an exact hash
  // would name a different folder for mattes calculated from the UI thread.
  std::vector<float> first;readSource(i,e,range[0],w,h,bounds,first);
  adr_tools::Sha256 sh;sh.update(idText.data(),idText.size());sh.update("|first-frame-tiles-v2",21);
  constexpr int tx=8,ty=6;
  for(int b=0;b<ty;++b)for(int a=0;a<tx;++a){
   const int x0=a*w/tx,x1=(a+1)*w/tx,y0=b*h/ty,y1=(b+1)*h/ty;double sum=0;
   for(int y=y0;y<y1;++y){const float*row=first.data()+(size_t(y)*w+x0)*3;for(int x=0;x<(x1-x0)*3;++x)sum+=row[x];}
   const int32_t level=int32_t(std::lround(sum/std::max<size_t>(1,size_t(x1-x0)*(y1-y0)*3)*64));sh.update(&level,sizeof level);
  }
  shot=sh.hex().substr(0,20);
  std::lock_guard<std::mutex> g(i.recoveryIdLock);i.recoveryId=shot;i.recoveryIdFor=idText;
 }
 const std::string base=s.folder.empty()?defaultRecoveryFolder():s.folder;
 require(!base.empty(),"auto recovery: no folder for the matte",kOfxStatFailed);
 return base+"/shot-"+shot;
}
std::string recoveryFile(const std::string&dir,int time){return dir+"/frame-"+std::to_string(time)+".adrp";}
// Probability map file: "ADRP", width, height, then (run length uint32, value uint8) pairs.
void saveProbability(const std::string&dir,int time,int w,int h,const std::vector<uint8_t>&p){
 require(makeDirs(dir),"auto recovery: cannot create "+dir,kOfxStatFailed);
 const std::string tmp=recoveryFile(dir,time)+".tmp";
 {std::ofstream f(tmp,std::ios::binary);f.write("ADRP",4);int32_t g[2]={w,h};f.write(reinterpret_cast<const char*>(g),8);
  for(size_t k=0;k<p.size();){size_t j=k;while(j<p.size()&&p[j]==p[k]&&j-k<0xffffffffu)++j;uint32_t n=uint32_t(j-k);f.write(reinterpret_cast<const char*>(&n),4);f.write(reinterpret_cast<const char*>(&p[k]),1);k=j;}
  require(bool(f),"auto recovery: cannot write "+tmp,kOfxStatFailed);}
 std::remove(recoveryFile(dir,time).c_str());require(std::rename(tmp.c_str(),recoveryFile(dir,time).c_str())==0,"auto recovery: cannot store the matte",kOfxStatFailed);
}
bool loadProbability(const std::string&dir,int time,int w,int h,std::vector<uint8_t>&p){
 std::ifstream f(recoveryFile(dir,time),std::ios::binary);if(!f)return false;
 char magic[4];int32_t g[2];f.read(magic,4);f.read(reinterpret_cast<char*>(g),8);if(!f||std::memcmp(magic,"ADRP",4)||g[0]!=w||g[1]!=h)return false;
 p.assign(size_t(w)*h,0);size_t k=0;uint32_t n;uint8_t v;
 while(k<p.size()&&f.read(reinterpret_cast<char*>(&n),4)&&f.read(reinterpret_cast<char*>(&v),1)){if(n>p.size()-k)return false;std::fill(p.begin()+k,p.begin()+k+n,v);k+=n;}
 return k==p.size();
}
std::string probCacheKey(const std::string&dir,int time,int w,int h){
 return dir+"|"+std::to_string(time)+"|"+std::to_string(w)+"x"+std::to_string(h);
}
void putProbabilityCached(Instance&i,const std::string&dir,int time,int w,int h,std::shared_ptr<const std::vector<uint8_t>> data){
 if(!data||data->size()!=size_t(w)*h)return;
 const std::string k=probCacheKey(dir,time,w,h);
 const size_t sz=data->size();
 std::lock_guard<std::mutex> g(i.probCacheLock);
 auto& slot=i.probCache[k];
 if(slot.data)i.probCacheBytes-=slot.data->size();
 slot=Instance::ProbCacheEntry{std::move(data),++i.probCacheClock};
 i.probCacheBytes+=sz;
 constexpr size_t kMaxProbBytes=256u*1024u*1024u;
 while(i.probCache.size()>32||i.probCacheBytes>kMaxProbBytes){
  auto victim=i.probCache.end();
  for(auto it=i.probCache.begin();it!=i.probCache.end();++it){
   if(it->first==k&&i.probCache.size()>1)continue;
   if(victim==i.probCache.end()||it->second.used<victim->second.used)victim=it;
  }
  if(victim==i.probCache.end())break;
  i.probCacheBytes-=victim->second.data->size();i.probCache.erase(victim);
 }
}
bool loadProbabilityCached(Instance&i,const std::string&dir,int time,int w,int h,std::shared_ptr<const std::vector<uint8_t>>&out){
 const std::string k=probCacheKey(dir,time,w,h);
 {
  std::lock_guard<std::mutex> g(i.probCacheLock);
  auto it=i.probCache.find(k);
  if(it!=i.probCache.end()&&it->second.data&&it->second.data->size()==size_t(w)*h){
   it->second.used=++i.probCacheClock;out=it->second.data;return true;
  }
 }
 auto p=std::make_shared<std::vector<uint8_t>>();
 if(!loadProbability(dir,time,w,h,*p))return false;
 out=p;
 putProbabilityCached(i,dir,time,w,h,out);
 return true;
}
// The previous and next source frames, mirrored inside the shot at its ends (as in training).
std::array<int,2> recoveryNeighbours(int f,int first,int last){
 const int p=f-1>=first?f-1:f+2<=last?f+2:f+1<=last?f+1:f;
 const int n=f+1<=last?f+1:f-2>=first?f-2:f-1>=first?f-1:f;
 return {p,n};
}
// Scores one frame. cleaned is in the input encoding (after the Cineon delta), like the sources.
// With repeated frames the neighbours are the neighbouring distinct film frames.
std::array<int,2> recoveryNeighbours(int f,const cadence::Map&m){
 const auto v=m.virtualRange();const auto nb=recoveryNeighbours(m.toVirtual(f),v[0],v[1]);return {m.toHost(nb[0]),m.toHost(nb[1])};
}
void computeProbability(Instance&i,OfxImageEffectHandle e,int time,const cadence::Map&cad,int w,int h,const std::array<int,4>&bounds,const std::vector<float>&cur,const float*cleaned,std::vector<uint8_t>&p){
 const auto nb=recoveryNeighbours(time,cad);
 std::vector<float> prev,next;readSource(i,e,nb[0],w,h,bounds,prev);readSource(i,e,nb[1],w,h,bounds,next);
 p.assign(size_t(w)*h,0);char error[2048]={};const auto t0=std::chrono::steady_clock::now();
 const int spots=adr_recovery_frame(recoveryModel(),prev.data(),cur.data(),next.data(),cleaned,w,h,size_t(w)*12,ADR_RECOVERY_INPUT_VIDEO,p.data(),error,sizeof error);
 require(spots>=0,std::string("auto recovery: ")+error,kOfxStatFailed);
 char line[160];std::snprintf(line,sizeof line," auto recovery frame %d: %d spots scored in %.0f ms",time,spots,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count());adrlog::info(i.label()+line);
}
struct RecoveryProgress {
 OfxImageEffectHandle effect;Instance&item;bool active=false,v2=false;
 std::chrono::steady_clock::time_point start=std::chrono::steady_clock::now();
 RecoveryProgress(OfxImageEffectHandle e,Instance&i,int total):effect(e),item(i){
  item.recoveryDone=0;item.recoveryTotal=total;item.recoverySeconds=0;item.recoveryState=Instance::Running;syncRecoveryFeedback(item);
  if(progressV2&&progressV2->progressStart&&progressV2->progressUpdate&&progressV2->progressEnd){v2=true;active=progressV2->progressStart(e,"Calculating recovery","adr-recovery")==kOfxStatOK;}
  if(!active&&progressV1&&progressV1->progressStart&&progressV1->progressUpdate&&progressV1->progressEnd){v2=false;active=progressV1->progressStart(e,"Calculating recovery")==kOfxStatOK;}
  adrlog::info(i.label()+(active?" auto recovery: host progress started":" auto recovery: host progress unavailable; status refreshes in the inspector"));
 }
 void update(int done){
  item.recoveryDone=done;item.recoverySeconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
  syncRecoveryFeedback(item);
  if(active){const double value=double(done)/std::max(1,item.recoveryTotal.load());
   const auto result=v2?progressV2->progressUpdate(effect,value):progressV1->progressUpdate(effect,value);
   if(result==kOfxStatReplyNo)item.cancelCalculation=true;
  }
  if(uiFetch)recovery_feedback::pump();  // a panel sharing the UI thread (macOS) takes its Cancel
  if(item.cancelCalculation||fx->abort(effect)){item.recoveryState=Instance::Cancelled;throw Error(kOfxStatFailed,"render aborted: recovery calculation cancelled");}
 }
 ~RecoveryProgress(){syncRecoveryFeedback(item);if(active){if(v2)progressV2->progressEnd(effect);else progressV1->progressEnd(effect);}}
};
// Whole-shot analysis is driven from a render, never from the UI's image-fetch
// callback. Existing valid mattes avoid both classification and repair work.
// renderTime: the frame being rendered when the pass runs inside a render.
void calculateShot(OfxImageEffectHandle e,Instance&i,int renderTime=kNoRenderTime){
 const auto t0=std::chrono::steady_clock::now();
 auto range=sourceRange(i);
 std::array<int,4> bounds;int w,h;{Image first(i.source,range[0],e,"auto recovery");bounds=first.b;w=first.width();h=first.height();}
 require(w>=256&&w<=16384&&h>=256&&h<=16384,"Advanced Dirt Removal needs full frames of 256 to 16384 pixels per side");
 // Inside a render, the frame being rendered: every other frame must differ from it (requireFetched).
 std::vector<float> rendered;if(renderTime!=kNoRenderTime&&!uiFetch)readSource(i,e,renderTime,w,h,bounds,rendered);
 std::string identity;adr_controls c=readControls(i,range[0],identity);const Settings s=readSettings(i,range[0]);if(s.encoding)c.extended_range=1;
 // Repeated frames: one matte per distinct film frame, saved under its first frame.
 const auto cadenceEntry=shotCadence(i,e,s,range,true,nullptr,renderTime);const cadence::Map&cad=cadenceEntry->map;const int count=cad.count();
 if(cadenceEntry->stale)throw StaleFrames(kOfxStatFailed,"Auto recovery: the repeated frames of this shot are not known yet. Choose Detect again in Repeated frames.");
 const std::string dir=recoveryShotFolder(i,e,s,identity,range,w,h,bounds);
 adrlog::info(i.label()+" auto recovery: calculating frames "+std::to_string(range[0])+".."+std::to_string(range[1])+" into "+dir);
 RecoveryProgress progress(e,i,count);progress.update(0);
 std::vector<bool> cached(size_t(count),false);std::vector<uint8_t> p;int done=0;
 for(int k=0;k<count;++k){cached[k]=loadProbability(dir,cad.toHost(range[0]+k),w,h,p);if(cached[k])++done;progress.update(done);}
 // Figue check needs every frame's restored picture: an incomplete shot is calculated again in full.
 if(s.figue&&done<count){std::fill(cached.begin(),cached.end(),false);done=0;progress.update(0);}
 if(done==count){
  i.restoreAutoOnCancel=false;i.recoveryState=Instance::Complete;
  adrlog::info(i.label()+" auto recovery: reused all "+std::to_string(count)+" saved mattes; no cleaning or classification");return;
 }
 char error[2048]={};adr_sequence* seq=adr_sequence_create(context(),&c,w,h,count,error,sizeof error);require(seq,std::string("auto recovery: ")+error,kOfxStatFailed);
 std::map<int,std::vector<float>> src;auto get=[&](int t)->const std::vector<float>&{auto&v=src[t];if(v.empty()){readSource(i,e,t,w,h,bounds,v);requireFetched(t,renderTime,v,rendered,"Auto recovery");}return v;};
 std::vector<int> saved;auto save=[&](int t,const std::vector<uint8_t>&matte){saveProbability(dir,t,w,h,matte);putProbabilityCached(i,dir,t,w,h,std::make_shared<std::vector<uint8_t>>(matte));saved.push_back(t);};
 std::vector<float> out(size_t(w)*h*3),lin,enc;p.resize(size_t(w)*h);
 // Figue check: each frame waits for its next neighbour's restored picture,
 // then Figue checks it (prev, frame, next; mirrored at the shot ends) and the
 // matte is saved. At most three restored frames are held.
 struct Restored{int time;std::vector<float> picture;std::vector<uint8_t> p;};
 std::deque<Restored> pending;int figueBoxes=0,figueVetoed=0,unmatchedSpots=0,unmatchedPixels=0;
 auto check=[&](size_t k){
  auto&cur=pending[k];const auto&prev=k>0?pending[k-1]:pending.size()>k+1?pending[k+1]:cur;const auto&next=pending.size()>k+1?pending[k+1]:k>0?pending[k-1]:cur;
  int vetoed=0;figueBoxes+=figueCheck(prev.picture.data(),cur.picture.data(),next.picture.data(),w,h,cur.p,vetoed);figueVetoed+=vetoed;
  save(cur.time,cur.p);
 };
 try{
  while(adr_sequence_next_output(seq)>=0){
   progress.update(done);
   const bool reuse=cached[size_t(adr_sequence_next_output(seq))];
   const int f=reuse?adr_sequence_skip(seq,error,sizeof error):adr_sequence_pull(seq,out.data(),size_t(w)*12,error,sizeof error);require(f>=-1,std::string("auto recovery: ")+error,kOfxStatFailed);
   if(f==-1){const int sidx=adr_sequence_next_source(seq);require(sidx>=0,"auto recovery: sequence stalled",kOfxStatFailed);
    const auto&raw=get(cad.toHost(range[0]+sidx));const float*push=raw.data();if(s.encoding){toLinear(raw,lin);push=lin.data();}
    {const int pushed=adr_sequence_push(seq,push,size_t(w)*12,error,sizeof error);require(pushed==0,std::string("auto recovery: ")+error,kOfxStatFailed);}continue;}
   const int time=cad.toHost(range[0]+f);const auto nb=recoveryNeighbours(time,cad);
   if(!reuse){
    const float*cleaned=out.data();if(s.encoding){cineonDelta(get(time),out,enc);cleaned=enc.data();}
    const int spots=adr_recovery_frame(recoveryModel(),get(nb[0]).data(),get(time).data(),get(nb[1]).data(),cleaned,w,h,size_t(w)*12,ADR_RECOVERY_INPUT_VIDEO,p.data(),error,sizeof error);
    require(spots>=0,std::string("auto recovery: ")+error,kOfxStatFailed);
    if(s.figue){
     int px=0;const int kept=adr_dirt_unmatched(get(nb[0]).data(),get(time).data(),get(nb[1]).data(),cleaned,w,h,p.data(),&px,error,sizeof error);
     require(kept>=0,std::string("Dirt check: ")+error,kOfxStatFailed);unmatchedSpots+=kept;unmatchedPixels+=px;
     pending.push_back({time,{},p});restoredPicture(get(time),cleaned,p,s.confidence,pending.back().picture);
     if(pending.size()>=2){check(pending.size()-2);if(pending.size()>2)pending.pop_front();}
    }else save(time,p);
    ++done;
   }
   const int keepFrom=cad.toHost(std::max(range[0],range[0]+f-2));
   for(auto it=src.begin();it!=src.end();)if(it->first<keepFrom)it=src.erase(it);else ++it;
   progress.update(done);
   if(!reuse&&done%10==0)adrlog::info(i.label()+" auto recovery: "+std::to_string(done)+"/"+std::to_string(count)+" frames");
  }
 if(s.figue&&!pending.empty())check(pending.size()-1);  // the last frame
 }catch(const StaleFrames&){
  // Frames next to the rendered one cannot be judged: their mattes may come from wrong pictures.
  for(int t:saved)if(std::abs(t-renderTime)<=9)std::remove(recoveryFile(dir,t).c_str());
  adr_sequence_destroy(seq);adr_context_trim(context());throw;
 }catch(...){adr_sequence_destroy(seq);adr_context_trim(context());throw;}
 adr_sequence_destroy(seq);adr_context_trim(context());  // the whole-shot pass's buffers
 if(s.figue)adrlog::info(i.label()+" Dirt check: "+std::to_string(unmatchedSpots)+" spots found in neither neighbouring frame ("+std::to_string(unmatchedPixels)+" pixels) and "+std::to_string(figueBoxes)+" dirt boxes over "+std::to_string(count)+" frames; "+std::to_string(figueVetoed)+" more pixels kept repaired that auto recovery would have given back or left eligible");
 const double secs=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();
 i.recoverySeconds=secs;i.restoreAutoOnCancel=false;i.recoveryState=Instance::Complete;
 char line[200];std::snprintf(line,sizeof line," auto recovery: %d frames calculated in %.0f s (%.2f s/frame)",done,secs,secs/std::max(1,done));adrlog::info(i.label()+line);
}
// Detect's groups, saved with the project (UI/interact actions only: they write a parameter).
void saveGroups(Instance&i){
 const auto range=sourceRange(i);const Settings s=readSettings(i,range[0]);if(s.repeatMode!=2)return;
 auto entry=std::atomic_load(&i.cadenceCache);if(!entry||entry->stale||entry->key!=cadenceKey(i,s,range))return;
 const std::string text=encodeGroups(range,s.repeatTolerance,entry->map);
 char*old=nullptr;auto h=i.parameters.at("repeat_groups");
 if(params->paramSetValue&&(params->paramGetValue(h,&old)!=kOfxStatOK||!old||text!=old))params->paramSetValue(h,text.c_str());
}
bool userEdited(OfxPropertySetHandle in){char*r=nullptr;return in&&prop->propGetString(in,kOfxPropChangeReason,0,&r)==kOfxStatOK&&r&&!std::strcmp(r,kOfxChangeUserEdited);}
// Resolve: whole-shot passes run on its UI thread, outside any render (see
// uiFetch), with the native progress panel; Resolve's controls wait meanwhile.
void calculateShotOnUiThread(OfxImageEffectHandle e,Instance&i){
 i.cancelCalculation=false;i.recoveryDone=0;i.recoveryTotal=0;i.recoveryState=Instance::Queued;i.calculateRequested=false;
 auto feedback=std::make_shared<recovery_feedback::State>();feedback->waitsForRender=false;
 std::atomic_store(&i.recoveryFeedback,feedback);recovery_feedback::show(feedback);
 refreshRecoveryUI(e);
 adrlog::info(i.label()+" auto recovery: whole-shot calculation runs now, outside the render");
 {
  UiFetchScope ui;
  try{calculateShot(e,i);i.dirtCheckPending=false;}
  catch(const std::exception&ex){
   const bool cancelled=std::strstr(ex.what(),"render aborted")!=nullptr||i.cancelCalculation;
   i.recoveryState=cancelled?Instance::Cancelled:Instance::Failed;
   if(cancelled)adrlog::info(i.label()+" auto recovery: cancelled");
   else{adrlog::error(i.label()+" auto recovery: "+ex.what());if(messages)messages->message(e,kOfxMessageError,"adr","%s",ex.what());}
  }
 }
 syncRecoveryFeedback(i);recovery_feedback::pump();
 saveGroups(i);
 // Render again: the viewer picks up the new mattes.
 int n=0;params->paramGetValue(i.parameters.at("recovery_request"),&n);if(params->paramSetValue)params->paramSetValue(i.parameters.at("recovery_request"),(n+1)%1000000);
 refreshRecoveryUI(e);
}
// Resolve: Repeated frames set to Detect (or a new Copy tolerance) compares the shot now.
void detectRepeatsOnUiThread(OfxImageEffectHandle e,Instance&i){
 const auto range=sourceRange(i);const Settings s=readSettings(i,range[0]);if(s.repeatMode!=2)return;
 auto feedback=std::make_shared<recovery_feedback::State>();
 feedback->title="Advanced Dirt Removal — Repeated frames";feedback->action="Comparing";
 feedback->cancelledText="Cancelled: the shot is compared when Resolve renders it";feedback->waitsForRender=false;
 feedback->total=range[1]-range[0]+1;feedback->phase=recovery_feedback::State::Running;
 const auto t0=std::chrono::steady_clock::now();
 recovery_feedback::show(feedback);
 try{
  UiFetchScope ui;
  const auto entry=shotCadence(i,e,s,range,true,feedback.get());
  if(!entry)feedback->phase=recovery_feedback::State::Cancelled;
  else{feedback->done=feedback->total.load();feedback->phase=recovery_feedback::State::Complete;}
 }catch(const std::exception&ex){
  feedback->phase=recovery_feedback::State::Failed;adrlog::error(i.label()+" repeated frames: "+ex.what());
  if(messages)messages->message(e,kOfxMessageError,"adr","%s",ex.what());
 }
 feedback->seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();recovery_feedback::pump();
 saveGroups(i);
}
// Resolve: turning Dirt check (or Auto recovery with Dirt check) on calculates the shot now.
void dirtCheckChanged(OfxImageEffectHandle e,Instance&i){
 int on=0,figue=0,spanish=0;
 params->paramGetValue(i.parameters.at("auto_recovery"),&on);params->paramGetValue(i.parameters.at("figue_check"),&figue);params->paramGetValue(i.parameters.at("mask_mode"),&spanish);
 if(!figue||!on){i.dirtCheckPending=false;refreshRecoveryUI(e);return;}
 if(spanish==1||i.recoveryState==Instance::Queued||i.recoveryState==Instance::Running)return;
 calculateShotOnUiThread(e,i);
}
// The optional Mask input as coverage m and stroke colour s (white 1, black 0) per source pixel, top-down.
bool readMask(Instance&i,int time,int w,int h,const std::array<int,4>&bounds,std::vector<float>&m,std::vector<float>&s){
#if ADR_HOST_GPU_TRANSPORT
 adr_host::HostContextScope hostContext;
#endif
 if(!i.mask)return false;
 OfxPropertySetHandle cp=nullptr;if(fx->clipGetPropertySet(i.mask,&cp)!=kOfxStatOK)return false;int connected=0;prop->propGetInt(cp,kOfxImageClipPropConnected,0,&connected);if(!connected)return false;
 OfxPropertySetHandle img=nullptr;if(fx->clipGetImage(i.mask,time,nullptr,&img)!=kOfxStatOK||!img)return false;
 struct Release{OfxPropertySetHandle h;~Release(){releaseHostImage(h);}}release{img};
 const std::string depth=str(img,kOfxImageEffectPropPixelDepth),comp=str(img,kOfxImageEffectPropComponents);
 const int ch=comp==kOfxImageComponentRGBA?4:comp==kOfxImageComponentRGB?3:comp==kOfxImageComponentAlpha?1:0;
 const int bytes=depth==kOfxBitDepthFloat?4:depth==kOfxBitDepthHalf||depth==kOfxBitDepthShort?2:depth==kOfxBitDepthByte?1:0;
 require(ch&&bytes,"Mask input: unsupported image format",kOfxStatFailed);
 std::array<int,4> mb{};check(prop->propGetIntN(img,kOfxImagePropBounds,4,mb.data()),"mask bounds");const int stride=integer(img,kOfxImagePropRowBytes);
 void*data=nullptr;check(prop->propGetPointer(img,kOfxImagePropData,0,&data),"mask pixels");
#if ADR_HOST_METAL_TRANSPORT
 std::unique_ptr<adr_host::MetalImage> metalMask;
 if(hostMetalQueue) {
  require(mb[2]>mb[0]&&mb[3]>mb[1]&&int64_t(mb[2])-mb[0]<=16384&&int64_t(mb[3])-mb[1]<=16384&&stride>0&&int64_t(stride)>=int64_t(mb[2]-mb[0])*ch*bytes,"Metal mask: invalid bounds/rowBytes");
  const size_t length=size_t(mb[3]-mb[1]-1)*size_t(stride)+size_t(mb[2]-mb[0])*ch*bytes;
  metalMask=adr_host::stageMetalImage(hostMetalQueue,data,length,true);data=metalMask->data();
 }
#elif ADR_HOST_GPU_TRANSPORT
 std::unique_ptr<adr_host::GpuImage> gpuMask;
 if(adr_host::gpuTransportActive()){
  require(mb[2]>mb[0]&&mb[3]>mb[1]&&int64_t(mb[2])-mb[0]<=16384&&int64_t(mb[3])-mb[1]<=16384&&stride>0&&int64_t(stride)>=int64_t(mb[2]-mb[0])*ch*bytes,"GPU mask: invalid bounds/rowBytes");
  const size_t length=size_t(mb[3]-mb[1]-1)*size_t(stride)+size_t(mb[2]-mb[0])*ch*bytes;
  gpuMask=adr_host::stageGpuImage(data,length,true);data=gpuMask->data();
 }
#endif
 auto val=[&](const char*px,int c)->float{const char*q=px+c*bytes;if(bytes==4){float v;std::memcpy(&v,q,4);return v;}if(bytes==1)return uint8_t(*q)/255.f;uint16_t v;std::memcpy(&v,q,2);return depth==kOfxBitDepthHalf?decodeHalf(v):v/65535.f;};
 m.assign(size_t(w)*h,0.f);s.assign(size_t(w)*h,1.f);
 // On canvas hosts the mask is read at the same pixel position (outside its window is 0). On
 // resolution-independent hosts a mask at another resolution is mapped by position (normalised coordinates).
 static const bool byPosition=positionMappedMasks();const bool pixelMapped=!byPosition||(mb[2]-mb[0]==w&&mb[3]-mb[1]==h);const int mw=mb[2]-mb[0],mh=mb[3]-mb[1];
 parallelRows(h,[&](int y0,int y1){for(int y=y0;y<y1;++y){const int Y=pixelMapped?bounds[3]-1-y:mb[1]+int((h-1-y+.5)*mh/h);if(Y<mb[1]||Y>=mb[3])continue;const char*row=static_cast<const char*>(data)+int64_t(Y-mb[1])*stride;
  for(int x=0;x<w;++x){const int X=pixelMapped?bounds[0]+x:mb[0]+int((x+.5)*mw/w);if(X<mb[0]||X>=mb[2])continue;const char*px=row+int64_t(X-mb[0])*ch*bytes;
   float a,r;if(ch==1){a=val(px,0);r=a;}else if(ch==3){a=val(px,0);r=a;}else{a=val(px,3);r=val(px,0);}
   a=std::min(1.f,std::max(0.f,a));const size_t k=size_t(y)*w+x;m[k]=a;s[k]=a>1e-6f?std::min(1.f,std::max(0.f,r/a)):1.f;}}});
 return true;
}
// High frequency view (display only): per channel, (picture - Gaussian(picture, sigma)) * gain + 0.5.
// Separable Gaussian, edges clamped. Both passes accumulate weighted differences
// from the centre pixel, so a flat area is exactly 0.5.
void highFrequency(std::vector<float>&rgb,int w,int h,double sigma,double gain){
 sigma=std::max(sigma,1e-3);const int r=std::max(1,int(std::ceil(3*sigma)));
 std::vector<float> wt(size_t(r)+1);double sum=0;for(int t=0;t<=r;++t){wt[t]=float(std::exp(-.5*t*t/(sigma*sigma)));sum+=t?2*wt[t]:wt[t];}
 for(auto&v:wt)v=float(v/sum);
 // Horizontal: hd = Gh*x - x. Vertical: Gv*(hd + x) - x, i.e. blur - x.
 std::vector<float> hd(rgb.size());
 parallelRows(h,[&](int y0,int y1){for(int y=y0;y<y1;++y){const float*row=&rgb[size_t(y)*w*3];float*dst=&hd[size_t(y)*w*3];
  for(int x=0;x<w;++x)for(int c=0;c<3;++c){const float centre=row[x*3+c];float acc=0;
   for(int t=1;t<=r;++t){const int a=std::max(0,x-t),b=std::min(w-1,x+t);acc+=wt[t]*((row[a*3+c]-centre)+(row[b*3+c]-centre));}
   dst[x*3+c]=acc;}}});
 std::vector<float> out(rgb.size());const float g=float(gain);const size_t n=size_t(w)*3;
 parallelRows(h,[&](int y0,int y1){std::vector<float> acc(n);for(int y=y0;y<y1;++y){const float*xr=&rgb[size_t(y)*n];const float*hr=&hd[size_t(y)*n];
  for(size_t k=0;k<n;++k)acc[k]=wt[0]*hr[k];
  for(int t=1;t<=r;++t){const float*ha=&hd[size_t(std::max(0,y-t))*n],*hb=&hd[size_t(std::min(h-1,y+t))*n],*xa=&rgb[size_t(std::max(0,y-t))*n],*xb=&rgb[size_t(std::min(h-1,y+t))*n];const float q=wt[t];
   for(size_t k=0;k<n;++k)acc[k]+=q*((ha[k]+(xa[k]-xr[k]))+(hb[k]+(xb[k]-xr[k])));}
  float*o=&out[size_t(y)*n];for(size_t k=0;k<n;++k)o[k]=.5f-acc[k]*g;}});
 rgb.swap(out);
}
// Final picture: recovery gate (auto matte, mask, limits), blend, then the chosen view. Exactly the
// repair wherever the gate is 1 and the applied amount is 1, exactly the source where it is 0.
// Paint (strokes painted in the viewer) sits over the Mask input: paint value P
// and coverage T (paint::Layers); the mask shows through (1 - T).
void finish(const Settings&s,int time,int w,int h,const std::vector<float>&src,const float*rep,const std::vector<uint8_t>&matte,bool haveMask,
            const std::vector<float>&mm,const std::vector<float>&ms,const paint::Layers*painted,std::vector<float>&out){
 out.resize(size_t(w)*h*3);
 const bool autoOn=!matte.empty();const bool frameOk=!s.frames||(time>=s.first&&time<=s.last);
 const float thr=float(s.threshold/100.0);
 parallelRows(h,[&](int y0,int y1){for(int y=y0;y<y1;++y)for(int x=0;x<w;++x){
  const size_t k=size_t(y)*w+x;const float A=autoOn?float(matte[k]):0.f;const float m=haveMask?mm[k]:0.f,st=haveMask?ms[k]:1.f;
  const float P=painted?painted->value[k]:0.f,T=painted?painted->touched[k]:0.f;
  float gate;
  if(s.maskMode==0)gate=1.f-A;
  else if(s.maskMode==1)gate=1.f-(autoOn?A*(1.f-m)*(1.f-T)+st*m*(1.f-T)+P:m*(1.f-T)+P);
  else gate=m*(1.f-T)+P;
  if(s.rect){const double nx=(x+.5)/w,ny=1.0-(y+.5)/h,f=std::max(s.feather,1e-6);
   gate*=float(std::min(std::min(std::max((s.aw/2-std::fabs(nx-s.ax))/f,0.0),1.0),std::min(std::max((s.ah/2-std::fabs(ny-s.ay))/f,0.0),1.0)));}
  if(!frameOk)gate=0;
  const float g=std::max(0.f,std::min(1.f,gate*float(s.amount)));
  float res[3],sv[3];
  for(int c=0;c<3;++c){sv[c]=src[k*3+c];const float rv=rep[k*3+c];res[c]=g<=0?sv[c]:g>=1?rv:sv[c]+(rv-sv[c])*g;}
  float*o=&out[k*3];
  const float d=std::max(std::fabs(res[0]-sv[0]),std::max(std::fabs(res[1]-sv[1]),std::fabs(res[2]-sv[2])));
  switch(s.view){
   case 0:o[0]=res[0];o[1]=res[1];o[2]=res[2];break;
   case 1:o[0]=sv[0];o[1]=sv[1];o[2]=sv[2];break;
   case 2:{const bool left=(x+.5)/w<s.wipe;for(int c=0;c<3;++c)o[c]=left?sv[c]:res[c];break;}
   case 3:for(int c=0;c<3;++c)o[c]=std::fabs(res[c]-sv[c])*float(s.gain);break;
   case 4:{const float changed=std::min(d*float(s.redIntensity),1.f);const float red=d>thr?changed:0.f;const float op=red*float(s.redOpacity);
    const float lum=(0.2126f*sv[0]+0.7152f*sv[1]+0.0722f*sv[2])*float(s.gray);o[0]=lum*(1-op)+op;o[1]=lum*(1-op);o[2]=lum*(1-op);break;}
   case 5:o[0]=o[1]=o[2]=g;break;
   case 6:o[0]=o[1]=o[2]=std::min(d*float(s.redIntensity),1.f);break;
   case 8:o[0]=res[0];o[1]=res[1];o[2]=res[2];break; // filtered below
   default:o[0]=o[1]=o[2]=A;break;
  }
 }});
 if(s.view==8)highFrequency(out,w,h,s.hfSigma*s.renderScale,s.hfGain);
}
#include "prepare_shot.h"
#include "preview_render.h"
OfxStatus render(OfxImageEffectHandle e,OfxPropertySetHandle in){
 auto&i=instance(e);
 struct CompleteTiming {
  Instance& i;int frame;bool success=false;
  std::chrono::steady_clock::time_point start=std::chrono::steady_clock::now();
  ~CompleteTiming(){if(success){char line[180];std::snprintf(line,sizeof line," frame %d complete render %.3f ms (includes fetch, masks, blend, validation and output)",frame,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());adrlog::info(i.label()+line);}}
 } completeTiming{i,frameTime(in)};
 const double sx=number(in,kOfxImageEffectPropRenderScale,0),sy=number(in,kOfxImageEffectPropRenderScale,1);
 require(sx>0&&sx<=1&&sy>0&&sy<=1,"Invalid render scale");
 if(sx!=1.||sy!=1.){
  // A queued calculation only starts in a full render. Count thumbnails so the
  // panel can tell the user that Resolve is drawing them but not this node.
  if(!dropCancelledRequest(i)&&i.calculateRequested){auto feedback=std::atomic_load(&i.recoveryFeedback);if(feedback&&feedback->phase.load()==recovery_feedback::State::Queued&&feedback->thumbnailsWhileQueued++==0)adrlog::info(i.label()+" auto recovery: Resolve is rendering thumbnails but not this node; waiting for a full render");}
  return renderPreview(e,in,i,sx,sy);
 }
 try{
#if ADR_HOST_METAL_TRANSPORT
  HostMetalScope transport(in);
  if(hostMetalQueue&&i.rendered==0)adrlog::info(i.label()+" using Metal host image transport (engine unchanged)");
#elif ADR_HOST_GPU_TRANSPORT
  HostGpuScope transport(in);
  if(adr_host::gpuTransportActive()&&i.rendered==0)adrlog::info(i.label()+" using "+adr_host::gpuTransportName()+" host image transport (engine unchanged)");
#endif
  if(persistentMessages)persistentMessages->clearPersistentMessage(e);
  int time=frameTime(in);auto range=sourceRange(i);require(time>=range[0]&&time<=range[1],"time outside source");
  // Repeated frames: every copy is rendered as the first frame of its group
  // (same source, strokes, mask and matte), so all copies get identical
  // pixels; the engine sees each distinct film frame once (virtual times).
  const int hostTime=time;
  const auto cadenceEntry=shotCadence(i,e,readSettings(i,time),range,true,nullptr,hostTime);const cadence::Map&cad=cadenceEntry->map;
  if(cadenceEntry->stale&&persistentMessages)persistentMessages->setPersistentMessage(e,kOfxMessageWarning,"adr","%s","Repeated frames: Resolve could not read the whole shot during playback, so copies are treated as Off. Set Repeated frames to Off and back to Detect to compare the shot.");
  time=cad.representative(hostTime);
  const int vtime=cad.toVirtual(time);const auto vrange=cad.virtualRange();
  const auto fetchStart=std::chrono::steady_clock::now();
  Image source(i.source,time,e,"current",false,nullptr,true);
  const double currentFetchMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-fetchStart).count();
  Image output(i.output,hostTime,e,"output",false,nullptr,true);int w=source.width(),h=source.height();
  require(w>=256&&w<=16384&&h>=256&&h<=16384,"Advanced Dirt Removal needs full frames of 256 to 16384 pixels per side");require(source.b==output.b&&source.channels==output.channels,"output geometry/components differ");
  const char* hostTransportTag=nullptr;
  void* hostCompatHandle=nullptr;
  void* hostQueueHandle=nullptr;
#if ADR_HOST_METAL_TRANSPORT
  if(hostMetalQueue){hostTransportTag="metal";hostCompatHandle=hostMetalQueue;hostQueueHandle=hostMetalQueue;}
#elif ADR_HOST_GPU_TRANSPORT
  if(adr_host::gpuTransportActive()&&adr_host::gpuTransportBackend()==adr_host::GpuBackend::Cuda){
   hostTransportTag="cuda";hostCompatHandle=adr_host::gpuHostContext();hostQueueHandle=adr_host::gpuHostQueue();
  }
#endif
  const bool directGpu=hostTransportTag!=nullptr&&source.rawGpuPtr!=nullptr&&output.rawGpuPtr!=nullptr&&
                       source.depth==PixelDepth::Float&&output.depth==PixelDepth::Float&&!hashLogDir()&&
                       adr_context_host_gpu_compatible(context(),hostTransportTag,hostCompatHandle)==1;
  if(!directGpu){source.ensureStaged(true);output.ensureStaged(false);}
  else if(!i.directGpuLogged){i.directGpuLogged=true;adrlog::info(i.label()+" using zero-copy GPU-to-GPU host transport ("+hostTransportTag+")");}
  auto window=renderWindow(e,in,source.b);
  std::string identity;adr_controls c=readControls(i,time,identity);const Settings st=readSettings(i,time);if(st.encoding)c.extended_range=1;
  if(i.prepareRequested)prepareShot(e,i);
  // Windowed Spanish output is kept apart from full-shot output in the shared cache.
  bool windowed=cleansByWindow(e,time);i.frameW=w;i.frameH=h;
  std::ostringstream key;
  auto makeKey=[&]{key.str("");key.clear();key<<identity<<'|'<<range[0]<<'|'<<range[1]<<'|'<<w<<'x'<<h<<'|'<<i.generation<<"|enc"<<st.encoding<<(windowed?"|spanish-window":"")<<"|cadence"<<cad.signature();};
  makeKey();
  const int sourceKind=paint_ui::getInt(e,"paint_source_kind");
  const bool prepared=sourceKind!=0;
  require(!prepared||cad.identity(),"Repeated frames work with Clean this clip only. Set Repeated frames to Off to use an additional or prepared source.");
  if(!prepared&&st.mode&&st.maskMode!=2&&!dropCancelledRequest(i)&&i.calculateRequested.exchange(false)){
   try{calculateShot(e,i,hostTime);}catch(const Error&ex){i.recoveryState=std::strstr(ex.what(),"render aborted")?Instance::Cancelled:Instance::Failed;syncRecoveryFeedback(i);throw;}catch(...){i.recoveryState=Instance::Failed;syncRecoveryFeedback(i);throw;}
  }
  const int index=time-range[0],count=range[1]-range[0]+1;
  const auto traceStart=std::chrono::steady_clock::now();double tFetch=0,tEngine=0;
  const int traceLive=i.sequence?adr_sequence_next_output(i.sequence):-1;
  const char* traceWhat=i.cachedFrame==time?"cached":"render";
  // Paint: strokes on this frame, and the recent-frames cache while painting.
  int paintOn=0;params->paramGetValueAtTime(i.parameters.at("paint"),time,&paintOn);
  const auto strokes=groupStrokes(frameStrokes(i,time),cad);
  const bool painted=paint::anyOn(strokes,time);
  const bool builtInBrush=paintHost()&&(paintOn||!strokes.strokes.empty());
  const bool skipCleaning=!prepared&&st.maskMode==2&&builtInBrush&&!painted;
  // A changed key (controls, encoding, source, cleaning route) restarts the
  // engine, except on untouched Spanish frames, which never use it.
  if(!prepared&&!skipCleaning&&key.str()!=i.key){if(std::getenv("ADR_DEBUG")&&!i.key.empty())std::fprintf(stderr,"adr key change instance=%p\n",(void*)&i);i.close();traceWhat="render";}
  if(painted)require(strokes.width==w&&strokes.height==h,"The picture size changed since these strokes were painted ("+std::to_string(strokes.width)+"x"+std::to_string(strokes.height)+", now "+std::to_string(w)+"x"+std::to_string(h)+")");
  // Cleaned-frame caches. The engine's picture never depends on strokes,
  // so a stroke edit, a downstream stacked node, or a scrub reuses the exact
  // cleaned frame instead of restarting the temporal engine. Every hit requires
  // this frame's source to be bit-identical to the one that was cleaned.
  std::vector<float>& currentSource=i.currentSourceBuf;
  GpuFramePtr currentSourceGpu;
  bool haveCurrentSource=false,haveCurrentPrint=false,sourceAllAlphaOne=false,currentAll10Bit=false;
  uint64_t currentPrint=0;double tShared=0;bool sharedHit=false;
  // Pack directly up-front when finishing/Cineon will definitely need currentSource;
  // otherwise fingerprint directly on source rows without writing a 150 MB buffer.
  const bool needCurrentRgb=st.encoding||st.mode||painted||st.maskMode==2||st.rect||st.frames||st.amount<1||st.view!=0;
  auto ensureCurrentSourceGpu=[&]{
   if(!currentSourceGpu){
    auto t0=std::chrono::steady_clock::now();
    char err[1024]={};float lo=0,hi=0;int aOne=0,a10=0;uint64_t pr=0;
    adr_gpu_frame* f=adr_gpu_unpack_host_image(context(),source.rawGpuPtr,source.rawGpuBytes,hostQueueHandle,w,h,source.stride,source.channels,st.encoding?1:0,&pr,&lo,&hi,&aOne,&a10,err,sizeof(err));
    require(f!=nullptr,std::string(err[0]?err:"GPU host unpack failed"),kOfxStatFailed);
    currentSourceGpu=makeGpuFrame(f);currentPrint=pr;sourceAllAlphaOne=(aOne!=0);currentAll10Bit=(a10!=0);haveCurrentPrint=true;
    const double dt=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
    recordSourceDiagnostics(i,source,time,lo,hi,currentFetchMs,dt);
    tShared+=dt;
   }
  };
  auto ensureCurrentSource=[&]{
   if(!haveCurrentSource){
    auto t0=std::chrono::steady_clock::now();
    if(directGpu&&currentSourceGpu){
     currentSource.resize(size_t(w)*h*3);
     char err[1024]={};
     require(adr_gpu_frame_download(currentSourceGpu.get(),currentSource.data(),err,sizeof(err))==0,std::string(err[0]?err:"GPU source download failed"),kOfxStatFailed);
    }else{
     currentPrint=packSource(i,e,source,time,w,h,currentSource,currentFetchMs,&sourceAllAlphaOne);
     haveCurrentPrint=true;
    }
    haveCurrentSource=true;
    tShared+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
   }
  };
  auto sourcePrint=[&]{
   if(!haveCurrentPrint){
    auto t0=std::chrono::steady_clock::now();
    if(directGpu){
     if(st.encoding){
      ensureCurrentSourceGpu();
      return currentPrint;
     }
     char err[1024]={};float lo=0,hi=0;int aOne=0,a10=0;uint64_t pr=0;
     const int stScan=adr_gpu_scan_host_image(context(),source.rawGpuPtr,source.rawGpuBytes,hostQueueHandle,w,h,source.stride,source.channels,0,&pr,&lo,&hi,&aOne,&a10,err,sizeof(err));
     require(stScan==0,std::string(err[0]?err:"GPU host scan failed"),kOfxStatFailed);
     currentPrint=pr;sourceAllAlphaOne=(aOne!=0);currentAll10Bit=(a10!=0);haveCurrentPrint=true;
     const double dt=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
     recordSourceDiagnostics(i,source,time,lo,hi,currentFetchMs,dt);
     tShared+=dt;
     return currentPrint;
    }
    if(needCurrentRgb){
     currentPrint=packSource(i,e,source,time,w,h,currentSource,currentFetchMs,&sourceAllAlphaOne);
     haveCurrentSource=true;
    }else{
     currentPrint=scanAndFingerprintSource(i,e,source,time,w,h,currentFetchMs,&sourceAllAlphaOne);
    }
    haveCurrentPrint=true;
    tShared+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
   }
   return currentPrint;};
  if(!prepared&&!skipCleaning){
   const auto print=sourcePrint();
   // An upstream edit changes the picture too, but then it matches neither picture of the
   // previous frame; with relative neighbours it repeats or follows that frame.
   auto seen=[&](const std::map<int,uint64_t>&m,int t){auto f=m.find(t);return f!=m.end()&&f->second==print;};
   if(auto ahead=i.fetchedPrints.find(time);!i.relativeNeighbours&&cad.identity()&&ahead!=i.fetchedPrints.end()&&ahead->second!=print&&(seen(i.sourcePrints,time-1)||seen(i.fetchedPrints,time-1))){
    i.relativeNeighbours=true;i.close();windowed=true;makeKey();traceWhat="render";
    adrlog::info(i.label()+" frame "+std::to_string(time)+" differs from the copy fetched while rendering an earlier frame: the host gives neighbouring frames relative to the frame being rendered (for example a clip whose frame rate differs from the timeline). Each frame is now cleaned from its own neighbours, which is slower.");
   }
   auto prior=i.sourcePrints.find(time);
   if(prior!=i.sourcePrints.end()&&prior->second!=print){
    // Hosts may omit a Source-change notification. A changed current source
    // invalidates motion history and every local/shared frame for this instance.
    i.close();++i.generation;makeKey();
    traceWhat="render";adrlog::info(i.label()+" source changed; discarded cached cleaning and motion history");
   }
   i.sourcePrints[time]=print;
  }
  const std::string cleanKey=cleanKeyFor(i,identity,range,w,h,st.encoding,windowed,time);
  // Only nodes with strokes, Spanish nodes or masked nodes re-render whole shots on
  // each edit ("paint" is on by default, so it does not count). Ordinary
  // playback and renders must not hold extra frames in the shared cache: on long
  // shots that filled memory and swap (issue #9). Every node still keeps its own
  // small bounded LRU window (i.recent) inside the shared process-wide cap.
  const bool paintingNode=!strokes.strokes.empty()||st.maskMode==2||clipConnected(i.mask);
  if(i.sharedReason<0||i.sharedReason!=int(paintingNode)){i.sharedReason=int(paintingNode);adrlog::info(i.label()+(paintingNode?" keeps cleaned frames for painting (paint ":" keeps no cleaned frames (paint ")+std::to_string(paintOn)+", strokes "+std::to_string(strokes.strokes.size())+", mode "+std::to_string(st.maskMode)+", mask input "+std::to_string(int(clipConnected(i.mask)))+")");}
  const bool useShared=paintingNode&&!prepared&&!skipCleaning&&frame_cache::shared().capacity()>0;
  if(!prepared&&!skipCleaning){
   frame_cache::Cache::Frame localHit,pinned;GpuFramePtr localGpuHit,pinnedGpu;uint64_t localPrint=0,localGpuPrint=0,pinnedPrint=0;
   {
    std::lock_guard<std::mutex> g(i.pinLock);
    if(auto pit=i.pins.find(cleanKey);pit!=i.pins.end()){pinned=std::move(pit->second.frame);pinnedGpu=std::move(pit->second.gpuFrame);pinnedPrint=pit->second.print;i.pins.erase(pit);}
    if(i.cachedFrame!=time){
     if(auto rit=i.recent.find(cleanKey);rit!=i.recent.end()){localHit=rit->second.frame;localPrint=rit->second.print;rit->second.used=++i.recentClock;}
     if(auto git=i.recentGpu.find(cleanKey);git!=i.recentGpu.end()){localGpuHit=git->second.frame;localGpuPrint=git->second.print;git->second.used=++i.recentClock;}
    }
   }
   if(i.cachedFrame!=time&&localGpuHit&&localGpuPrint==sourcePrint()){
    i.cachedGpu=std::move(localGpuHit);i.cached=localHit&&localPrint==localGpuPrint?std::move(localHit):nullptr;i.cachedFrame=time;if(i.key.empty())i.key=key.str();traceWhat="cached";
   }else if(i.cachedFrame!=time&&localHit&&localPrint==sourcePrint()){
    i.cached=std::move(localHit);i.cachedGpu.reset();i.cachedFrame=time;if(i.key.empty())i.key=key.str();traceWhat="cached";
   }
   if(useShared&&i.cachedFrame!=time&&frame_cache::shared().contains(cleanKey)){
    const uint64_t print=sourcePrint();auto t0=std::chrono::steady_clock::now();
    if(auto hit=frame_cache::shared().find(cleanKey,print)){i.cached=hit;i.cachedGpu.reset();i.cachedFrame=time;if(i.key.empty())i.key=key.str();traceWhat="cached";sharedHit=true;}
    tShared+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
   }
   // Frames-needed promised the host that this cached frame needs only itself:
   // use the clean it held even if both caches evicted it before render ran.
   if(i.cachedFrame!=time&&(pinned||pinnedGpu)&&pinnedPrint==sourcePrint()){
    i.cached=std::move(pinned);i.cachedGpu=std::move(pinnedGpu);i.cachedFrame=time;if(i.key.empty())i.key=key.str();traceWhat="cached";sharedHit=useShared&&i.cached!=nullptr;
   }
  }
  std::vector<float> working;std::shared_ptr<const std::vector<float>> original,preparedClean;
  if(sourceKind==2){
   require(paint_ui::preparationAvailable(),"Experimental prepared shot is disabled; select Clean this clip");
   require(paintHost(),"Prepared shot is supported inside DaVinci Resolve only");
   const auto folder=paint_ui::getText(e,"prepare_folder");
   const auto info=paint_source::sourceInfo(folder);
   require(info.width==w&&info.height==h&&std::abs(info.fps-number(properties(e),kOfxImageEffectPropFrameRate))<1e-8,"Prepared shot geometry/rate mismatch");
   paint_source::requireSourceFrame(folder,time);
   std::ifstream manifest(paint_source::fs::u8path(folder)/"shot.txt");int encoding=-1;manifest>>encoding;
   require(bool(manifest)&&encoding==st.encoding,"Prepared shot input encoding changed; prepare again");
   if(i.sequence||i.history||!i.key.empty())i.close();
   auto pair=i.preparedFrames.get(folder,time,w,h);original=pair.original;
   packSource(i,e,source,time,w,h,currentSource,currentFetchMs);haveCurrentSource=true;
   require(currentSource.size()==original->size()&&std::memcmp(currentSource.data(),original->data(),currentSource.size()*sizeof(float))==0,"Prepared shot source changed; switch to Clean this clip and prepare again");
   preparedClean=pair.cleaned;
  }else if(prepared){
   require(paintHost(),"Additional source painting is supported inside DaVinci Resolve only");
   require(st.encoding==0,"Additional source: use Video input encoding with matching original/processed values");
   require(st.mode==0,"Additional source: set Auto recovery to Off");
   if(originalConnected(i)){
    original=readOriginal(i,e,time,w,h);
    if(!i.originalLogged){i.originalLogged=true;adrlog::info(i.label()+" additional source from the "+(clipConnected(i.original)?"Additional source":"mask")+" input: painting blends the processed picture and the additional source, cleaning engine bypassed");}
   }else if(paint_ui::getText(e,"paint_source_folder").empty()){
    // Nothing connected yet: keep the viewer usable with the processed picture.
    packSource(i,e,source,time,w,h,currentSource,currentFetchMs);haveCurrentSource=true;original=std::make_shared<const std::vector<float>>(currentSource);
    if(persistentMessages)persistentMessages->setPersistentMessage(e,kOfxMessageWarning,"adr","%s","Connect the aligned original to the effect's second input (Additional source). Showing the processed picture.");
    if(!i.originalWarned){i.originalWarned=true;adrlog::warn(i.label()+" additional source not connected (Additional source input "+(i.original?"present":"missing")+", mask input "+(i.mask?"present":"missing")+"; neither reported connected): showing the processed picture");}
   }else{
   const auto folder=paint_ui::getText(e,"paint_source_folder");
    const auto info=paint_source::sourceInfo(folder);
    require(info.width==w&&info.height==h,"Prepared original dimensions differ from the working image");
    require(std::abs(info.fps-number(properties(e),kOfxImageEffectPropFrameRate))<1e-8,"Prepared original frame rate differs from the working image");
    const long long frame=static_cast<long long>(time)+paint_ui::getInt(e,"paint_source_offset");
    require(frame>=-1000000000&&frame<=1000000000,"Prepared original frame offset is outside the supported range");
    paint_source::requireSourceFrame(folder,frame);original=i.originalSource.getPreview(folder,int(frame),w,h).original;
   }
   if(i.sequence||i.history||!i.key.empty())i.close();
   packSource(i,e,source,time,w,h,working,currentFetchMs);
   if(originalConnected(i)&&time!=i.comparedFrame&&original->size()==working.size()){
    // Logged when it changes: whether the additional source really carries another picture.
    i.comparedFrame=time;size_t differ=0;double largest=0;for(size_t k=0;k<working.size();++k){const double d=std::fabs(double((*original)[k])-working[k]);if(d>0){++differ;largest=std::max(largest,d);}}
    char line[220];std::snprintf(line,sizeof line," additional source (%s input) frame %d: %zu of %zu samples differ from the processed picture (largest %.4f)%s",clipConnected(i.original)?"Additional source":"mask",time,differ,working.size(),largest,differ?"":"; the additional source carries the same picture");
    const int state=(differ?1:0)+(clipConnected(i.original)?2:0);
    if(state!=i.compareState){i.compareState=state;if(differ)adrlog::info(i.label()+line);else adrlog::warn(i.label()+line);}
   }
   if(!originalConnected(i))adrlog::info(i.label()+" prepared original frame "+std::to_string(time+paint_ui::getInt(e,"paint_source_offset"))+": input is the processed image, cleaning engine bypassed");
  }else if(skipCleaning){
   // Empty Spanish frames have no repair contribution. Do not start, advance,
   // replace or pollute the cleaned-frame cache; a later stroke still needs
   // the genuine cleaned picture. Diagnostic views use this same original.
   if(directGpu&&!st.mode&&st.view==0&&window==source.b&&source.channels==output.channels){
    (void)sourcePrint();  // validates finite on GPU (6 KB stats) & updates source diagnostics
    traceWhat="untouched";
    adrlog::info(i.label()+" Spanish frame "+std::to_string(time)+": no active strokes; zero-copy GPU passthrough");
    require(!fx->abort(e),"render aborted",kOfxStatFailed);
    char err[1024]={};
    const int stCopy=adr_gpu_copy_host_image(context(),source.rawGpuPtr,source.rawGpuBytes,output.rawGpuPtr,output.rawGpuBytes,hostQueueHandle,w,h,source.stride,output.stride,output.channels,err,sizeof(err));
    require(stCopy==0,std::string(err[0]?err:"GPU host passthrough copy failed"),kOfxStatFailed);
    completeTiming.success=true;
    return kOfxStatOK;
   }
   packSource(i,e,source,time,w,h,working,currentFetchMs,&sourceAllAlphaOne);traceWhat="untouched";
   adrlog::info(i.label()+" Spanish frame "+std::to_string(time)+": no active strokes; current source only, cleaning engine bypassed");
  }else if(i.cachedFrame!=time){
   char error[2048]={};
   GpuFramePtr pulledGpu;
   const bool gpuFp64Cineon=directGpu&&adr_context_supports_fp64_cineon(context())!=0;
   auto pushGpuFrame=[&](adr_sequence* seq,const GpuFramePtr& gf,bool all10Bit){
    if(!st.encoding||all10Bit||gpuFp64Cineon){
     const int cinMode=!st.encoding?0:(all10Bit?1:2);
     const int pushed=adr_sequence_push_gpu(seq,gf.get(),cinMode,error,sizeof(error));
     require(pushed==0,std::string("Advanced Dirt Removal upload: ")+error,kOfxStatFailed);
    }else{
     i.rgbBuf.resize(size_t(w)*h*3);
     require(adr_gpu_frame_download(gf.get(),i.rgbBuf.data(),error,sizeof(error))==0,std::string("Advanced Dirt Removal upload: ")+error,kOfxStatFailed);
     toLinear(i.rgbBuf.data(),i.rgbBuf.size(),i.linBuf);
     const int pushed=adr_sequence_push(seq,i.linBuf.data(),size_t(w)*12,error,sizeof(error));
     require(pushed==0,std::string("Advanced Dirt Removal upload: ")+error,kOfxStatFailed);
    }
   };
   if(windowed){
    // A fresh sequence over this frame's window only; no motion history.
    if(i.sequence)adr_sequence_destroy(i.sequence);i.sequence=nullptr;
    if(i.history)adr_history_destroy(i.history);i.history=nullptr;
    int first=std::max(vrange[0],vtime-kSpanishBack),last=std::min(vrange[1],vtime+kSpanishAhead);
    // Relative neighbours: the host repeats the clip's first or last picture for times
    // beyond it, and a repeated picture beside this frame would hide its dirt. Fetch the
    // window first and leave out the repeats at either end.
    std::vector<std::vector<float>> held;
    if(i.relativeNeighbours){
     const int n=last-first+1,t=vtime-first;held.resize(size_t(n));std::vector<uint64_t> prints(static_cast<size_t>(n));
     for(int k=0;k<n;++k){
      require(!fx->abort(e),"render aborted",kOfxStatFailed);
      if(k==t){prints[size_t(k)]=sourcePrint();continue;}
      auto tf=std::chrono::steady_clock::now();
      prints[size_t(k)]=readSource(i,e,cad.toHost(first+k),w,h,source.b,held[size_t(k)]);
      tFetch+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tf).count();
     }
     int a=0,b=n-1;
     while(a<t&&prints[size_t(a)]==prints[size_t(a+1)])++a;
     while(b>t&&prints[size_t(b)]==prints[size_t(b-1)])--b;
     held.erase(held.begin()+b+1,held.end());held.erase(held.begin(),held.begin()+a);
     last=first+b;first+=a;
    }
    const int target=vtime-first;
    std::unique_ptr<adr_sequence,void(*)(adr_sequence*)> seq(adr_sequence_create(context(),&c,w,h,last-first+1,error,sizeof(error)),adr_sequence_destroy);
    require(seq!=nullptr,std::string("Advanced Dirt Removal sequence: ")+error,kOfxStatFailed);
    i.key=key.str();i.first=range[0];
    if(hashLogDir())hashLog("window "+std::to_string(w)+"x"+std::to_string(h)+" first="+std::to_string(first)+" last="+std::to_string(last)+" target="+std::to_string(time)+" key="+i.key);
    const bool useWindowGpu=directGpu&&!i.relativeNeighbours;
    if(!useWindowGpu)i.scratch=floatPool()->acquire(size_t(w)*h*3);
    std::vector<float>& rgb=i.rgbBuf;std::vector<float>& lin=i.linBuf;
    for(int next=adr_sequence_next_output(seq.get());next>=0&&next<=target;next=adr_sequence_next_output(seq.get())){
     require(!fx->abort(e),"render aborted",kOfxStatFailed);
     auto te=std::chrono::steady_clock::now();
     int produced=-1;
     if(next==target){
      if(useWindowGpu){adr_gpu_frame* f=nullptr;produced=adr_sequence_pull_gpu(seq.get(),&f,error,sizeof(error));if(produced>=0)pulledGpu=makeGpuFrame(f);}
      else produced=adr_sequence_pull(seq.get(),i.scratch.data(),size_t(w)*12,error,sizeof(error));
     }else produced=adr_sequence_skip(seq.get(),error,sizeof(error));
     tEngine+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-te).count();
     require(produced>=-1,std::string("Advanced Dirt Removal render: ")+error,kOfxStatFailed);
     if(produced>=0){if(produced==target&&!useWindowGpu)hashFrame("out",time,i.scratch.data(),i.scratch.size());continue;}
     const int pending=adr_sequence_next_source(seq.get());require(pending>=0,"Advanced Dirt Removal sequence stalled",kOfxStatFailed);
     if(useWindowGpu){
      auto tf=std::chrono::steady_clock::now();
      GpuFramePtr gf;bool a10=false;uint64_t pr=0;
      if(first+pending==vtime){ensureCurrentSourceGpu();gf=currentSourceGpu;a10=currentAll10Bit;}
      else gf=readSourceGpu(i,e,cad.toHost(first+pending),w,h,source.b,hostQueueHandle,st.encoding!=0,pr,a10);
      tFetch+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tf).count();
      pushGpuFrame(seq.get(),gf,a10);
     }else{
      auto tf=std::chrono::steady_clock::now();
      const float* pixels=nullptr;
      if(first+pending==vtime){ensureCurrentSource();pixels=currentSource.data();}
      else if(!held.empty())pixels=held[size_t(pending)].data();
      else{readSource(i,e,cad.toHost(first+pending),w,h,source.b,rgb);pixels=rgb.data();}
      tFetch+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tf).count();
      hashFrame("in",cad.toHost(first+pending),pixels,size_t(w)*h*3);
      if(st.encoding){toLinear(pixels,size_t(w)*h*3,lin);pixels=lin.data();}
      {const int pushed=adr_sequence_push(seq.get(),pixels,size_t(w)*12,error,sizeof(error));require(pushed==0,std::string("Advanced Dirt Removal upload: ")+error,kOfxStatFailed);}
     }
    }
   }else{
   // Sequence indices count distinct frames (virtual times); identical to
   // shot frames when nothing repeats.
   const int minSrc=std::max(vrange[0],vtime-kWarmupBack);
   const bool validOrigin=i.history!=nullptr&&i.key==key.str()&&vtime>=i.first;
   const int rel=validOrigin?vtime-i.first:-1;
   const int live=validOrigin&&i.sequence?adr_sequence_next_output(i.sequence):-1;
   const int liveNextSrc=validOrigin&&i.sequence?adr_sequence_next_source(i.sequence):-1;
   const int resume=validOrigin?adr_history_resume_frame(i.history,rel):-1;
   const bool canResume=validOrigin&&resume>=0&&i.first+std::max(0,resume-2)>=minSrc&&(rel-resume)<=kWarmupBack;
   const bool betterResume=canResume&&live>=0&&resume>live+1;
   const bool keepLive=validOrigin&&live>=0&&live<=rel&&(rel-live)<=kWarmupBack&&(liveNextSrc<0||i.first+liveNextSrc>=minSrc)&&!betterResume;
   if(!keepLive){
    // Sequential renders from frame 0 keep one continuous sequence with full
    // motion history. Cold mid-shot jumps and seeks outside recent checkpoints
    // start a bounded warmup window [max(range[0], time - kWarmupBack) ..] so
    // stacked Resolve nodes never replay hundreds of upstream frames from 0.
    if(i.key!=key.str())i.close();
    if(i.sequence)adr_sequence_destroy(i.sequence);
    i.sequence=nullptr;
    const int prevFrame=live>=0?i.first+live:-1;
    if(!canResume){
     if(i.history)adr_history_destroy(i.history);
     i.history=adr_history_create();
     i.first=minSrc;
    }
    const int seqCount=vrange[1]-i.first+1;
    const int target=vtime-i.first;
    i.sequence=adr_sequence_create_resumable(context(),&c,w,h,seqCount,i.history,target,error,sizeof(error));
    require(i.sequence,std::string("Advanced Dirt Removal sequence: ")+error,kOfxStatFailed);i.key=key.str();
    {double par=1;prop->propGetDouble(source.handle,kOfxImagePropPixelAspectRatio,0,&par);
     auto depth=[](const Image&m){return std::string(m.depth==PixelDepth::Float?"float":m.depth==PixelDepth::Half?"half":"16-bit")+(m.channels==4?" RGBA":" RGB");};
     std::ostringstream s;s<<i.label()<<(prevFrame<0?" sequence start: ":" sequence restart (seek from frame "+std::to_string(prevFrame)+"): ")<<w<<"x"<<h<<" pixel aspect "<<par
      <<", frames "<<range[0]<<".."<<range[1]<<" ("<<count<<(cad.identity()?"":", "+std::to_string(cad.count())+" distinct")<<"), origin "<<cad.toHost(i.first)<<", requested frame "<<time<<", resuming at frame "<<cad.toHost(i.first+adr_sequence_next_output(i.sequence))
      <<", source "<<depth(source)<<", output "<<depth(output)<<", window "<<window[0]<<","<<window[1]<<","<<window[2]<<","<<window[3]<<", controls "<<identity;
     adrlog::info(s.str());}
    if(hashLogDir())hashLog("seq "+std::to_string(w)+"x"+std::to_string(h)+" first="+std::to_string(i.first)+" count="+std::to_string(seqCount)+" resume="+std::to_string(target)+" engine="+engineBackend+" rcpss="+(adr_reciprocal_table()?adr_reciprocal_table():"?")+" key="+i.key);
    if(std::getenv("ADR_DEBUG"))std::fprintf(stderr,"adr seek instance=%p time=%d origin=%d resume=%d\n",(void*)&i,time,i.first,adr_sequence_next_output(i.sequence));
   }
   const int target=vtime-i.first;
   std::vector<float>& rgb=i.rgbBuf;
   std::vector<float>& lin=i.linBuf;
   for(int next=adr_sequence_next_output(i.sequence);next>=0&&next<=target;next=adr_sequence_next_output(i.sequence)){
    require(!fx->abort(e),"render aborted",kOfxStatFailed);
    const bool wanted=next==target;
    int produced=-1;
    auto te=std::chrono::steady_clock::now();
    if(wanted){
     const int ahead=adr_sequence_next_source(i.sequence);
     if(directGpu){
      i.pullWorker.start([&]{adr_gpu_frame* f=nullptr;int r=adr_sequence_pull_gpu(i.sequence,&f,error,sizeof(error));if(r>=0)pulledGpu=makeGpuFrame(f);return r;});
      if(ahead>=0&&i.first+ahead<=std::min(vrange[1],vtime+kLookAhead)&&i.prefetchTime!=i.first+ahead){
       try{
        uint64_t pr=0;bool a10=false;
        i.prefetchGpu=readSourceGpu(i,e,cad.toHost(i.first+ahead),w,h,source.b,hostQueueHandle,st.encoding!=0,pr,a10);
        i.prefetchPrint=pr;i.prefetchGpuAll10Bit=a10;i.prefetchTime=i.first+ahead;i.prefetchKey=i.key;
       }catch(...){try{i.pullWorker.wait();}catch(...){}throw;}
      }
      produced=i.pullWorker.wait();
     }else{
      i.scratch=floatPool()->acquire(size_t(w)*h*3);
      // Render on a persistent worker thread while this (host) thread fetches the
      // source frame the next request will need: host decode overlaps GPU work.
      i.pullWorker.start([&]{return adr_sequence_pull(i.sequence,i.scratch.data(),size_t(w)*12,error,sizeof(error));});
      if(ahead>=0&&i.first+ahead<=std::min(vrange[1],vtime+kLookAhead)&&i.prefetchTime!=i.first+ahead){
       try{i.prefetchPrint=readSource(i,e,cad.toHost(i.first+ahead),w,h,source.b,i.prefetch);i.prefetchGpu.reset();i.prefetchTime=i.first+ahead;i.prefetchKey=i.key;}
       catch(...){try{i.pullWorker.wait();}catch(...){}throw;}
      }
      produced=i.pullWorker.wait();
      if(produced>=0)hashFrame("out",cad.toHost(i.first+produced),i.scratch.data(),i.scratch.size());
     }
    }
    else produced=adr_sequence_skip(i.sequence,error,sizeof(error));
    require(produced>=-1,std::string("Advanced Dirt Removal render: ")+error,kOfxStatFailed);
    tEngine+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-te).count();
    if(produced>=0)continue;
    const int pending=adr_sequence_next_source(i.sequence);require(pending>=0,"Advanced Dirt Removal sequence stalled",kOfxStatFailed);
    const int srcTime=i.first+pending;  // virtual; the host frame is cad.toHost(srcTime)
    if(directGpu){
     auto tf=std::chrono::steady_clock::now();
     GpuFramePtr gf;uint64_t fetchedPrint=0;bool a10=false;
     if(srcTime==vtime){ensureCurrentSourceGpu();gf=currentSourceGpu;fetchedPrint=currentPrint;a10=currentAll10Bit;if(i.prefetchTime==srcTime){i.prefetchTime=std::numeric_limits<int>::min();i.prefetchGpu.reset();}}
     else if(i.prefetchTime==srcTime&&i.prefetchKey==i.key&&i.prefetchGpu){gf=std::move(i.prefetchGpu);fetchedPrint=i.prefetchPrint;a10=i.prefetchGpuAll10Bit;i.prefetchTime=std::numeric_limits<int>::min();}
     else{gf=readSourceGpu(i,e,cad.toHost(srcTime),w,h,source.b,hostQueueHandle,st.encoding!=0,fetchedPrint,a10);}
     if(srcTime!=vtime&&cad.identity()&&!i.relativeNeighbours){
      i.fetchedPrints[srcTime]=fetchedPrint;
      while(!i.fetchedPrints.empty()&&i.fetchedPrints.begin()->first<time-kWarmupBack)i.fetchedPrints.erase(i.fetchedPrints.begin());
     }
     tFetch+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tf).count();
     pushGpuFrame(i.sequence,gf,a10);
    }else{
     auto tf=std::chrono::steady_clock::now();
     const float* pixels=nullptr;uint64_t fetchedPrint=0;
     if(srcTime==vtime){ensureCurrentSource();pixels=currentSource.data();fetchedPrint=currentPrint;if(i.prefetchTime==srcTime)i.prefetchTime=std::numeric_limits<int>::min();}
     else if(i.prefetchTime==srcTime&&i.prefetchKey==i.key&&!i.prefetch.empty()){pixels=i.prefetch.data();fetchedPrint=i.prefetchPrint;i.prefetchTime=std::numeric_limits<int>::min();}
     else{fetchedPrint=readSource(i,e,cad.toHost(srcTime),w,h,source.b,rgb);pixels=rgb.data();}
     if(srcTime!=vtime&&cad.identity()&&!i.relativeNeighbours){
      i.fetchedPrints[srcTime]=fetchedPrint;
      while(!i.fetchedPrints.empty()&&i.fetchedPrints.begin()->first<time-kWarmupBack)i.fetchedPrints.erase(i.fetchedPrints.begin());
     }
     tFetch+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tf).count();
     hashFrame("in",cad.toHost(srcTime),pixels,size_t(w)*h*3);
     if(st.encoding){toLinear(pixels,size_t(w)*h*3,lin);pixels=lin.data();}
     {const int pushed=adr_sequence_push(i.sequence,pixels,size_t(w)*12,error,sizeof(error));require(pushed==0,std::string("Advanced Dirt Removal upload: ")+error,kOfxStatFailed);}
    }
   }
   }
   if(pulledGpu){
    i.cachedGpu=std::move(pulledGpu);i.cached.reset();i.cachedFrame=time;i.sourcePrints[time]=sourcePrint();
    // Bounded GPU-resident LRU window (up to 16 frames / 1024 MiB VRAM) so scrubs and
    // stacked Spanish nodes hit upstream GPU memory directly without PCIe downloads or re-cleaning.
    const size_t gbytes=adr_gpu_frame_bytes(i.cachedGpu.get());
    const uint64_t print=sourcePrint();
    std::lock_guard<std::mutex> g(i.pinLock);
    auto& slot=i.recentGpu[cleanKey];
    if(slot.bytes)i.recentGpuBytes-=slot.bytes;
    slot=Instance::RecentGpuEntry{print,i.cachedGpu,gbytes,++i.recentClock};
    i.recentGpuBytes+=gbytes;
    constexpr size_t kMaxRecentGpuBytes=1024u*1024u*1024u;
    while(i.recentGpu.size()>16||i.recentGpuBytes>kMaxRecentGpuBytes){
     auto victim=i.recentGpu.end();
     for(auto it=i.recentGpu.begin();it!=i.recentGpu.end();++it){
      if(it->first==cleanKey&&i.recentGpu.size()>1)continue;
      if(victim==i.recentGpu.end()||it->second.used<victim->second.used)victim=it;
     }
     if(victim==i.recentGpu.end())break;
     i.recentGpuBytes-=victim->second.bytes;i.recentGpu.erase(victim);
    }
   }else{
    i.cached=makeRecycledFrame(std::move(i.scratch));i.cachedGpu.reset();i.cachedFrame=time;i.sourcePrints[time]=sourcePrint();
    if(useShared){const uint64_t print=sourcePrint();auto t0=std::chrono::steady_clock::now();frame_cache::shared().put(cleanKey,print,i.cached);tShared+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();}
    // Every node keeps a small bounded LRU window of cleaned frames around recent
    // renders, so a downstream stacked node, a seek, or a scrub does not clean
    // them again. Both per-node (1 GiB, up to 24 frames) and process-wide budgets
    // are enforced so long renders never grow memory (issue #9).
    {
     const size_t bytes=i.cached->size()*sizeof(float),keep=paint::cacheFrames(bytes);
     if(keep){
      const uint64_t print=sourcePrint();
      std::lock_guard<std::mutex> g(i.pinLock);
      auto& slot=i.recent[cleanKey];
      if(slot.bytes){i.recentBytes-=slot.bytes;recentTotalBytes-=slot.bytes;}
      slot=Instance::RecentEntry{print,i.cached,bytes,++i.recentClock};
      i.recentBytes+=bytes;recentTotalBytes+=bytes;
      while(i.recent.size()>keep||recentTotalBytes.load()>recentBudget()){
       auto victim=i.recent.end();
       for(auto it=i.recent.begin();it!=i.recent.end();++it){
        if(it->first==cleanKey&&i.recent.size()>1)continue;
        if(victim==i.recent.end()||it->second.used<victim->second.used)victim=it;
       }
       if(victim==i.recent.end())break;
       i.recentBytes-=victim->second.bytes;recentTotalBytes-=victim->second.bytes;i.recent.erase(victim);
      }
     }
    }
   }
  }
  trace(&i,time-range[0],traceLive,traceWhat,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-traceStart).count(),tFetch,tEngine);
  {const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-traceStart).count();
   if(traceWhat[0]=='c')++i.servedCached;else if(!skipCleaning){++i.rendered;i.renderMs+=ms;}
   if(hostTime!=time)adrlog::info(i.label()+" frame "+std::to_string(hostTime)+" repeats frame "+std::to_string(time)+": same cleaned picture");
   char line[240];std::snprintf(line,sizeof line," frame %d (%d/%d) %s in %.1f ms (host fetch %.1f, GPU %.1f, shared cache %.1f)",time,index+1,count,prepared?"prepared (no cleaning)":skipCleaning?"unchanged (no cleaning)":sharedHit?"from shared cache":traceWhat[0]=='c'?"from cache":"rendered",ms,tFetch,tEngine,tShared);
   adrlog::info(i.label()+line);}
  // Finishing: Cineon delta, auto recovery, the Mask input, limits and views. Skipped (output = the
  // engine's picture) when none of them is active.
  std::vector<float>& finished=i.finishedBuf;
  std::vector<float>& enc=i.encBuf;
  std::vector<float> mm,ms;
  const bool haveMask=sourceKind!=1&&!builtInBrush&&readMask(i,time,w,h,source.b,mm,ms);  // with Additional source the mask input may carry the original
  const bool finishActive=prepared||st.mode||haveMask||painted||st.maskMode==2||st.rect||st.frames||st.amount<1||st.view!=0;
  // Zero-copy GPU-to-GPU direct output path: validates finite on GPU (1 KB check) and writes
  // directly into host GPU output buffer with zero PCIe image transfers.
  const bool canDirectOutput=directGpu&&!prepared&&!skipCleaning&&!finishActive&&window==source.b&&i.cachedGpu!=nullptr&&
                             (st.encoding==0||adr_context_supports_fp64_cineon(context())!=0);
  if(canDirectOutput){
   const auto tw=std::chrono::steady_clock::now();
   if(st.encoding)ensureCurrentSourceGpu();
   require(!fx->abort(e),"render aborted",kOfxStatFailed);
   char err[1024]={};
   const int cinDelta=st.encoding?(currentAll10Bit?1:2):0;
   const int stPack=adr_gpu_pack_host_output(context(),i.cachedGpu.get(),st.encoding?currentSourceGpu.get():nullptr,
                                             sourceAllAlphaOne?nullptr:source.rawGpuPtr,source.rawGpuBytes,
                                             output.rawGpuPtr,output.rawGpuBytes,hostQueueHandle,w,h,
                                             source.stride,output.stride,output.channels,sourceAllAlphaOne?1:0,
                                             cinDelta,err,sizeof(err));
   require(stPack==0,std::string(err[0]?err:"GPU host output pack failed"),kOfxStatFailed);
   completeTiming.success=true;
   trace(&i,time-range[0],-1,"write-gpu",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tw).count());
   return kOfxStatOK;
  }
  // Zero-copy GPU-to-GPU finishing path (Auto Recovery mattes, built-in Spanish/Recovery paint,
  // Cineon delta, and checking views 0..7) — avoids PCIe downloads of source & cleaned frames.
  const bool canDirectFinish=directGpu&&!prepared&&!skipCleaning&&finishActive&&!haveMask&&!st.rect&&
                             st.view!=8&&window==source.b&&i.cachedGpu!=nullptr&&
                             (st.encoding==0||adr_context_supports_fp64_cineon(context())!=0);
  if(canDirectFinish){
   if(st.mode&&st.maskMode==2)throw Error(kOfxStatFailed,spanishRecoveryError);
   std::shared_ptr<const std::vector<uint8_t>> probPtr;
   int probCut=0;
   if(st.mode&&st.maskMode!=2){
    const std::string dir=recoveryShotFolder(i,e,st,identity,range,w,h,source.b);
    bool have=loadProbabilityCached(i,dir,time,w,h,probPtr);
    bool keep=true;
    if(!have&&st.figue){
     if(i.recoveryState==Instance::Running||i.dirtCheckPending)keep=false;
     else try{
      calculateShot(e,i,hostTime);have=loadProbabilityCached(i,dir,time,w,h,probPtr);
      require(have,"auto recovery: Dirt check could not save its matte",kOfxStatFailed);
     }catch(const StaleFrames&){
      i.recoveryState=Instance::Idle;i.dirtCheckPending=true;keep=false;syncRecoveryFeedback(i);
      adrlog::warn(i.label()+" Dirt check: Resolve could not serve the whole shot inside a render; frames show without Dirt check until Calculate recovery");
     }
    }
    if(!have){
     ensureCurrentSource();
     if(!i.cached){
      auto buf=floatPool()->acquire(size_t(w)*h*3);
      char err[1024]={};
      require(adr_gpu_frame_download(i.cachedGpu.get(),buf.data(),err,sizeof(err))==0,std::string(err[0]?err:"GPU cleaned download failed"),kOfxStatFailed);
      i.cached=makeRecycledFrame(std::move(buf));
     }
     const float* repCpu=i.cached->data();
     if(st.encoding){cineonDelta(currentSource,*i.cached,enc);repCpu=enc.data();}
     auto p=std::make_shared<std::vector<uint8_t>>();
     computeProbability(i,e,time,cad,w,h,source.b,currentSource,repCpu,*p);
     if(keep){saveProbability(dir,time,w,h,*p);putProbabilityCached(i,dir,time,w,h,p);}
     probPtr=std::move(p);have=true;
    }
    if(have&&probPtr)probCut=int(1+std::nearbyint(st.confidence*254));
   }
   const auto tw=std::chrono::steady_clock::now();
   ensureCurrentSourceGpu();
   auto layers=painted?i.paintLayers.get(strokes,time,w,h):nullptr;
   require(!fx->abort(e),"render aborted",kOfxStatFailed);
   int wipeX=0;
   if(st.view==2){
    if(st.wipe<=0.0)wipeX=0;
    else if(st.wipe>=1.0)wipeX=w;
    else{
     wipeX=std::max(0,std::min(w,int(std::floor(st.wipe*w-0.5))+1));
     while(wipeX>0&&(wipeX-1+0.5)/w>=st.wipe)--wipeX;
     while(wipeX<w&&(wipeX+0.5)/w<st.wipe)++wipeX;
    }
   }
   adr_gpu_finish_params fp{};
   fp.mask_mode=st.maskMode;
   fp.view=st.view;
   fp.frame_ok=(!st.frames||(time>=st.first&&time<=st.last))?1:0;
   fp.prob_cut=probCut;
   fp.wipe_x=wipeX;
   fp.amount=float(st.amount);
   fp.thr=float(st.threshold/100.0);
   fp.red_intensity=float(st.redIntensity);
   fp.red_opacity=float(st.redOpacity);
   fp.gray=float(st.gray);
   fp.gain=float(st.gain);
   char err[1024]={};
   const int cinDelta=st.encoding?(currentAll10Bit?1:2):0;
   const int stFin=adr_gpu_finish_host_output(
       context(),i.cachedGpu.get(),currentSourceGpu.get(),
       sourceAllAlphaOne?nullptr:source.rawGpuPtr,source.rawGpuBytes,
       output.rawGpuPtr,output.rawGpuBytes,hostQueueHandle,w,h,
       source.stride,output.stride,output.channels,sourceAllAlphaOne?1:0,cinDelta,
       probPtr?probPtr->data():nullptr,
       layers?layers->value.data():nullptr,
       layers?layers->touched.data():nullptr,
       &fp,err,sizeof(err));
   require(stFin==0,std::string(err[0]?err:"GPU host finish failed"),kOfxStatFailed);
   completeTiming.success=true;
   trace(&i,time-range[0],-1,"finish-gpu",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tw).count());
   return kOfxStatOK;
  }
  // Fallback / finishing path: lazily download GPU-resident cleaned frame once if needed.
  if(!prepared&&!skipCleaning&&!i.cached&&i.cachedGpu){
   auto buf=floatPool()->acquire(size_t(w)*h*3);
   char err[1024]={};
   require(adr_gpu_frame_download(i.cachedGpu.get(),buf.data(),err,sizeof(err))==0,std::string(err[0]?err:"GPU cleaned download failed"),kOfxStatFailed);
   i.cached=makeRecycledFrame(std::move(buf));
   if(useShared)frame_cache::shared().put(cleanKey,sourcePrint(),i.cached);
   {
    const size_t bytes=i.cached->size()*sizeof(float),keep=paint::cacheFrames(bytes);
    if(keep){
     const uint64_t print=sourcePrint();
     std::lock_guard<std::mutex> g(i.pinLock);
     auto& slot=i.recent[cleanKey];
     if(slot.bytes){i.recentBytes-=slot.bytes;recentTotalBytes-=slot.bytes;}
     slot=Instance::RecentEntry{print,i.cached,bytes,++i.recentClock};
     i.recentBytes+=bytes;recentTotalBytes+=bytes;
     while(i.recent.size()>keep||recentTotalBytes.load()>recentBudget()){
      auto victim=i.recent.end();
      for(auto it=i.recent.begin();it!=i.recent.end();++it){
       if(it->first==cleanKey&&i.recent.size()>1)continue;
       if(victim==i.recent.end()||it->second.used<victim->second.used)victim=it;
      }
      if(victim==i.recent.end())break;
      i.recentBytes-=victim->second.bytes;recentTotalBytes-=victim->second.bytes;i.recent.erase(victim);
     }
    }
   }
  }
  const float* pixels=preparedClean?preparedClean->data():prepared||skipCleaning?working.data():i.cached->data();
  {
   const bool active=st.encoding||finishActive;
   if(active){
    const std::vector<float>* sourcePixels=prepared?original.get():skipCleaning?&working:nullptr;
    if(!sourcePixels){ensureCurrentSource();sourcePixels=&currentSource;}
    const auto&src=*sourcePixels;
    const float*rep=pixels;
    if(st.encoding&&!skipCleaning&&!prepared){cineonDelta(src,*i.cached,enc);rep=enc.data();}
    if(finishActive){
     std::vector<uint8_t> matte;
     if(st.mode&&st.maskMode==2)throw Error(kOfxStatFailed,spanishRecoveryError);  // shown by the host as a render error
     if(st.mode&&st.maskMode!=2){  // Spanish dirt removal repairs only inside the mask: nothing to give back
      const std::string dir=recoveryShotFolder(i,e,st,identity,range,w,h,source.b);
      std::vector<uint8_t> prob;bool have=loadProbability(dir,time,w,h,prob);
      bool keep=true;  // a per-frame matte is saved for reuse unless Dirt check still owes this shot its pass
      if(!have&&st.figue){
       // Figue check needs the neighbours' restored pictures: calculate the whole shot once.
       // While Calculate recovery runs on Resolve's UI thread, or after Resolve
       // could not serve the shot inside a render, show this frame without it.
       if(i.recoveryState==Instance::Running||i.dirtCheckPending)keep=false;
       else try{
        calculateShot(e,i,hostTime);have=loadProbability(dir,time,w,h,prob);require(have,"auto recovery: Dirt check could not save its matte",kOfxStatFailed);
       }catch(const StaleFrames&){
        i.recoveryState=Instance::Idle;i.dirtCheckPending=true;keep=false;syncRecoveryFeedback(i);
        adrlog::warn(i.label()+" Dirt check: Resolve could not serve the whole shot inside a render; frames show without Dirt check until Calculate recovery");
       }
      }
      if(!have){computeProbability(i,e,time,cad,w,h,source.b,src,rep,prob);if(keep)saveProbability(dir,time,w,h,prob);have=true;}
      if(have){const uint8_t cut=uint8_t(1+std::nearbyint(st.confidence*254));matte.resize(prob.size());for(size_t k=0;k<prob.size();++k)matte[k]=prob[k]>=cut;}
     }
     auto layers=painted?i.paintLayers.get(strokes,time,w,h):nullptr;
     finish(st,time,w,h,src,rep,matte,haveMask,mm,ms,layers.get(),finished);pixels=finished.data();
    }else{
     pixels=rep;
    }
   }}
  output.ensureStaged(false);
  if(!(output.depth==PixelDepth::Float&&source.depth==PixelDepth::Float&&output.channels==4&&sourceAllAlphaOne))source.ensureStaged(true);
  // Validate every sample before publishing any output pixel. On staged GPU/Metal
  // outputs with a full-frame window, nothing reaches the host until output.publish(),
  // so validate and pack RGB->RGBA in a single memory pass.
  bool stagedOutput=false;
#if ADR_HOST_METAL_TRANSPORT
  stagedOutput=(output.metalImage!=nullptr);
#elif ADR_HOST_GPU_TRANSPORT
  stagedOutput=(output.gpuImage!=nullptr);
#endif
  const bool fastFloat=output.depth==PixelDepth::Float&&source.depth==PixelDepth::Float;
  const bool skipSrcAlpha=fastFloat&&output.channels==4&&sourceAllAlphaOne;
  const auto tw=std::chrono::steady_clock::now();
  if(stagedOutput&&window==source.b){
   std::atomic<bool> valid{true};
   parallelRows(h,[&](int r0,int r1){
    bool ok=true;
    for(int y=source.b[1]+r0;y<source.b[1]+r1;++y){
     const int row=source.b[3]-1-y;
     const float* pRow=pixels+size_t(row)*w*3;
     if(fastFloat){
      float*out=reinterpret_cast<float*>(output.row(row));const int ch=output.channels;
      if(skipSrcAlpha){
       for(int x=0;x<w;++x){
        const float r=pRow[size_t(x)*3+0],g=pRow[size_t(x)*3+1],b=pRow[size_t(x)*3+2];
        ok&=finiteBits(r)&finiteBits(g)&finiteBits(b);
        float*q=out+size_t(x)*4;q[0]=r;q[1]=g;q[2]=b;q[3]=1.f;
       }
      }else if(ch==4){
       const float*src=reinterpret_cast<const float*>(source.row(row));
       for(int x=0;x<w;++x){
        const float r=pRow[size_t(x)*3+0],g=pRow[size_t(x)*3+1],b=pRow[size_t(x)*3+2];
        ok&=finiteBits(r)&finiteBits(g)&finiteBits(b);
        float*q=out+size_t(x)*4;q[0]=r;q[1]=g;q[2]=b;q[3]=src[size_t(x)*4+3];
       }
      }else{
       for(size_t k=0;k<size_t(w)*3;++k)ok&=finiteBits(pRow[k]);
       std::memcpy(out,pRow,size_t(w)*12);
      }
     }else{
      for(int x=0;x<w;++x){
       for(int ch=0;ch<3;++ch){
        const float v=pRow[size_t(x)*3+ch];
        if(!finiteBits(v)){ok=false;continue;}
        if(output.depth==PixelDepth::Half){try{output.write(x,row,ch,v);}catch(...){ok=false;}}
        else output.write(x,row,ch,v);
       }
       if(output.channels==4){if(output.depth==source.depth)std::memcpy(output.sample(x,row,3),source.sample(x,row,3),size_t(source.sampleBytes));else output.write(x,row,3,source.read(x,row,3));}
      }
     }
    }
    if(!ok)valid=false;
   });
   require(valid.load(),"nonfinite or unrepresentable repaired output");
   require(!fx->abort(e),"render aborted",kOfxStatFailed);
  }else{
   std::atomic<bool> valid{true};
   parallelRows(h,[&](int y0,int y1){bool ok=true;for(size_t k=size_t(y0)*w*3;k<size_t(y1)*w*3;++k){ok&=finiteBits(pixels[k]);if(output.depth==PixelDepth::Half&&ok)try{(void)encodeHalf(pixels[k]);}catch(...){ok=false;}}if(!ok)valid=false;});
   require(valid.load(),"nonfinite or unrepresentable repaired output");
   require(!fx->abort(e),"render aborted",kOfxStatFailed);
   parallelRows(window[3]-window[1],[&](int r0,int r1){
    for(int y=window[1]+r0;y<window[1]+r1;++y){
     const int row=source.b[3]-1-y;
     if(fastFloat){
      float*out=reinterpret_cast<float*>(output.row(row));const int ch=output.channels;
      if(skipSrcAlpha){
       for(int x=window[0];x<window[2];++x){const int col=x-source.b[0];const float*p=&pixels[(size_t(row)*w+col)*3];float*q=out+size_t(col)*4;q[0]=p[0];q[1]=p[1];q[2]=p[2];q[3]=1.f;}
      }else{
       const float*src=reinterpret_cast<const float*>(source.row(row));
       for(int x=window[0];x<window[2];++x){const int col=x-source.b[0];const float*p=&pixels[(size_t(row)*w+col)*3];float*q=out+size_t(col)*ch;q[0]=p[0];q[1]=p[1];q[2]=p[2];if(ch==4)q[3]=src[size_t(col)*4+3];}
      }
     }else{
      for(int x=window[0];x<window[2];++x){int col=x-source.b[0];for(int ch=0;ch<3;++ch)output.write(col,row,ch,pixels[(size_t(row)*w+col)*3+ch]);if(output.channels==4){if(output.depth==source.depth)std::memcpy(output.sample(col,row,3),source.sample(col,row,3),size_t(source.sampleBytes));else output.write(col,row,3,source.read(col,row,3));}}
     }
    }
   });
  }
  output.publish(window);
  completeTiming.success=true;
  trace(&i,time-range[0],-1,"write",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-tw).count());
  return kOfxStatOK;
 }catch(...){i.close();throw;}
}
OfxStatus entry(const char*action,const void*handle,OfxPropertySetHandle in,OfxPropertySetHandle out){
 // There is no private persistent state to serialize. Resolve can call this
 // from its UI thread while a render waits for that thread in clipGetImage.
 // Taking the render lock here creates a host/plugin lock inversion.
 if(!std::strcmp(action,kOfxActionSyncPrivateData))return kOfxStatReplyDefault;
 // Hosts may bracket a programmatic parameter write with these notifications,
 // including while CreateInstance is refreshing the paint controls. Track
 // only UI changes here; never reacquire the lifecycle or render locks.
 if(!std::strcmp(action,kOfxActionBeginInstanceChanged)||!std::strcmp(action,kOfxActionEndInstanceChanged)){
  auto effect=(OfxImageEffectHandle)handle;
  try{if(isLiveInstance(effect)){if(!std::strcmp(action,kOfxActionBeginInstanceChanged)){cleaning_ui::begin(effect);paint_ui::beginChanges(effect);}else{cleaning_ui::end(effect);paint_ui::endChanges(effect);}}}
  catch(const std::exception&ex){paint_ui::changeBatches.erase(effect);adrlog::error(std::string("paint changes: ")+ex.what());return kOfxStatFailed;}
  return kOfxStatReplyDefault;
 }
 // Some hosts bracket every frame. These callbacks do not own or change the
 // bounded temporal history; PurgeCaches, edits and destruction release it.
 // Hosts may issue them while a render waits for host image acquisition.
 if(!std::strcmp(action,kOfxImageEffectActionBeginSequenceRender))return kOfxStatReplyDefault;
 if(!std::strcmp(action,kOfxImageEffectActionEndSequenceRender))return kOfxStatOK;
 auto e=(OfxImageEffectHandle)handle;
 // Metadata reads only immutable clip handles and host properties. Resolve
 // can request it on another thread while clipGetImage waits for that thread;
 // serializing these queries with the render creates a lock inversion.
 const bool metadata=!std::strcmp(action,kOfxImageEffectActionIsIdentity)||!std::strcmp(action,kOfxImageEffectActionGetFramesNeeded)||!std::strcmp(action,kOfxImageEffectActionGetRegionOfDefinition)||!std::strcmp(action,kOfxImageEffectActionGetRegionsOfInterest)||!std::strcmp(action,kOfxImageEffectActionGetClipPreferences);
 // Per-instance actions take only that instance's lock, so a downstream
 // instance waiting in clipGetImage never blocks an upstream instance's
 // render (chained nodes). Lifecycle and descriptor actions take the global lock.
 const bool perInstance=!std::strcmp(action,kOfxImageEffectActionRender)||!std::strcmp(action,kOfxActionInstanceChanged)||!std::strcmp(action,kOfxActionPurgeCaches);
 std::unique_lock<std::mutex> lock;
 try{
 // Time/control notifications already preserve history: every render keys
 // controls by their actual values. They must not block a host/UI callback.
 // A render error stays on the node until it is cleared, and some hosts (Nuke) will not render again while it is shown.
 // Clear it on any change and whenever the host re-validates the node; the next render reports it again if it remains.
 if((!std::strcmp(action,kOfxActionInstanceChanged)||!std::strcmp(action,kOfxImageEffectActionGetRegionOfDefinition)||!std::strcmp(action,kOfxImageEffectActionGetFramesNeeded))&&persistentMessages&&isLiveInstance(e))persistentMessages->clearPersistentMessage(e);
 if(!std::strcmp(action,kOfxActionInstanceChanged)&&in){char*type=nullptr;char*name=nullptr;
  if(isLiveInstance(e))refreshRecoveryUI(e);
  if(user_defaults::changed(e,in))return kOfxStatOK;
  if(prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name&&!std::strcmp(name,"auto_recovery")){
   auto&i=instance(e);int on=0;params->paramGetValue(i.parameters.at("auto_recovery"),&on);
   if(!on&&(i.recoveryState==Instance::Queued||i.recoveryState==Instance::Running)){
    i.restoreAutoOnCancel=false;i.cancelCalculation=true;i.calculateRequested=false;if(i.recoveryState==Instance::Queued)i.recoveryState=Instance::Cancelled;refreshRecoveryUI(e);
   }
  }
  if(prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name&&!std::strcmp(name,"mask_mode"))updateRecoveryEnabled(instance(e));
  cleaning_ui::changed(e,in);
  if(paintHost()&&name&&userEdited(in)){
   if(!std::strcmp(name,"repeat_mode")||!std::strcmp(name,"repeat_tolerance"))detectRepeatsOnUiThread(e,instance(e));
   else if(!std::strcmp(name,"figue_check")||!std::strcmp(name,"auto_recovery"))dirtCheckChanged(e,instance(e));
  }
  if(name&&!std::strcmp(name,"prepare_shot")){
   require(paint_ui::preparationAvailable(),"Shot preparation is experimental and disabled in this build configuration");
   auto&i=instance(e);auto old=std::atomic_load(&i.prepareFeedback);
   if(old&&old->phase<recovery_feedback::State::Complete){old->cancel=true;return kOfxStatOK;}
   require(paintHost(),"Prepare shot is supported in DaVinci Resolve only");
   require(paint_ui::getInt(e,"paint_source_kind")!=1,"Additional source paints an already processed picture; select Clean this clip before preparing");
   require(paint_ui::getInt(e,"mask_mode")==1||paint_ui::getInt(e,"auto_recovery")==0,"Turn Auto recovery off before preparing a shot for manual painting");
   const auto folder=defaultRecoveryFolder()+"/painting/shot-"+std::to_string(adrlog::pid())+"-"+std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
   auto feedback=std::make_shared<recovery_feedback::State>();feedback->title="Advanced Dirt Removal — Prepare shot";std::atomic_store(&i.prepareFeedback,feedback);
   i.prepareRequested=true;
   paint_ui::setText(e,"prepare_folder",folder);
   paint_ui::setInt(e,"paint_source_kind",2);
   paint_ui::setInt(e,"prepare_request",(paint_ui::getInt(e,"prepare_request")+1)%1000000);
   recovery_feedback::show(feedback);updateRecoveryEnabled(i);return kOfxStatOK;
  }
  // Paint controls: UI thread work only, never the render lock.
  if(prop->propGetString(in,kOfxPropType,0,&type)==kOfxStatOK&&type&&!std::strcmp(type,kOfxTypeParameter)&&prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name&&paint_ui::isParam(name)){paint_ui::changed(e,in);return kOfxStatOK;}
  if(prop->propGetString(in,kOfxPropType,0,&type)==kOfxStatOK&&type&&!std::strcmp(type,kOfxTypeParameter)&&prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name&&!std::strcmp(name,"mask_mode")){paint_ui::changed(e,in);updateRecoveryEnabled(instance(e));refreshRecoveryUI(e);return kOfxStatOK;}
  if(prop->propGetString(in,kOfxPropType,0,&type)==kOfxStatOK&&type&&!std::strcmp(type,kOfxTypeParameter)&&prop->propGetString(in,kOfxPropName,0,&name)==kOfxStatOK&&name&&!std::strcmp(name,"recovery_calculate")){
   // Never fetch frames here in other hosts: this may run on the UI thread, which their image fetch waits for.
   // Resolve serves UI-thread fetches, and only there can it read a whole shot (see uiFetch).
   auto&i=instance(e);
   {int spanish=0;if(params->paramGetValue(i.parameters.at("mask_mode"),&spanish)==kOfxStatOK&&spanish==1){if(messages)messages->message(e,kOfxMessageError,"adr","%s",spanishRecoveryError);return kOfxStatOK;}}
   if(i.recoveryState==Instance::Queued||i.recoveryState==Instance::Running){
    i.cancelCalculation=true;i.calculateRequested=false;
    if(i.recoveryState==Instance::Queued)i.recoveryState=Instance::Cancelled;
    refreshRecoveryUI(e);return kOfxStatOK;
   }
   int previousAuto=0;params->paramGetValue(i.parameters.at("auto_recovery"),&previousAuto);i.recoveryPreviousAuto=previousAuto;i.restoreAutoOnCancel=true;
   if(paintHost()){
    i.recoveryState=Instance::Queued;  // before Auto recovery turns on: that change must not start a second pass
    if(params->paramSetValue)params->paramSetValue(i.parameters.at("auto_recovery"),1);
    calculateShotOnUiThread(e,i);return kOfxStatOK;
   }
   i.cancelCalculation=false;i.recoveryDone=0;i.recoveryTotal=0;i.recoveryState=Instance::Queued;i.calculateRequested=true;
   auto feedback=std::make_shared<recovery_feedback::State>();std::atomic_store(&i.recoveryFeedback,feedback);
   if(paintHost()){
    recovery_feedback::show(feedback);
#ifdef _WIN32
    // The Windows panel opens on its own message loop.
    adrlog::info(i.label()+" auto recovery: requested native progress panel");
#else
    adrlog::info(i.label()+(feedback->presented?" auto recovery: native progress panel shown":" auto recovery: native progress panel unavailable in this callback"));
#endif
   }
   refreshRecoveryUI(e);
   int n=0;params->paramGetValue(i.parameters.at("recovery_request"),&n);
   if(params->paramSetValue){params->paramSetValue(i.parameters.at("auto_recovery"),1);params->paramSetValue(i.parameters.at("recovery_request"),(n+1)%1000000);}
   adrlog::info(i.label()+" auto recovery: whole-shot calculation requested; it runs with the next render");
   return kOfxStatOK;}}
 if(!std::strcmp(action,kOfxActionInstanceChanged)&&!invalidatesHistory(in))return kOfxStatReplyDefault;
 if(perInstance)lock=std::unique_lock<std::mutex>(instance(e).lock);else if(!metadata)lock=std::unique_lock<std::mutex>(mutex);
#if ADR_HOST_GPU_TRANSPORT
 // Purge/unload can free CUDA engine resources too. Preserve the caller's
 // context without adding driver operations to reentrant metadata actions.
 adr_host::GpuScope lifecycleTransport(adr_host::GpuBackend::Cpu,nullptr,!std::strcmp(action,kOfxActionUnload)||!std::strcmp(action,kOfxActionPurgeCaches),!std::strcmp(action,kOfxActionUnload));
#endif
 if(!std::strcmp(action,kOfxActionLoad)){require(host,"missing host");fx=(OfxImageEffectSuiteV1*)host->fetchSuite(host->host,kOfxImageEffectSuite,1);prop=(OfxPropertySuiteV1*)host->fetchSuite(host->host,kOfxPropertySuite,1);params=(OfxParameterSuiteV1*)host->fetchSuite(host->host,kOfxParameterSuite,1);messages=(OfxMessageSuiteV1*)host->fetchSuite(host->host,kOfxMessageSuite,1);persistentMessages=(OfxMessageSuiteV2*)host->fetchSuite(host->host,kOfxMessageSuite,2);interacts=(OfxInteractSuiteV1*)host->fetchSuite(host->host,kOfxInteractSuite,1);timeline=(OfxTimeLineSuiteV1*)host->fetchSuite(host->host,kOfxTimeLineSuite,1);progressV2=(OfxProgressSuiteV2*)host->fetchSuite(host->host,kOfxProgressSuite,2);progressV1=progressV2?nullptr:(OfxProgressSuiteV1*)host->fetchSuite(host->host,kOfxProgressSuite,1);require(fx&&prop&&params,"required OFX suites unavailable",kOfxStatErrMissingHostFeature);logStartup();return kOfxStatOK;}
 if(!std::strcmp(action,kOfxActionUnload)){paint_navigation::shutdown();{auto c=frame_cache::shared().stats();adrlog::info("shared cleaned-frame cache: "+std::to_string(c.hits)+" hits, "+std::to_string(c.misses)+" misses, "+std::to_string(c.stale)+" stale (source changed), "+std::to_string(c.evicted)+" evicted");}frame_cache::shared().clear();floatPool()->clear();recovery_feedback::shutdown();if(recoveryEngine){adr_recovery_destroy(recoveryEngine);recoveryEngine=nullptr;}if(engineContext){uint64_t a=0,p=0;adr_context_memory(engineContext,&a,&p);adrlog::info("unload: GPU memory peak "+std::to_string(p>>20)+" MiB");adr_context_destroy(engineContext);}else adrlog::info("unload");engineContext=nullptr;adrlog::close();return kOfxStatOK;}
 if(!std::strcmp(action,kOfxActionDescribe)){auto p=properties(e);
#if ADR_HOST_METAL_TRANSPORT
 // GPU extensions are optional. CPU-only hosts may reject this property;
 // they must still be able to discover and render the existing CPU path.
 {auto s=prop->propSetString(p,"OfxImageEffectPropMetalRenderSupported",0,"true");
  if(s!=kOfxStatErrUnknown&&s!=kOfxStatErrUnsupported)check(s,"optional Metal host transport");}
#elif ADR_HOST_GPU_TRANSPORT
 for(auto key:{"OfxImageEffectPropCudaRenderSupported","OfxImageEffectPropCudaStreamSupported","OfxImageEffectPropOpenCLRenderSupported"}){
  const auto status=prop->propSetString(p,key,0,"true");if(status!=kOfxStatErrUnknown&&status!=kOfxStatErrUnsupported)check(status,"optional GPU host transport");
 }
#endif
if(paintHost())check(prop->propSetPointer(p,kOfxImageEffectPluginPropOverlayInteractV1,0,(void*)paint_ui::overlay),"paint overlay");
ss(p,kOfxPropLabel,ADR_PLUGIN_LABEL);ss(p,kOfxImageEffectPluginPropGrouping,"FabioColor");{auto status=prop->propSetString(p,kOfxPropPluginDescription,0,("Open-source temporal dirt and dust removal for film scans (Metal, CUDA, OpenCL or CPU). Works on the RGB values as delivered; review moving shots before delivery."+(adrlog::path().empty()?std::string():" Diagnostic log: "+adrlog::path())).c_str());if(status!=kOfxStatErrUnknown)check(status,"optional plugin description");}ss(p,kOfxImageEffectPropSupportedContexts,kOfxImageEffectContextFilter);ss(p,kOfxImageEffectPropSupportedPixelDepths,kOfxBitDepthFloat,0);ss(p,kOfxImageEffectPropSupportedPixelDepths,kOfxBitDepthHalf,1);ss(p,kOfxImageEffectPropSupportedPixelDepths,kOfxBitDepthShort,2);ss(p,kOfxImageEffectPluginRenderThreadSafety,kOfxImageEffectRenderInstanceSafe);si(p,kOfxImageEffectPluginPropHostFrameThreading,0);si(p,kOfxImageEffectPropSupportsTiles,0);si(p,kOfxImageEffectPropSupportsMultiResolution,0);si(p,kOfxImageEffectPropTemporalClipAccess,1);si(p,kOfxImageEffectPropSupportsMultipleClipPARs,0);si(p,kOfxImageEffectPropSupportsMultipleClipDepths,0);return kOfxStatOK;}
 if(!std::strcmp(action,kOfxImageEffectActionDescribeInContext)){require(str(in,kOfxImageEffectPropContext)==kOfxImageEffectContextFilter,"Filter context required");for(auto name:{"Source","Output"}){OfxPropertySetHandle p;check(fx->clipDefine(e,name,&p),"define clip");ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGB,0);ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGBA,1);si(p,kOfxImageEffectPropSupportsTiles,0);if(!std::strcmp(name,"Source"))si(p,kOfxImageEffectPropTemporalClipAccess,1);}{OfxPropertySetHandle p;check(fx->clipDefine(e,"Mask",&p),"define mask clip");ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentAlpha,0);ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGBA,1);ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGB,2);si(p,kOfxImageClipPropOptional,1);si(p,kOfxImageClipPropIsMask,1);si(p,kOfxImageEffectPropSupportsTiles,0);}{OfxPropertySetHandle p;check(fx->clipDefine(e,"Original",&p),"define additional source clip");/* identifier kept: Resolve keeps connections by clip name */ss(p,kOfxPropLabel,"Additional source");ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGB,0);ss(p,kOfxImageEffectPropSupportedComponents,kOfxImageComponentRGBA,1);si(p,kOfxImageClipPropOptional,1);si(p,kOfxImageEffectPropSupportsTiles,0);}OfxParamSetHandle ps;check(fx->getParamSet(e,&ps),"parameters");defineControlPresentation(ps);
 return kOfxStatOK;}
 if(!std::strcmp(action,kOfxActionCreateInstance)){auto i=std::make_unique<Instance>();check(fx->clipGetHandle(e,"Source",&i->source,nullptr),"source clip");check(fx->clipGetHandle(e,"Output",&i->output,nullptr),"output clip");OfxParamSetHandle ps;check(fx->getParamSet(e,&ps),"parameters");for(auto&c:controls)check(params->paramGetHandle(ps,c.name,&i->parameters[c.name],nullptr),"control handle");check(params->paramGetHandle(ps,"encoding",&i->parameters["encoding"],nullptr),"encoding handle");for(auto&x:extras)check(params->paramGetHandle(ps,x.name,&i->parameters[x.name],nullptr),"extra handle");for(auto n:{"paint","paint_data","paint_source_kind","paint_source_folder","paint_source_offset","prepare_folder","prepare_request"})check(params->paramGetHandle(ps,n,&i->parameters[n],nullptr),"paint handle");if(fx->clipGetHandle(e,"Mask",&i->mask,nullptr)!=kOfxStatOK)i->mask=nullptr;if(fx->clipGetHandle(e,"Original",&i->original,nullptr)!=kOfxStatOK)i->original=nullptr;check(prop->propSetPointer(properties(e),kOfxPropInstanceData,0,i.get()),"instance data");static int created=0;i->id=++created;trackInstance(e);adrlog::info(i->label()+" created");i.release();lock.unlock();/* Host parameter writes can synchronously reenter the adapter. */try{cleaning_ui::initialize(e);}catch(...){}try{updateRecoveryEnabled(instance(e));}catch(...){}try{paint_ui::initializePainting(e);paint_ui::refresh(e);}catch(...){}return kOfxStatOK;}
 if(!std::strcmp(action,kOfxActionDestroyInstance)){auto&i=instance(e);i.close();frame_cache::shared().erasePrefix(std::to_string(i.id)+"|");i.clearPins();adrlog::info(i.label()+" destroyed");untrackInstance(e);paint_ui::changeBatches.erase(e);paint_ui::histories.erase(e);paint_ui::cursorTimes.erase(e);delete &i;check(prop->propSetPointer(properties(e),kOfxPropInstanceData,0,nullptr),"clear instance");return kOfxStatOK;}
 if(!std::strcmp(action,kOfxActionInstanceChanged)){auto&i=instance(e);if(invalidatesHistory(in)){++i.generation;frame_cache::shared().erasePrefix(std::to_string(i.id)+'|');  // this effect's cleaned frames only; other nodes are unaffected
 if(i.sequence){char*type=nullptr;char*name=nullptr;char*why=nullptr;if(in){prop->propGetString(in,kOfxPropType,0,&type);prop->propGetString(in,kOfxPropName,0,&name);prop->propGetString(in,kOfxPropChangeReason,0,&why);}adrlog::info(i.label()+" history reset: host reported a change ("+(type?type:"?")+" "+(name?name:"?")+", "+(why?why:"?")+")");}i.close();}return kOfxStatReplyDefault;}
 if(!std::strcmp(action,kOfxActionPurgeCaches)){auto&i=instance(e);adrlog::info(i.label()+" host asked to purge caches");i.purge();frame_cache::shared().clear();floatPool()->clear();return kOfxStatOK;}
 if(!std::strcmp(action,kOfxImageEffectActionIsIdentity)){
  const int t=frameTime(in);const auto range=sourceRange(instance(e));
  if(t>=range[0]&&t<=range[1]&&untouchedSpanish(e,t)&&readSettings(instance(e),t).view==0){
   ss(out,kOfxPropName,"Source");check(prop->propSetDouble(out,kOfxPropTime,0,t),"identity time");return kOfxStatOK;
  }
  return kOfxStatReplyDefault;
 }
 if(!std::strcmp(action,kOfxImageEffectActionGetFramesNeeded)){
  const int t=frameTime(in);auto&i=instance(e);const auto r=sourceRange(i);
  dropCancelledRequest(i);  // a cancelled request no longer declares the whole shot
  double v[2]={double(t),double(t)};
  if(t>=r[0]&&t<=r[1]&&(i.prepareRequested||(paint_ui::getInt(e,"paint_source_kind")==0&&!untouchedSpanish(e,t)))){
   // Repeated frames: the window counts distinct frames around the group's
   // first frame. Before Detect has compared the shot, it needs the whole shot.
   const auto entry=shotCadence(i,e,readSettings(i,t),r,false);
   const bool wholeShot=!entry||i.prepareRequested||i.calculateRequested||i.recoveryState==Instance::Queued||i.recoveryState==Instance::Running;
   const bool windowed=cleansByWindow(e,t);
   auto span=[&](int back,int ahead){const auto&m=entry->map;const auto vr=m.virtualRange();const int vt=m.toVirtual(t);
    v[0]=std::min(m.toHost(std::max(vr[0],vt-back)),t);v[1]=std::max(m.toHost(std::min(vr[1],vt+ahead)),t);};
   if(wholeShot){v[0]=r[0];v[1]=r[1];}
   else if(nativeScale(in)&&frameCleanCached(e,t,windowed)){
    // A cached automatic frame with Auto Recovery active may still need its
    // immediate +/-1 neighbours if its probability map is not yet on disk.
    if(!windowed&&readSettings(i,t).mode!=0)span(1,1);
   }else span(windowed?kSpanishBack:kWarmupBack,windowed?kSpanishAhead:kLookAhead);
  }
  {const double now[2]={double(t),double(t)};prop->propSetDoubleN(out,"OfxImageClipPropFrameRange_Original",2,now);}
  return prop->propSetDoubleN(out,"OfxImageClipPropFrameRange_Source",2,v);
 }
 if(!std::strcmp(action,kOfxImageEffectActionGetRegionOfDefinition)||!std::strcmp(action,kOfxImageEffectActionGetRegionsOfInterest)){require(number(in,kOfxImageEffectPropRenderScale,0)>0&&number(in,kOfxImageEffectPropRenderScale,1)>0,"Invalid metadata render scale");OfxRectD rod;check(fx->clipGetRegionOfDefinition(instance(e).source,number(in,kOfxPropTime),&rod),"source RoD");double v[]={rod.x1,rod.y1,rod.x2,rod.y2};return prop->propSetDoubleN(out,!std::strcmp(action,kOfxImageEffectActionGetRegionOfDefinition)?kOfxImageEffectPropRegionOfDefinition:"OfxImageClipPropRoI_Source",4,v);}
 if(!std::strcmp(action,kOfxImageEffectActionGetClipPreferences)){si(out,kOfxImageEffectFrameVarying,1);
  // Alpha passes through unchanged, so the output keeps the source's
  // premultiplication state (an opaque source stays opaque downstream).
  OfxPropertySetHandle sp=nullptr;char*premult=nullptr;
  if(fx->clipGetPropertySet(instance(e).source,&sp)==kOfxStatOK&&prop->propGetString(sp,kOfxImageEffectPropPreMultiplication,0,&premult)==kOfxStatOK&&premult)
   prop->propSetString(out,kOfxImageEffectPropPreMultiplication,0,premult);
  return kOfxStatOK;}
 if(!std::strcmp(action,kOfxImageEffectActionRender))return render(e,in);
 return kOfxStatReplyDefault;
 }catch(const Error&ex){
  if(std::strstr(ex.what(),"render aborted"))adrlog::info(who(e)+" "+action+": cancelled by the host");else adrlog::error(who(e)+" "+action+": "+ex.what());
  reportError(e,ex.what());return ex.status;}
 catch(const std::bad_alloc&){adrlog::error(who(e)+" "+action+": out of memory (host)");return kOfxStatErrMemory;}
 catch(const std::exception&ex){adrlog::error(who(e)+" "+action+": "+ex.what());reportError(e,ex.what());return kOfxStatFailed;}
 catch(...){adrlog::error(who(e)+" "+action+": unknown failure");return kOfxStatFailed;}}
void setHost(OfxHost*h){host=h;}
OfxPlugin plugin={kOfxImageEffectPluginApi,1,ADR_PLUGIN_ID,2,ADR_PLUGIN_VERSION_MINOR,setHost,entry};
}
#include "source_capture.h"
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
extern "C" EXPORT int OfxGetNumberOfPlugins(){return 2;}
extern "C" EXPORT OfxPlugin* OfxGetPlugin(int index){return index==0?&plugin:index==1?adrCapturePlugin():nullptr;}
#if defined(ADR_PAINT_TEST_HOOKS)
// Read-only, opt-in native-host evidence. Absent from production builds. The
// test driver invokes this on the host UI thread with a new output directory.
extern "C" EXPORT int ADRPaintTestSnapshot(const char* folder){
 try{
  require(folder&&*folder,"missing test output folder");
  std::vector<OfxImageEffectHandle> effects;
  {std::lock_guard<std::mutex> guard(liveInstancesMutex);effects.assign(liveInstances.begin(),liveInstances.end());}
  const auto root=std::filesystem::u8path(folder);std::filesystem::create_directories(root);
  for(auto effect:effects){
   auto& item=instance(effect);auto file=root/("instance-"+std::to_string(item.id)+".txt");require(!std::filesystem::exists(file),"test snapshot already exists");
   std::ofstream out(file);require(bool(out),"cannot write test snapshot");
   for(auto name:{"paint","paint_tool","paint_shape","paint_stroke","paint_hold","mask_mode","view","paint_source_kind","paint_source_offset","paint_outlines"})out<<name<<'='<<paint_ui::getInt(effect,name)<<'\n';
   out<<std::setprecision(17);for(auto name:{"paint_size","paint_softness","paint_opacity"})out<<name<<'='<<paint_ui::getDouble(effect,name)<<'\n';
   if(paint_ui::cursorTimes.count(effect))out<<"viewer_time="<<paint_ui::cursorTimes.at(effect)<<'\n';
   {double hostTime=0;const auto status=timeline&&timeline->getTime?timeline->getTime(effect,&hostTime):kOfxStatErrUnsupported;out<<"host_time_status="<<status<<'\n'<<"host_time="<<hostTime<<'\n';}
   int overlayIndex=0;for(auto*overlay:paint_ui::testOverlays)if(overlay->effect==effect){
    const auto prefix="overlay"+std::to_string(overlayIndex++)+"_";
    out<<prefix<<"drawing="<<overlay->drawing<<'\n'<<prefix<<"moving="<<overlay->moving<<'\n'<<prefix<<"adjusting="<<overlay->adjusting<<'\n'<<prefix<<"cursor="<<overlay->hasCursor<<'\n'<<prefix<<"index="<<overlay->index<<'\n'<<prefix<<"frame="<<overlay->frame<<'\n'<<prefix<<"x="<<overlay->cursor.x<<'\n'<<prefix<<"y="<<overlay->cursor.y<<'\n'<<prefix<<"down_x="<<overlay->down.x<<'\n'<<prefix<<"down_y="<<overlay->down.y<<'\n';
   }
   out<<"paint_data:\n"<<paint_ui::getText(effect,"paint_data");require(bool(out),"test snapshot write failed");
  }
  return 0;
 }catch(...){return 1;}
}
#endif
