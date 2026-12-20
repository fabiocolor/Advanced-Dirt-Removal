#pragma once
// Process-wide cache of the cleaning engine's exact output frames.
//
// The engine's cleaned picture depends only on the cleaning controls, the
// shot (range, size, encoding) and the source pixels. It never depends on
// brush strokes, which are composited afterwards. When a stroke changes a
// parameter, Resolve invalidates its own node cache and asks for every frame
// again; without this cache each painted frame restarts the temporal engine
// (55-100 ms at 2K). With it, a re-render is a copy plus the composite.
//
// Entries are bit-exact engine outputs. A hit additionally requires the
// fingerprint of the current source frame to match the one recorded when the
// frame was cleaned, so an upstream grade change on that frame is never served
// stale. Memory is bounded (least recently used entries are evicted).
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef __APPLE__
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace frame_cache {

inline uint64_t physicalMemory(){
#ifdef __APPLE__
 uint64_t bytes=0;size_t size=sizeof bytes;if(sysctlbyname("hw.memsize",&bytes,&size,nullptr,0)==0)return bytes;return 0;
#elif defined(_WIN32)
 MEMORYSTATUSEX s{};s.dwLength=sizeof s;return GlobalMemoryStatusEx(&s)?uint64_t(s.ullTotalPhys):0;
#else
 const long pages=sysconf(_SC_PHYS_PAGES),page=sysconf(_SC_PAGE_SIZE);return pages>0&&page>0?uint64_t(pages)*uint64_t(page):0;
#endif
}

// ADR_FRAME_CACHE_MB overrides (0 disables). Default: 20% of physical memory,
// at most 8 GiB, at least 512 MiB.
inline size_t defaultBudget(){
 if(const char*v=std::getenv("ADR_FRAME_CACHE_MB")){char*end=nullptr;const unsigned long long mb=std::strtoull(v,&end,10);if(end!=v)return size_t(mb)<<20;}
 const uint64_t ram=physicalMemory();
 uint64_t b=ram?ram/5:(uint64_t(2)<<30);
 b=b>(uint64_t(8)<<30)?(uint64_t(8)<<30):b;b=b<(uint64_t(512)<<20)?(uint64_t(512)<<20):b;
 return size_t(b);
}

inline uint32_t fmix32(uint32_t h){
 h^=h>>16;h*=0x85ebca6bu;
 h^=h>>13;h*=0xc2b2ae35u;
 h^=h>>16;return h;
}
// Order-independent 64-bit dual-sum row hash matching the GPU host_unpack_f32
// kernel bit-for-bit across CPU, CUDA, Metal, and OpenCL.
inline uint64_t hashRow(const float* row,size_t perRow,int r){
 const size_t w=perRow/3;
 uint32_t sum_lo=0,sum_hi=0;
 const uint32_t rowBase=uint32_t(size_t(r)*w);
 for(size_t x=0;x<w;++x){
  uint32_t rb,gb,bb;
  std::memcpy(&rb,row+x*3+0,4);
  std::memcpy(&gb,row+x*3+1,4);
  std::memcpy(&bb,row+x*3+2,4);
  const uint32_t up=rowBase+uint32_t(x);
  sum_lo+=fmix32(rb^(gb*0x9e3779b1u)^(up*0x85ebca77u));
  sum_hi+=fmix32(bb^(rb*0xc2b2ae3du)^((up+1u)*0x27d4eb2fu));
 }
 return (uint64_t(sum_hi)<<32)|uint64_t(sum_lo);
}
inline uint64_t combineRows(const std::vector<uint64_t>&part,size_t){
 uint32_t sum_lo=0,sum_hi=0;
 for(uint64_t x:part){sum_lo+=uint32_t(x);sum_hi+=uint32_t(x>>32);}
 return (uint64_t(sum_hi)<<32)|uint64_t(sum_lo);
}
// 64-bit fingerprint of float samples, independent of thread count.
template<class Parallel> uint64_t fingerprint(const std::vector<float>&v,int rows,Parallel parallel){
 if(v.empty()||rows<=0)return 0;
 const size_t perRow=v.size()/size_t(rows);
 std::vector<uint64_t> part(static_cast<size_t>(rows),0);
 parallel(rows,[&](int a,int b){
  for(int r=a;r<b;++r)part[size_t(r)]=hashRow(v.data()+size_t(r)*perRow,perRow,r);
 });
 return combineRows(part,v.size());
}

class Cache {
public:
 using Frame=std::shared_ptr<const std::vector<float>>;
 explicit Cache(size_t budgetBytes):budget(budgetBytes){}
 size_t capacity()const{return budget;}
 // Returns the frame only when the stored source fingerprint matches.
 Frame find(const std::string&key,uint64_t sourcePrint){
  std::lock_guard<std::mutex> g(m);
  auto it=index.find(key);if(it==index.end()){++misses;return nullptr;}
  if(it->second->print!=sourcePrint){used-=bytes(*it->second);order.erase(it->second);index.erase(it);++stale;return nullptr;}
  order.splice(order.begin(),order,it->second);++hits;return it->second->frame;
 }
 bool contains(const std::string&key){std::lock_guard<std::mutex> g(m);return index.count(key)!=0;}
 // The stored frame and its source fingerprint, without changing the order.
 std::pair<Frame,uint64_t> peek(const std::string&key){std::lock_guard<std::mutex> g(m);auto it=index.find(key);if(it==index.end())return {nullptr,0};return {it->second->frame,it->second->print};}
 void put(const std::string&key,uint64_t sourcePrint,Frame frame){
  const size_t need=frame->size()*sizeof(float);if(!budget||need>budget)return;
  std::lock_guard<std::mutex> g(m);
  auto it=index.find(key);if(it!=index.end()){used-=bytes(*it->second);order.erase(it->second);index.erase(it);}
  while(used+need>budget&&!order.empty()){used-=bytes(order.back());index.erase(order.back().key);order.pop_back();++evicted;}
  order.push_front(Entry{key,sourcePrint,std::move(frame)});index[key]=order.begin();used+=need;
 }
 void clear(){std::lock_guard<std::mutex> g(m);order.clear();index.clear();used=0;}
 // Drops the entries whose key starts with prefix (one effect instance).
 void erasePrefix(const std::string&prefix){
  std::lock_guard<std::mutex> g(m);
  for(auto it=order.begin();it!=order.end();){if(it->key.compare(0,prefix.size(),prefix)==0){used-=bytes(*it);index.erase(it->key);it=order.erase(it);}else ++it;}
 }
 struct Stats{size_t frames,bytes,budget;uint64_t hits,misses,stale,evicted;};
 Stats stats(){std::lock_guard<std::mutex> g(m);return {order.size(),used,budget,hits,misses,stale,evicted};}
private:
 struct Entry{std::string key;uint64_t print;Frame frame;};
 static size_t bytes(const Entry&e){return e.frame->size()*sizeof(float);}
 std::mutex m;size_t budget,used=0;uint64_t hits=0,misses=0,stale=0,evicted=0;
 std::list<Entry> order;std::unordered_map<std::string,std::list<Entry>::iterator> index;
};

inline Cache& shared(){static Cache c(defaultBudget());return c;}

}  // namespace frame_cache
