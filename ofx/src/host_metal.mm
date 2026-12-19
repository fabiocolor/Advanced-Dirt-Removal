#include "host_metal.h"
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <cstring>
#include <stdexcept>
#include <limits>
#include <mutex>
#include <vector>

namespace adr_host {
namespace {
void completed(id<MTLCommandBuffer> command) {
 if(!command)throw std::runtime_error("Metal host transport: cannot create command buffer");
 [command commit];[command waitUntilCompleted];
 if(command.status!=MTLCommandBufferStatusCompleted)
  throw std::runtime_error("Metal host transport: transfer failed");
}

// Small per-device pool for Private-buffer staging so we avoid allocating and
// freeing 32-132 MB MTLBuffers on every frame.
struct StagePool {
 std::mutex lock;
 struct Entry { void* device; id<MTLBuffer> buffer; };
 std::vector<Entry> entries;
 size_t totalBytes=0;
 static constexpr size_t kMaxPoolBytes=768u*1024u*1024u;
 id<MTLBuffer> acquire(id<MTLDevice> dev,size_t required) {
  std::lock_guard<std::mutex> guard(lock);
  void* key=(__bridge void*)dev;
  size_t bestIdx=entries.size(),bestLen=std::numeric_limits<size_t>::max();
  for(size_t i=0;i<entries.size();++i) {
   if(entries[i].device!=key)continue;
   const size_t len=entries[i].buffer.length;
   if(len>=required&&len<bestLen){bestLen=len;bestIdx=i;}
  }
  if(bestIdx<entries.size()) {
   id<MTLBuffer> b=entries[bestIdx].buffer;
   totalBytes-=b.length;
   entries.erase(entries.begin()+ptrdiff_t(bestIdx));
   return b;
  }
  return [dev newBufferWithLength:required options:MTLResourceStorageModeShared];
 }
 void release(id<MTLDevice> dev,id<MTLBuffer> b) {
  if(!b)return;
  std::lock_guard<std::mutex> guard(lock);
  if(b.length>kMaxPoolBytes)return;
  while(totalBytes+b.length>kMaxPoolBytes&&!entries.empty()) {
   totalBytes-=entries.front().buffer.length;
   entries.erase(entries.begin());
  }
  if(entries.size()>=4){totalBytes-=entries.front().buffer.length;entries.erase(entries.begin());}
  totalBytes+=b.length;
  entries.push_back({(__bridge void*)dev,b});
 }
};
StagePool& stagePool(){static StagePool p;return p;}

class StagedImage final:public MetalImage {
 id<MTLCommandQueue> queue_;
 id<MTLBuffer> image_,stage_;
 size_t length_=0;
 bool direct_=false;
public:
 StagedImage(void* queue,void* image,size_t requiredBytes,bool download) {
  @autoreleasepool {
   queue_=(__bridge id<MTLCommandQueue>)queue;
   image_=(__bridge id<MTLBuffer>)image;
   if(!queue_||!image_||!requiredBytes||image_.length<requiredBytes)
    throw std::runtime_error("Metal host transport: invalid image/queue/size");
   if(image_.device!=queue_.device)
    throw std::runtime_error("Metal host transport: image and queue use different devices");
   length_=requiredBytes;
   const bool sharedHost=(image_.storageMode==MTLStorageModeShared&&image_.contents!=nullptr);
   // Apple Silicon unified memory fast path: read-only inputs can read directly
   // from Shared host memory after synchronizing the host queue (zero allocation,
   // zero GPU blit copy). Outputs stage in a pooled buffer so partial windows
   // never touch outside/padding bytes, and upload via direct memcpy when Shared.
   if(download&&sharedHost) {
    direct_=true;
    id<MTLCommandBuffer> command=[queue_ commandBuffer];
    completed(command);
    return;
   }
   stage_=stagePool().acquire(queue_.device,requiredBytes);
   if(!stage_||!stage_.contents)throw std::runtime_error("Metal host transport: cannot allocate staging buffer");
   if(download) {
    id<MTLCommandBuffer> command=[queue_ commandBuffer];
    id<MTLBlitCommandEncoder> blit=[command blitCommandEncoder];
    if(!blit)throw std::runtime_error("Metal host transport: cannot create download encoder");
    [blit copyFromBuffer:image_ sourceOffset:0 toBuffer:stage_ destinationOffset:0 size:requiredBytes];
    [blit endEncoding];completed(command);
   }
  }
 }
 ~StagedImage() override {
  if(stage_&&queue_)stagePool().release(queue_.device,stage_);
 }
 char* data() const noexcept override {return static_cast<char*>(direct_?image_.contents:stage_.contents);}
 void uploadRows(size_t start,size_t stride,size_t rowBytes,size_t rows) override {
  if(!rows||!rowBytes)return;
  const size_t limit=direct_?image_.length:stage_.length;
  // Check without unsigned overflow, before any command can publish output.
  if(start>limit||rowBytes>limit-start||
     (rows>1&&(stride<rowBytes||stride>(limit-start-rowBytes)/(rows-1))))
   throw std::runtime_error("Metal host transport: output window exceeds staging buffer");
  if(direct_)return;
  if(image_.storageMode==MTLStorageModeShared&&image_.contents) {
   @autoreleasepool {
    id<MTLCommandBuffer> command=[queue_ commandBuffer];
    completed(command);
   }
   auto* dst=static_cast<char*>(image_.contents);
   const auto* src=static_cast<const char*>(stage_.contents);
   if(stride==rowBytes) {
    const size_t total=rowBytes*rows;
    if(total>=4u*1024u*1024u) {
     const size_t chunks=4;
     dispatch_apply(chunks,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^(size_t c) {
      const size_t a=(total*c)/chunks,b=(total*(c+1))/chunks;
      if(b>a)std::memcpy(dst+start+a,src+start+a,b-a);
     });
    } else std::memcpy(dst+start,src+start,total);
   } else if(rows>=128&&rowBytes*rows>=4u*1024u*1024u) {
    const size_t chunks=4;
    dispatch_apply(chunks,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^(size_t c) {
     const size_t y0=(rows*c)/chunks,y1=(rows*(c+1))/chunks;
     for(size_t y=y0;y<y1;++y){const size_t offset=start+y*stride;std::memcpy(dst+offset,src+offset,rowBytes);}
    });
   } else for(size_t y=0;y<rows;++y){const size_t offset=start+y*stride;std::memcpy(dst+offset,src+offset,rowBytes);}
   return;
  }
  @autoreleasepool {
   id<MTLCommandBuffer> command=[queue_ commandBuffer];
   id<MTLBlitCommandEncoder> blit=[command blitCommandEncoder];
   if(!blit)throw std::runtime_error("Metal host transport: cannot create upload encoder");
   if(stride==rowBytes) {
    [blit copyFromBuffer:stage_ sourceOffset:start toBuffer:image_ destinationOffset:start size:rowBytes*rows];
   } else {
    for(size_t y=0;y<rows;++y) {
     const size_t offset=start+y*stride;
     [blit copyFromBuffer:stage_ sourceOffset:offset toBuffer:image_ destinationOffset:offset size:rowBytes];
    }
   }
   [blit endEncoding];
   // Completing these bounded transfers establishes ordering and keeps staging
   // memory alive through the copy before returning it to the pool.
   completed(command);
  }
 }
};
}
std::unique_ptr<MetalImage> stageMetalImage(void* queue,void* image,size_t bytes,bool download) {
 return std::make_unique<StagedImage>(queue,image,bytes,download);
}
}
