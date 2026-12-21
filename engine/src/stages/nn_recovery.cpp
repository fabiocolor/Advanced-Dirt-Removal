// Auto recovery: a small convolutional classifier decides, for every spot the
// cleaning changed, whether it was real picture detail that should be given
// back. The result is a per-pixel probability map; the host thresholds it into
// a recovery matte the user can edit.
//
// Model input format: RGB as 10-bit codes,
// frames narrower than 3000 pixels enlarged 2x (bicubic) so spot sizes keep
// their meaning, a spot = 8-connected pixels whose largest channel change is
// more than 8 codes (at least 3 pixels), and per spot 160 x 160 crops of the
// source, the cleaned frame, the previous and next source frames (code >> 2)
// and the spot's own mask: 13 channels.
#include "stages/nn_recovery.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>

#include "kernels/params.h"
#include "kernels/params_nn.h"

namespace adr {
namespace {

constexpr int kCrop = 160;
constexpr int kChannels = 13;
constexpr int kBatch = 64;
constexpr int kRedCodes = 8;
constexpr int kMinArea = 3;

void parallel_rows(int n, const std::function<void(int, int)>& fn) {
  const int threads = std::max(1, std::min(32, int(std::thread::hardware_concurrency())));
  const int chunk = (n + threads - 1) / threads;
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t) {
    const int a = t * chunk, b = std::min(n, a + chunk);
    if (a < b) pool.emplace_back(fn, a, b);
  }
  for (auto& th : pool) th.join();
}

float half_to_float(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000) << 16, exp = (h >> 10) & 0x1f, man = h & 0x3ff;
  uint32_t bits;
  if (exp == 0) {
    if (man == 0) {
      bits = sign;
    } else {  // subnormal
      int e = -1;
      uint32_t m = man;
      do { m <<= 1; ++e; } while (!(m & 0x400));
      bits = sign | uint32_t(127 - 15 - e) << 23 | (m & 0x3ff) << 13;
    }
  } else if (exp == 31) {
    bits = sign | 0x7f800000u | man << 13;
  } else {
    bits = sign | (exp + 127 - 15) << 23 | man << 13;
  }
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// Cineon log (black 95, white 685, film gamma 0.6) from linear, as 10-bit code / 1023.
float cineon_from_linear(float lin) {
  static const double offset = std::pow(10.0, (95.0 - 685.0) * 0.002 / 0.6), gain = 1.0 / (1.0 - offset);
  const double v = std::max((double(lin) + gain - 1.0) / gain, 1e-10);
  return float((685.0 + std::log10(v) * 0.6 / 0.002) / 1023.0);
}

// RGB rows (top-down) -> 10-bit codes, interleaved, w*h*3.
std::vector<uint16_t> to_codes(const float* rgb, int w, int h, size_t row_floats, int encoding) {
  std::vector<uint16_t> out(size_t(w) * h * 3);
  parallel_rows(h, [&](int a, int b) {
    for (int y = a; y < b; ++y) {
      const float* s = rgb + size_t(y) * row_floats;
      uint16_t* d = out.data() + size_t(y) * w * 3;
      for (int i = 0; i < w * 3; ++i) {
        float v = s[i];
        if (!std::isfinite(v)) v = 0.f;
        if (encoding == ADR_RECOVERY_CINEON_LINEAR) v = cineon_from_linear(v);
        d[i] = uint16_t(std::min(1023.f, std::max(0.f, std::nearbyint(v * 1023.f))));
      }
    }
  });
  return out;
}

struct Tap { int i[4]; float c[4]; };

std::vector<Tap> bicubic_taps(int n, int size, int scale) {
  std::vector<Tap> t(size_t(n * scale));
  for (int o = 0; o < n * scale; ++o) {
    const float f = (o + .5f) / float(scale) - .5f;
    const int s = int(std::floor(f));
    const float x = f - float(s), A = -.75f;
    const float c0 = ((A * (x + 1) - 5 * A) * (x + 1) + 8 * A) * (x + 1) - 4 * A;
    const float c1 = ((A + 2) * x - (A + 3)) * x * x + 1;
    const float c2 = ((A + 2) * (1 - x) - (A + 3)) * (1 - x) * (1 - x) + 1;
    const float c3 = 1.f - c0 - c1 - c2;
    Tap& tp = t[size_t(o)];
    const float c[4] = {c0, c1, c2, c3};
    for (int k = 0; k < 4; ++k) {
      tp.i[k] = std::min(size - 1, std::max(0, s - 1 + k));
      tp.c[k] = c[k];
    }
  }
  return t;
}

struct GpuEnlargeTaps {
  Tensor tx_i, tx_c, ty_i, ty_c;
};

std::shared_ptr<GpuEnlargeTaps> gpu_enlarge_taps(Device& device, int w, int h, int scale) {
  const std::string key = "nn_rec_taps_" + std::to_string(w) + "x" + std::to_string(h) + "x" + std::to_string(scale);
  return device.cached<GpuEnlargeTaps>(key, [&] {
    const auto tx = bicubic_taps(w, w, scale);
    const auto ty = bicubic_taps(h, h, scale);
    std::vector<int> txi(tx.size() * 4), tyi(ty.size() * 4);
    std::vector<float> txc(tx.size() * 4), tyc(ty.size() * 4);
    for (size_t k = 0; k < tx.size(); ++k)
      for (int j = 0; j < 4; ++j) txi[k * 4 + j] = tx[k].i[j], txc[k * 4 + j] = tx[k].c[j];
    for (size_t k = 0; k < ty.size(); ++k)
      for (int j = 0; j < 4; ++j) tyi[k * 4 + j] = ty[k].i[j], tyc[k * 4 + j] = ty[k].c[j];
    return GpuEnlargeTaps{upload(device, DType::i32, {int64_t(txi.size())}, txi.data()),
                          upload(device, DType::f32, {int64_t(txc.size())}, txc.data()),
                          upload(device, DType::i32, {int64_t(tyi.size())}, tyi.data()),
                          upload(device, DType::f32, {int64_t(tyc.size())}, tyc.data())};
  });
}

// Bicubic enlargement (a = -0.75, pixel centres, edge samples repeated), rounded and clipped to [0, 1023].
std::vector<uint16_t> enlarge(const std::vector<uint16_t>& src, int w, int h, int scale) {
  if (scale == 1) return src;
  const int W = w * scale, H = h * scale;
  const auto tx = bicubic_taps(w, w, scale), ty = bicubic_taps(h, h, scale);
  std::vector<float> mid(size_t(W) * h * 3);
  parallel_rows(h, [&](int a, int b) {
    for (int y = a; y < b; ++y)
      for (int x = 0; x < W; ++x) {
        const Tap& t = tx[size_t(x)];
        for (int c = 0; c < 3; ++c) {
          float v = 0;
          for (int k = 0; k < 4; ++k) v += t.c[k] * float(src[(size_t(y) * w + t.i[k]) * 3 + c]);
          mid[(size_t(y) * W + x) * 3 + c] = v;
        }
      }
  });
  std::vector<uint16_t> out(size_t(W) * H * 3);
  parallel_rows(H, [&](int a, int b) {
    for (int y = a; y < b; ++y) {
      const Tap& t = ty[size_t(y)];
      for (int x = 0; x < W * 3; ++x) {
        float v = 0;
        for (int k = 0; k < 4; ++k) v += t.c[k] * mid[size_t(t.i[k]) * W * 3 + x];
        out[size_t(y) * W * 3 + x] = uint16_t(std::min(1023.f, std::max(0.f, std::nearbyint(v))));
      }
    }
  });
  return out;
}

struct Spot {
  int area = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
  double sx = 0, sy = 0;
};

int find(std::vector<int>& parent, int a) {
  while (parent[size_t(a)] != a) {
    parent[size_t(a)] = parent[size_t(parent[size_t(a)])];
    a = parent[size_t(a)];
  }
  return a;
}

}  // namespace

std::shared_ptr<RecoveryModel> load_recovery_model(Device& device, const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  require(bool(in), "auto recovery: model file not found");
  std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  require(data.size() > 12 && std::memcmp(data.data(), "ADRRM001", 8) == 0, "auto recovery: not a recovery model file");
  size_t o = 8;
  auto u32 = [&] {
    require(o + 4 <= data.size(), "auto recovery: truncated model file");
    uint32_t v;
    std::memcpy(&v, data.data() + o, 4);
    o += 4;
    return v;
  };
  auto model = std::make_shared<RecoveryModel>();
  const uint32_t count = u32();
  for (uint32_t l = 0; l < count; ++l) {
    RecoveryLayer layer;
    layer.kind = int(u32());
    layer.co = int(u32()), layer.ci = int(u32()), layer.k = int(u32());
    layer.stride = int(u32()), layer.pad = int(u32()), layer.flags = int(u32());
    const size_t nw = size_t(layer.co) * layer.ci * layer.k * layer.k;
    require(o + nw * 2 + size_t(layer.co) * 4 <= data.size(), "auto recovery: truncated model file");
    std::vector<float> w(nw);
    for (size_t i = 0; i < nw; ++i) {
      uint16_t h;
      std::memcpy(&h, data.data() + o + i * 2, 2);
      w[i] = half_to_float(h);
    }
    o += nw * 2;
    std::vector<float> b(size_t(layer.co));
    std::memcpy(b.data(), data.data() + o, b.size() * 4);
    o += b.size() * 4;
    layer.weight = upload(device, DType::f32, {int64_t(nw)}, w.data());
    layer.bias = upload(device, DType::f32, {layer.co}, b.data());
    layer.fc_bias = b[0];
    model->layers.push_back(layer);
  }
  require(!model->layers.empty() && model->layers.back().kind == 1, "auto recovery: model has no classifier layer");
  return model;
}

void recovery_forward_tensor(Device& device, const RecoveryModel& model, Tensor x, int B, int used, float* probs_out) {
  int c = kChannels, hgt = kCrop, wid = kCrop;
  Tensor residual;
  int rh = 0, rw = 0;  // residual geometry (the block input, or its downsampled shortcut)
  bool first = true;
  for (const RecoveryLayer& L : model.layers) {
    if (L.kind == 1) {
      Tensor logits = empty(device, DType::f32, {B});
      NnHeadParams hp{B, c, hgt * wid, L.fc_bias};
      device.launch("nn_head", grid1(size_t(B)), Dim3{64, 1, 1}, {x.b(), L.weight.b(), logits.b()}, hp);
      const std::vector<float> lg = download<float>(device, logits);
      for (int b = 0; b < used; ++b) probs_out[b] = float(1.0 / (1.0 + std::exp(-double(lg[size_t(b)]))));
      break;
    }
    const bool downsample = L.flags & 8;
    const Tensor& input = downsample ? residual : x;
    const int ih = downsample ? rh : hgt, iw = downsample ? rw : wid;
    const int ho = (ih + 2 * L.pad - L.k) / L.stride + 1, wo = (iw + 2 * L.pad - L.k) / L.stride + 1;
    Tensor out = empty(device, DType::f32, {B, L.co, ho, wo});
    const int add = (L.flags & 2) ? 1 : 0;
    NnConvParams cp{B, L.ci, ih, iw, L.co, ho, wo, L.k, L.stride, L.pad, (L.flags & 1) ? 1 : 0, add};
    const int N = B * ho * wo;
    static const bool force_scalar = [] {
      const char* v = std::getenv("ADR_NN_EXACT_SCALAR");
      return v && *v && std::strcmp(v, "0") != 0;
    }();
    const bool use_matrix = !force_scalar && device.backend() == "metal";
    const bool use_cuda_fast = !force_scalar && device.backend() == "cuda";
    if (use_matrix) {
      if (L.co <= 32) {
        device.launch("nn_conv_matrix_m32", Dim3{((N + 127) / 128) * 256, (L.co + 31) / 32, 1}, Dim3{256, 1, 1},
                      {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
      } else {
        device.launch("nn_conv_matrix", Dim3{((N + 63) / 64) * 256, (L.co + 63) / 64, 1}, Dim3{256, 1, 1},
                      {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
      }
    } else if (use_cuda_fast) {
      if (L.co <= 32) {
        device.launch("nn_conv_cuda_m32", Dim3{((N + 255) / 256) * 256, (L.co + 31) / 32, 1}, Dim3{256, 1, 1},
                      {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
      } else if (L.co >= 128) {
        device.launch("nn_conv_cuda_m128", Dim3{((N + 127) / 128) * 256, (L.co + 127) / 128, 1}, Dim3{256, 1, 1},
                      {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
      } else {
        device.launch("nn_conv_cuda_m64", Dim3{((N + 127) / 128) * 256, (L.co + 63) / 64, 1}, Dim3{256, 1, 1},
                      {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
      }
    } else {
      device.launch("nn_conv", Dim3{((N + 127) / 128) * 256, (L.co + 63) / 64, 1}, Dim3{256, 1, 1},
                    {input.b(), L.weight.b(), L.bias.b(), add ? residual.b() : out.b(), out.b()}, cp);
    }
    if (downsample) {
      residual = out, rh = ho, rw = wo;
      continue;
    }
    if (L.flags & 4) residual = x, rh = hgt, rw = wid;
    x = out;
    c = L.co, hgt = ho, wid = wo;
    if (first) {
      first = false;
      const int ph = (hgt + 2 - 3) / 2 + 1, pw = (wid + 2 - 3) / 2 + 1;
      Tensor pooled = empty(device, DType::f32, {B, c, ph, pw});
      NnPoolParams pp{B, c, hgt, wid, ph, pw};
      device.launch("nn_maxpool", grid1(size_t(B) * c * ph * pw), kGroup1, {x.b(), pooled.b()}, pp);
      x = pooled;
      hgt = ph, wid = pw;
    }
  }
}

std::vector<float> recovery_forward(Device& device, const RecoveryModel& model, const uint8_t* crops, int count) {
  std::vector<float> probs(static_cast<size_t>(count));
  const size_t crop_bytes = size_t(kChannels) * kCrop * kCrop;
  std::vector<uint8_t> padded;
  for (int start = 0; start < count; start += kBatch) {
    // Run the last batch at the next power of two, padded with blank crops.
    // Every crop is scored on its own, so the result is unchanged, and the
    // buffer pool sees only 7 batch sizes instead of a new size every frame.
    const int used = std::min(kBatch, count - start);
    int B = 1;
    while (B < used) B *= 2;
    const size_t n = size_t(B) * crop_bytes;
    const uint8_t* source = crops + size_t(start) * crop_bytes;
    if (B != used) {
      padded.assign(n, 0);
      std::memcpy(padded.data(), source, size_t(used) * crop_bytes);
      source = padded.data();
    }
    Tensor bytes = upload(device, DType::u8, {int64_t(n)}, source);
    Tensor x = empty(device, DType::f32, {B, kChannels, kCrop, kCrop});
    SizeParams sp{int(n)};
    device.launch("nn_bytes_to_float", grid1(n), kGroup1, {bytes.b(), x.b()}, sp);
    recovery_forward_tensor(device, model, std::move(x), B, used, probs.data() + start);
  }
  return probs;
}

RecoveryFrame recovery_frame(Device& device, const RecoveryModel& model, const float* prev, const float* current,
                             const float* next, const float* cleaned, int w, int h, size_t row_floats, int encoding,
                             uint8_t* probability) {
  RecoveryFrame result;
  const int scale = w < 3000 ? 2 : 1, W = w * scale, H = h * scale;
  const size_t plane_size = size_t(W) * H;
  struct RecScratch {
    std::vector<uint8_t> red;
    std::vector<int> label, parent, active;
  };
  static std::mutex scratch_mu;
  static std::vector<std::unique_ptr<RecScratch>> scratch_pool;
  std::unique_ptr<RecScratch> scratch;
  {
    std::lock_guard<std::mutex> g(scratch_mu);
    if (!scratch_pool.empty()) {
      scratch = std::move(scratch_pool.back());
      scratch_pool.pop_back();
    }
  }
  if (!scratch) scratch = std::make_unique<RecScratch>();
  struct ReturnScratch {
    std::unique_ptr<RecScratch>& s;
    ~ReturnScratch() {
      std::lock_guard<std::mutex> g(scratch_mu);
      if (scratch_pool.size() < 2) scratch_pool.push_back(std::move(s));
    }
  } ret_scratch{scratch};
  auto& red = scratch->red;
  red.resize(plane_size);

  const bool use_gpu_prep = (device.backend() != "cpu" && encoding == ADR_RECOVERY_VIDEO);
  Tensor gpu_planes[4];
  std::vector<uint8_t> cpu_planes;

  if (use_gpu_prep) {
    const NnRecEnlargeParams ep{w, h, int(row_floats), W, H};
    const size_t src_floats = h > 0 ? size_t(h - 1) * row_floats + size_t(w) * 3 : 0;
    std::shared_ptr<GpuEnlargeTaps> taps = scale > 1 ? gpu_enlarge_taps(device, w, h, scale) : nullptr;
    Tensor mid = scale > 1 ? empty(device, DType::f32, {h, W, 3}) : Tensor{};
    Tensor codes_in = empty(device, DType::u16, {h, w, 3});
    Tensor base_codes, dry_codes;
    auto prep_frame = [&](const float* rgb, int slot, bool keep_codes, Tensor& codes_out) {
      Tensor src_buf = upload(device, DType::f32, {int64_t(src_floats)}, rgb);
      device.launch("nn_rec_to_codes", Dim3{w * 3, h, 1}, Dim3{16, 16, 1}, {src_buf.b(), codes_in.b()}, ep);
      gpu_planes[slot] = empty(device, DType::u8, {3, H, W});
      if (scale == 1) {
        device.launch("nn_rec_codes_to_planes", Dim3{W, H, 1}, Dim3{16, 16, 1}, {codes_in.b(), gpu_planes[slot].b()},
                      ep);
        if (keep_codes) {
          codes_out = empty(device, DType::u16, {H, W, 3});
          device.copy(codes_out.buf, codes_in.buf, codes_out.bytes());
        }
      } else {
        device.launch("nn_rec_enlarge_h", Dim3{W, h, 1}, Dim3{16, 16, 1},
                      {codes_in.b(), taps->tx_i.b(), taps->tx_c.b(), mid.b()}, ep);
        if (keep_codes) {
          codes_out = empty(device, DType::u16, {H, W, 3});
          device.launch("nn_rec_enlarge_v", Dim3{W, H, 1}, Dim3{16, 16, 1},
                        {mid.b(), taps->ty_i.b(), taps->ty_c.b(), codes_out.b(), gpu_planes[slot].b()}, ep);
        } else {
          device.launch("nn_rec_enlarge_v_planes", Dim3{W, H, 1}, Dim3{16, 16, 1},
                        {mid.b(), taps->ty_i.b(), taps->ty_c.b(), gpu_planes[slot].b()}, ep);
        }
      }
    };
    prep_frame(current, 0, true, base_codes);
    prep_frame(cleaned, 1, true, dry_codes);
    Tensor red_gpu = empty(device, DType::u8, {H, W});
    device.launch("nn_rec_diff_red", Dim3{W, H, 1}, Dim3{16, 16, 1}, {base_codes.b(), dry_codes.b(), red_gpu.b()}, ep);
    base_codes = {};
    dry_codes = {};
    Tensor dummy;
    prep_frame(prev, 2, false, dummy);
    prep_frame(next, 3, false, dummy);
    device.download(red.data(), red_gpu.buf, red.size());
  } else {
    // Pre-extract the 4 enlarged frames into 12 planar 8-bit buffers (code >> 2)
    // so crop extraction copies rows with memcpy and releases the 16-bit frames.
    cpu_planes.resize(12 * plane_size);
    {
      auto base = enlarge(to_codes(current, w, h, row_floats, encoding), w, h, scale);
      auto dry = enlarge(to_codes(cleaned, w, h, row_floats, encoding), w, h, scale);
      parallel_rows(H, [&](int a, int b) {
        for (size_t i = size_t(a) * W; i < size_t(b) * W; ++i) {
          int m = 0;
          for (int c = 0; c < 3; ++c) {
            const uint16_t bv = base[i * 3 + c], dv = dry[i * 3 + c];
            m = std::max(m, std::abs(int(bv) - int(dv)));
            cpu_planes[size_t(c) * plane_size + i] = uint8_t(bv >> 2);
            cpu_planes[size_t(3 + c) * plane_size + i] = uint8_t(dv >> 2);
          }
          red[i] = m > kRedCodes;
        }
      });
    }
    {
      auto before = enlarge(to_codes(prev, w, h, row_floats, encoding), w, h, scale);
      auto after = enlarge(to_codes(next, w, h, row_floats, encoding), w, h, scale);
      parallel_rows(H, [&](int a, int b) {
        for (size_t i = size_t(a) * W; i < size_t(b) * W; ++i) {
          for (int c = 0; c < 3; ++c) {
            cpu_planes[size_t(6 + c) * plane_size + i] = uint8_t(before[i * 3 + c] >> 2);
            cpu_planes[size_t(9 + c) * plane_size + i] = uint8_t(after[i * 3 + c] >> 2);
          }
        }
      });
    }
  }

  auto& label = scratch->label;
  if (label.size() != plane_size) label.assign(plane_size, -1);
  auto& parent = scratch->parent;
  parent.clear();
  auto& active = scratch->active;
  active.clear();
  if (active.capacity() < plane_size / 64) active.reserve(plane_size / 64);
  for (int y = 0; y < H; ++y) {
    const uint8_t* rrow = red.data() + size_t(y) * W;
    for (int x = 0; x < W;) {
      if (x + 8 <= W) {
        uint64_t word = 0;
        std::memcpy(&word, rrow + x, 8);
        if (word == 0) {
          x += 8;
          continue;
        }
      }
      if (!rrow[x]) {
        ++x;
        continue;
      }
      const size_t i = size_t(y) * W + x;
      active.push_back(int(i));
      int l = -1;
      const int nb[4][2] = {{-1, 0}, {-1, -1}, {0, -1}, {1, -1}};
      for (auto& d : nb) {
        const int nx = x + d[0], ny = y + d[1];
        if (nx < 0 || ny < 0 || nx >= W) continue;
        const int q = label[size_t(ny) * W + nx];
        if (q < 0) continue;
        if (l < 0) {
          l = find(parent, q);
        } else {
          const int a = find(parent, l), b = find(parent, q);
          if (a != b) parent[size_t(std::max(a, b))] = std::min(a, b), l = std::min(a, b);
        }
      }
      if (l < 0) {
        l = int(parent.size());
        parent.push_back(l);
      }
      label[i] = l;
      ++x;
    }
  }
  std::vector<int> root(parent.size()), index(parent.size(), -1);
  std::vector<Spot> spots;
  for (size_t l = 0; l < parent.size(); ++l) {
    root[l] = find(parent, int(l));
    if (root[l] == int(l)) index[l] = int(spots.size()), spots.emplace_back();
  }
  for (int idx : active) {
    int& l = label[size_t(idx)];
    l = index[size_t(root[size_t(l)])];
    const int y = idx / W, x = idx - y * W;
    Spot& s = spots[size_t(l)];
    ++s.area, s.sx += x, s.sy += y;
    s.x0 = std::min(s.x0, x), s.y0 = std::min(s.y0, y), s.x1 = std::max(s.x1, x), s.y1 = std::max(s.y1, y);
  }
  std::vector<int> scored;
  for (size_t s = 0; s < spots.size(); ++s)
    if (spots[s].area >= kMinArea) scored.push_back(int(s));
  result.spots = int(spots.size());
  result.scored = int(scored.size());

  std::vector<float> probs(scored.size());
  if (use_gpu_prep) {
    // Group active pixels by spot_id once (O(active) counting sort) so building
    // each crop mask touches only the spot's active pixels (zero label[] scan, zero thread spawns).
    std::vector<int> spot_off(spots.size() + 1, 0);
    for (size_t s = 0; s < spots.size(); ++s) spot_off[s + 1] = spot_off[s] + spots[s].area;
    std::vector<int> spot_cur = spot_off;
    std::vector<int> spot_px(active.size());
    for (int idx : active) spot_px[size_t(spot_cur[size_t(label[size_t(idx)])]++)] = idx;

    const size_t mask_bytes = size_t(kCrop) * kCrop;
    const int max_b = (device.backend() == "cuda") ? 128 : kBatch;
    std::vector<uint8_t> batch_masks(size_t(max_b) * mask_bytes);
    std::vector<int> crop_xy(size_t(max_b) * 2);
    for (size_t start = 0; start < scored.size(); start += size_t(max_b)) {
      const int used = int(std::min<size_t>(size_t(max_b), scored.size() - start));
      int B = 1;
      while (B < used) B *= 2;
      std::memset(batch_masks.data(), 0, size_t(B) * mask_bytes);
      for (int b = used; b < B; ++b) {
        crop_xy[size_t(b) * 2 + 0] = -kCrop;
        crop_xy[size_t(b) * 2 + 1] = -kCrop;
      }
      for (int bk = 0; bk < used; ++bk) {
        const int spot_id = scored[start + size_t(bk)];
        const Spot& s = spots[size_t(spot_id)];
        const double cx = s.sx / s.area, cy = s.sy / s.area;
        const int x0 = int(std::nearbyint(cx - kCrop / 2.0)), y0 = int(std::nearbyint(cy - kCrop / 2.0));
        crop_xy[size_t(bk) * 2 + 0] = x0;
        crop_xy[size_t(bk) * 2 + 1] = y0;
        uint8_t* mask_plane = batch_masks.data() + size_t(bk) * mask_bytes;
        const int p0 = spot_off[size_t(spot_id)], p1 = spot_off[size_t(spot_id + 1)];
        for (int k = p0; k < p1; ++k) {
          const int idx = spot_px[size_t(k)];
          const int py = idx / W, px = idx - py * W;
          const int yy = py - y0, xx = px - x0;
          if ((unsigned)yy < (unsigned)kCrop && (unsigned)xx < (unsigned)kCrop)
            mask_plane[size_t(yy) * kCrop + size_t(xx)] = 255;
        }
      }
      Tensor masks_gpu = upload(device, DType::u8, {int64_t(size_t(B) * mask_bytes)}, batch_masks.data());
      Tensor xy_gpu = upload(device, DType::i32, {int64_t(B * 2)}, crop_xy.data());
      Tensor x = empty(device, DType::f32, {B, kChannels, kCrop, kCrop});
      NnRecCropParams cp{B, W, H, kCrop};
      device.launch("nn_rec_extract_crops", grid1(size_t(B) * kChannels * mask_bytes), kGroup1,
                    {gpu_planes[0].b(), gpu_planes[1].b(), gpu_planes[2].b(), gpu_planes[3].b(), masks_gpu.b(),
                     xy_gpu.b(), x.b()},
                    cp);
      recovery_forward_tensor(device, model, std::move(x), B, used, probs.data() + start);
    }
  } else {
    // Stream crops one batch (kBatch = 64 crops, ~21 MiB) at a time so grainy 4K
    // scans with tens of thousands of spots never allocate multi-GiB crop buffers.
    const size_t crop_bytes = size_t(kChannels) * kCrop * kCrop;
    const size_t batch_cap = std::min<size_t>(size_t(kBatch), scored.size());
    std::vector<uint8_t> batch_crops(batch_cap * crop_bytes);
    for (size_t start = 0; start < scored.size(); start += size_t(kBatch)) {
      const int used = int(std::min<size_t>(size_t(kBatch), scored.size() - start));
      std::memset(batch_crops.data(), 0, size_t(used) * crop_bytes);
      parallel_rows(used, [&](int a, int b) {
        for (int bk = a; bk < b; ++bk) {
          const int spot_id = scored[start + size_t(bk)];
          const Spot& s = spots[size_t(spot_id)];
          const double cx = s.sx / s.area, cy = s.sy / s.area;
          const int x0 = int(std::nearbyint(cx - kCrop / 2.0)), y0 = int(std::nearbyint(cy - kCrop / 2.0));
          const int xx_start = std::max(0, -x0), xx_end = std::min(kCrop, W - x0);
          const int yy_start = std::max(0, -y0), yy_end = std::min(kCrop, H - y0);
          if (xx_start >= xx_end || yy_start >= yy_end) continue;
          const size_t copy_w = size_t(xx_end - xx_start);
          uint8_t* out = batch_crops.data() + size_t(bk) * crop_bytes;
          for (int ch = 0; ch < 12; ++ch) {
            const uint8_t* src_plane = cpu_planes.data() + size_t(ch) * plane_size;
            uint8_t* dst_plane = out + size_t(ch) * kCrop * kCrop;
            for (int yy = yy_start; yy < yy_end; ++yy) {
              std::memcpy(dst_plane + size_t(yy) * kCrop + size_t(xx_start),
                          src_plane + size_t(y0 + yy) * W + size_t(x0 + xx_start), copy_w);
            }
          }
          const int my_start = std::max(yy_start, s.y0 - y0);
          const int my_end = std::min(yy_end, s.y1 - y0 + 1);
          const int mx_start = std::max(xx_start, s.x0 - x0);
          const int mx_end = std::min(xx_end, s.x1 - x0 + 1);
          uint8_t* mask_plane = out + size_t(12) * kCrop * kCrop;
          for (int yy = my_start; yy < my_end; ++yy) {
            const int* lrow = label.data() + size_t(y0 + yy) * W + size_t(x0);
            uint8_t* mrow = mask_plane + size_t(yy) * kCrop;
            for (int xx = mx_start; xx < mx_end; ++xx)
              if (lrow[xx] == spot_id) mrow[xx] = 255;
          }
        }
      });
      const std::vector<float> bp = recovery_forward(device, model, batch_crops.data(), used);
      std::copy(bp.begin(), bp.end(), probs.begin() + std::ptrdiff_t(start));
    }
  }
  std::vector<uint8_t> by_spot_q(spots.size(), 0);
  result.spot_probability.resize(scored.size());
  for (size_t k = 0; k < scored.size(); ++k) {
    const int sid = scored[k];
    const Spot& s = spots[size_t(sid)];
    const float pr = probs[k];
    by_spot_q[size_t(sid)] = uint8_t(1 + std::nearbyint(std::min(1.f, pr) * 254.f));
    result.spot_probability[k] = {float(s.sx / s.area / scale), float(s.sy / s.area / scale), s.area, pr};
  }
  // Native probability map: the largest probability of any scored spot under the pixel's footprint.
  std::memset(probability, 0, size_t(w) * h);
  for (int idx : active) {
    const uint8_t q = by_spot_q[size_t(label[size_t(idx)])];
    if (!q) continue;
    const int py = idx / W, px = idx - py * W;
    uint8_t& dst = probability[size_t(py / scale) * w + (px / scale)];
    if (q > dst) dst = q;
  }
  for (int idx : active) label[size_t(idx)] = -1;
  return result;
}

}  // namespace adr
