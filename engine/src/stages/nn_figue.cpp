#include "stages/nn_figue.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>

#include "kernels/params.h"
#include "kernels/params_nn.h"
#include "tensor.h"

namespace adr {
namespace {

constexpr int tile = 256;
constexpr int overlap = 32;
constexpr size_t maxPixels = size_t(16) << 20;
constexpr float lowLogit = 2.1972246f;   // logit(.90), rectangle support and filter threshold
constexpr float seedLogit = 3.4760987f;  // logit(.97), detector confidence

struct Shape { int in, out, kernel; };
constexpr Shape shapes[] = {
  {9,32,3},{32,32,3},{32,64,3},{64,64,3},{64,128,3},{128,128,3},{128,256,3},{256,256,3},
  {256,256,3},{256,256,3},{512,128,3},{128,128,3},{256,64,3},{64,64,3},{128,32,3},{32,32,3},
  {64,32,3},{32,32,3},{32,1,1},
};
struct Layer { Buffer weights, bias; };
using Network = std::array<Layer, 19>;

Buffer read(Device& device, std::istream& stream, size_t count) {
  std::vector<float> data(count);
  require(bool(stream.read(reinterpret_cast<char*>(data.data()), std::streamsize(count * sizeof(float)))),
          "Truncated Figue model");
  require(std::all_of(data.begin(), data.end(), [](float x){ return std::isfinite(x); }),
          "Invalid Figue model coefficients");
  auto buffer = device.alloc(count * sizeof(float));
  device.upload(buffer, data.data(), buffer.bytes());
  return buffer;
}

Buffer forward(Device& device, const Network& network, const Buffer& input, int batch) {
  int side = tile;
  size_t index = 0;
  auto conv = [&](const Buffer& src) {
    const Shape shape = shapes[index];
    const auto& layer = network[index++];
    auto dst = device.alloc(size_t(batch) * side * side * shape.out * sizeof(float));
    const int pixels = batch * side * side;
    const NnConvParams params{batch,shape.in,side,side,shape.out,side,side,shape.kernel,1,shape.kernel/2,
                              shape.out!=1,0};
    static const bool force_scalar = [] {
      const char* v = std::getenv("ADR_NN_EXACT_SCALAR");
      return v && *v && std::strcmp(v, "0") != 0;
    }();
    const bool use_matrix = !force_scalar && device.backend() == "metal";
    const bool use_cuda_fast = !force_scalar && device.backend() == "cuda";
    if (use_matrix) {
      if (shape.out <= 32) {
        device.launch("nn_conv_matrix_m32", Dim3{((pixels+127)/128)*256,(shape.out+31)/32,1}, Dim3{256,1,1},
                      {&src,&layer.weights,&layer.bias,&dst,&dst},params);
      } else {
        device.launch("nn_conv_matrix", Dim3{((pixels+63)/64)*256,(shape.out+63)/64,1}, Dim3{256,1,1},
                      {&src,&layer.weights,&layer.bias,&dst,&dst},params);
      }
    } else if (use_cuda_fast) {
      if (shape.out <= 32) {
        device.launch("nn_conv_cuda_m32", Dim3{((pixels+255)/256)*256,(shape.out+31)/32,1}, Dim3{256,1,1},
                      {&src,&layer.weights,&layer.bias,&dst,&dst},params);
      } else if (shape.out >= 128) {
        device.launch("nn_conv_cuda_m128", Dim3{((pixels+127)/128)*256,(shape.out+127)/128,1}, Dim3{256,1,1},
                      {&src,&layer.weights,&layer.bias,&dst,&dst},params);
      } else {
        device.launch("nn_conv_cuda_m64", Dim3{((pixels+127)/128)*256,(shape.out+63)/64,1}, Dim3{256,1,1},
                      {&src,&layer.weights,&layer.bias,&dst,&dst},params);
      }
    } else {
      device.launch("nn_conv", Dim3{((pixels+127)/128)*256,(shape.out+63)/64,1}, Dim3{256,1,1},
                    {&src,&layer.weights,&layer.bias,&dst,&dst},params);
    }
    return dst;
  };
  auto block = [&](Buffer x) {
    Buffer h = conv(x);
    x = {};
    return conv(h);
  };
  auto x = input;
  std::array<Buffer, 4> skip;
  for (int level = 0; level < 4; ++level) {
    skip[level] = block(x);
    const int channels = shapes[index-1].out, pooled = side / 2;
    x = device.alloc(size_t(batch) * channels * pooled * pooled * sizeof(float));
    device.launch("nn_pool2",grid1(size_t(batch)*channels*pooled*pooled),kGroup1,{&skip[level],&x},
                  NnPoolParams{1,batch*channels,side,side,pooled,pooled});
    side = pooled;
  }
  x = block(x);
  for (int level = 3; level >= 0; --level) {
    const int channels = shapes[index-1].out, skipChannels = shapes[level*2+1].out;
    auto joined = device.alloc(size_t(batch) * (channels+skipChannels) * 4 * side * side * sizeof(float));
    device.launch("nn_up_skip",grid1(size_t(batch)*(channels+skipChannels)*4*side*side),kGroup1,
                  {&x,&skip[level],&joined},NnUpParams{batch,side,side,channels,skipChannels});
    side *= 2;
    skip[level] = {};
    x = block(joined);
  }
  return conv(x);
}

struct FiguePool {
  std::mutex lock;
  std::condition_variable cv, done_cv;
  std::vector<std::thread> workers;
  const std::function<void(int, int)>* task = nullptr;
  int n = 0, threads = 1, gen = 0, rem = 0;
  bool stop = false;
  FiguePool() {
    threads = std::max(1, std::min(16, int(std::thread::hardware_concurrency())));
    for (int id = 1; id < threads; ++id) {
      workers.emplace_back([this, id] {
        int seen = 0;
        for (;;) {
          const std::function<void(int, int)>* fn = nullptr;
          int total = 0, tcnt = 1;
          {
            std::unique_lock<std::mutex> ul(lock);
            cv.wait(ul, [&] { return stop || gen != seen; });
            if (stop) return;
            seen = gen;
            fn = task;
            total = n;
            tcnt = threads;
          }
          const int chunk = (total + tcnt - 1) / tcnt;
          const int a = id * chunk, b = std::min(total, a + chunk);
          if (a < b) (*fn)(a, b);
          std::lock_guard<std::mutex> g(lock);
          if (--rem == 0) done_cv.notify_one();
        }
      });
    }
  }
  ~FiguePool() {
    {
      std::lock_guard<std::mutex> g(lock);
      stop = true;
    }
    cv.notify_all();
    for (auto& w : workers)
      if (w.joinable()) w.join();
  }
  void run(int total, const std::function<void(int, int)>& fn) {
    if (threads <= 1 || total < 32) {
      fn(0, total);
      return;
    }
    std::unique_lock<std::mutex> ul(lock);
    if (rem > 0) {
      ul.unlock();
      fn(0, total);
      return;
    }
    task = &fn;
    n = total;
    rem = threads - 1;
    ++gen;
    ul.unlock();
    cv.notify_all();
    const int chunk = (total + threads - 1) / threads;
    const int b = std::min(total, chunk);
    if (b > 0) fn(0, b);
    ul.lock();
    done_cv.wait(ul, [&] { return rem == 0; });
  }
};

void parallel_rows(int n, const std::function<void(int, int)>& fn) {
  static FiguePool pool;
  pool.run(n, fn);
}

int code(float x) {
  return std::isfinite(x) ? int(std::nearbyint(std::clamp(x,0.f,1.f)*1023.f))/4 : 0;
}

// Frame access and coordinates are top-down. Downsample 4K captures to the
// detector's training scale and preserve the native scale for smaller inputs.
void prepare_into(const float* rgb, int w, int h, int scale, int W, int H, std::vector<uint8_t>& out) {
  out.resize(size_t(W)*H*3);
  parallel_rows(H, [&](int y0, int y1) {
    if (scale == 1) {
      for (int y = y0; y < y1; ++y) {
        const float* src = rgb + size_t(y) * w * 3;
        uint8_t* dst = out.data() + size_t(y) * W * 3;
        for (int i = 0; i < W * 3; ++i) dst[i] = uint8_t(code(src[i]));
      }
      return;
    }
    for (int y = y0; y < y1; ++y)
      for (int x = 0; x < W; ++x)
        for (int c = 0; c < 3; ++c) {
          int sum = 0, n = 0;
          for (int yy = y * scale; yy < std::min(h, (y + 1) * scale); ++yy)
            for (int xx = x * scale; xx < std::min(w, (x + 1) * scale); ++xx)
              sum += code(rgb[(size_t(yy) * w + xx) * 3 + c]), ++n;
          out[(size_t(y) * W + x) * 3 + c] = uint8_t((sum + n / 2) / n);
        }
  });
}

bool near_cut(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  double difference=0;
  size_t n=0;
  for(size_t i=0; i<a.size(); i+=3*17) {
    for(size_t c=0;c<3;++c) difference+=std::abs(int(a[i+c])-int(b[i+c]));
    n+=3;
  }
  return difference > 25.0 * n;
}

struct Candidate {
  adr_figue_box box;
  float detector;
};

std::vector<adr_figue_box> boxes(const std::vector<float>& det,const std::vector<float>& filter,
                               int W,int H,int w,int h,int scale) {
  std::vector<uint8_t> mask(size_t(W)*H);
  for(int y=2;y<H-2;++y) for(int x=2;x<W-2;++x) {
    if(det[size_t(y)*W+x]<lowLogit)continue;
    for(int dy=-1;dy<=1;++dy)for(int dx=-1;dx<=1;++dx) mask[size_t(y+dy)*W+x+dx]=1;
  }
  std::vector<Candidate> candidates;
  std::vector<int> component;
  for(int p=0;p<int(mask.size());++p) {
    if(!mask[p])continue;
    component.clear();component.push_back(p);mask[p]=0;
    int x0=W,y0=H,x1=0,y1=0;
    float pd=-100.f,pf=-100.f;
    for(size_t k=0;k<component.size();++k) {
      const int i=component[k], x=i%W, y=i/W;
      x0=std::min(x0,x);y0=std::min(y0,y);x1=std::max(x1,x+1);y1=std::max(y1,y+1);
      pd=std::max(pd,det[i]);pf=std::max(pf,filter[i]);
      for(int dy=-1;dy<=1;++dy)for(int dx=-1;dx<=1;++dx) {
        const int j=i+dy*W+dx; // outer row and column are always zero
        if(mask[j]){mask[j]=0;component.push_back(j);}
      }
    }
    if(component.size()<6||component.size()>2500||std::max(x1-x0,y1-y0)>60||
       x0<=4||y0<=4||x1>=W-4||y1>=H-4||pd<seedLogit||pf<lowLogit)continue;
    candidates.push_back({{std::max(0,x0*scale-6),std::max(0,y0*scale-6),
                           std::min(w,x1*scale+6),std::min(h,y1*scale+6)},pd});
  }
  std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){
    return a.detector>b.detector;
  });
  std::vector<adr_figue_box> result;
  for (const auto& c : candidates) {
    if(result.size()==ADR_FIGUE_MAX_BOXES)break;
    result.push_back(c.box);
  }
  return result;
}

std::vector<adr_figue_box> infer_frame(Device& device,const Network& detection,const Network& filtering,
                                     const float* prev,const float* current,const float* next,int w,int h,int scale) {
  const int W=(w+scale-1)/scale, H=(h+scale-1)/scale;
  require(size_t(W)*H<=maxPixels,"Figue analysis is limited to 16 megapixels at detection scale");
  struct FigueScratch {
    std::array<std::vector<uint8_t>, 3> frames;
    std::vector<float> detector, filter;
  };
  static std::mutex fscratch_mu;
  static std::vector<std::unique_ptr<FigueScratch>> fscratch_pool;
  std::unique_ptr<FigueScratch> fscratch;
  {
    std::lock_guard<std::mutex> g(fscratch_mu);
    if (!fscratch_pool.empty()) {
      fscratch = std::move(fscratch_pool.back());
      fscratch_pool.pop_back();
    }
  }
  if (!fscratch) fscratch = std::make_unique<FigueScratch>();
  struct RetFScratch {
    std::unique_ptr<FigueScratch>& s;
    ~RetFScratch() {
      std::lock_guard<std::mutex> g(fscratch_mu);
      if (fscratch_pool.size() < 2) fscratch_pool.push_back(std::move(s));
    }
  } ret_fscratch{fscratch};
  auto& frames = fscratch->frames;
  prepare_into(prev, w, h, scale, W, H, frames[0]);
  prepare_into(current, w, h, scale, W, H, frames[1]);
  prepare_into(next, w, h, scale, W, H, frames[2]);
  if(near_cut(frames[0],frames[1])||near_cut(frames[1],frames[2]))return {};

  auto& detector = fscratch->detector;
  auto& filter = fscratch->filter;
  detector.assign(size_t(W)*H, -100.f);
  filter.assign(size_t(W)*H, -100.f);
  const size_t tilePixels=tile*tile;
  const int step=tile-2*overlap;
  struct TilePos { int x0, y0; };
  std::vector<TilePos> tiles;
  for(int y0=0;;y0=std::min(y0+step,std::max(0,H-tile))) {
    for(int x0=0;;x0=std::min(x0+step,std::max(0,W-tile))) {
      tiles.push_back({x0, y0});
      if(x0+tile>=W)break;
    }
    if(y0+tile>=H)break;
  }

  std::array<Buffer, 3> gpuFrames;
  for (int f = 0; f < 3; ++f) {
    gpuFrames[f] = device.alloc(frames[f].size());
    device.upload(gpuFrames[f], frames[f].data(), frames[f].size());
  }

  const int maxBatch = (device.backend() == "cpu") ? 1 : (device.backend() == "opencl" ? 4 : (device.backend() == "cuda" ? 16 : 8));
  std::vector<float> batchScores(size_t(maxBatch) * tilePixels);
  std::vector<int> xyBuf(size_t(maxBatch) * 2);
  std::vector<size_t> allHits;
  allHits.reserve(tiles.size());

  auto runBatch = [&](const Network& network, std::vector<int>& xy, int usedCount) {
    // Pad batch to power-of-two so the GPU buffer pool holds only a few sizes.
    int B = 1;
    while (B < usedCount) B *= 2;
    for (int b = usedCount; b < B; ++b) {
      xy[size_t(b) * 2 + 0] = 0;
      xy[size_t(b) * 2 + 1] = 0;
    }
    auto xyGpu = device.alloc(size_t(B) * 2 * sizeof(int));
    device.upload(xyGpu, xy.data(), size_t(B) * 2 * sizeof(int));
    auto tileBuf = device.alloc(size_t(B) * 9 * tilePixels * sizeof(float));
    FigueTileParams tp{B, W, H, tile};
    device.launch("nn_figue_tiles", grid1(size_t(B) * 9 * tilePixels), kGroup1,
                  {&gpuFrames[0], &gpuFrames[1], &gpuFrames[2], &xyGpu, &tileBuf}, tp);
    auto values = forward(device, network, tileBuf, B);
    tileBuf = {};
    device.download(batchScores.data(), values, size_t(usedCount) * tilePixels * sizeof(float));
  };

  // Pass 1: run detection across all tiles in large batches and collect every hit tile.
  for (size_t start = 0; start < tiles.size(); start += size_t(maxBatch)) {
    const int B = int(std::min<size_t>(size_t(maxBatch), tiles.size() - start));
    for (int b = 0; b < B; ++b) {
      xyBuf[size_t(b) * 2 + 0] = tiles[start + size_t(b)].x0;
      xyBuf[size_t(b) * 2 + 1] = tiles[start + size_t(b)].y0;
    }
    runBatch(detection, xyBuf, B);
    for (int b = 0; b < B; ++b) {
      const int x0 = tiles[start + size_t(b)].x0, y0 = tiles[start + size_t(b)].y0;
      const int xa = x0 ? overlap : 0, ya = y0 ? overlap : 0;
      const int xb = x0 + tile < W ? tile - overlap : W - x0;
      const int yb = y0 + tile < H ? tile - overlap : H - y0;
      const float* sc = batchScores.data() + size_t(b) * tilePixels;
      bool candidate = false;
      for (int y = ya; y < yb; ++y)
        for (int x = xa; x < xb; ++x) {
          const float score = sc[size_t(y) * tile + x];
          auto& dest = detector[size_t(y0 + y) * W + x0 + x];
          dest = std::max(dest, score);
          candidate = candidate || score >= lowLogit;
        }
      if (candidate) allHits.push_back(start + size_t(b));
    }
  }
  // Pass 2: run filtering once across all hit tiles in dense full batches.
  for (size_t start = 0; start < allHits.size(); start += size_t(maxBatch)) {
    const int Hc = int(std::min<size_t>(size_t(maxBatch), allHits.size() - start));
    for (int k = 0; k < Hc; ++k) {
      const auto& t = tiles[allHits[start + size_t(k)]];
      xyBuf[size_t(k) * 2 + 0] = t.x0;
      xyBuf[size_t(k) * 2 + 1] = t.y0;
    }
    runBatch(filtering, xyBuf, Hc);
    for (int k = 0; k < Hc; ++k) {
      const auto& t = tiles[allHits[start + size_t(k)]];
      const int x0 = t.x0, y0 = t.y0;
      const int xa = x0 ? overlap : 0, ya = y0 ? overlap : 0;
      const int xb = x0 + tile < W ? tile - overlap : W - x0;
      const int yb = y0 + tile < H ? tile - overlap : H - y0;
      const float* sc = batchScores.data() + size_t(k) * tilePixels;
      for (int y = ya; y < yb; ++y)
        for (int x = xa; x < xb; ++x) {
          const float score = sc[size_t(y) * tile + x];
          auto& dest = filter[size_t(y0 + y) * W + x0 + x];
          dest = std::max(dest, score);
        }
    }
  }
  return boxes(detector,filter,W,H,w,h,scale);
}

} // namespace

struct FigueModel { Network detector, filter; };

std::shared_ptr<FigueModel> load_figue_model(Device& device,const std::string& path) {
  std::ifstream file(path,std::ios::binary);
  char magic[8]{};
  uint32_t count=0;
  require(bool(file.read(magic,8).read(reinterpret_cast<char*>(&count),4))&&
          std::memcmp(magic,"ADRFG001",8)==0&&count==2,"Figue model resource is missing or invalid");
  auto result=std::make_shared<FigueModel>();
  for(auto* network : {&result->detector,&result->filter}) {
    for(size_t i=0;i<network->size();++i) {
      auto& layer=(*network)[i];
      const Shape shape=shapes[i];
      layer.weights=read(device,file,size_t(shape.in)*shape.out*shape.kernel*shape.kernel);
      layer.bias=read(device,file,shape.out);
    }
  }
  require(file.peek()==std::char_traits<char>::eof(),"Unexpected extra data in Figue model");
  return result;
}

std::vector<adr_figue_box> figue_frame(Device& device,const FigueModel& model,const float* prev,
                                     const float* current,const float* next,int w,int h) {
  const int scale=w>=3000?2:1;
  auto result=infer_frame(device,model.detector,model.filter,prev,current,next,w,h,scale);
  // Cropped scans can retain the grain and dirt scale of a larger source.
  if(result.empty()&&scale==1&&std::min(w,h)>=2*tile)
    result=infer_frame(device,model.detector,model.filter,prev,current,next,w,h,2);
  return result;
}

} // namespace adr
