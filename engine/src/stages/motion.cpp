// Group "motion": multilevel pair motion estimation.
#include "stages/motion.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "kernels/params_motion.h"

namespace adr {
namespace {

constexpr int kGroupThreads = 256;

// Development profiling: when set, estimate_pair synchronizes after each step
// and records wall time per step label (debug stage motion_profile only).
std::vector<std::pair<std::string, double>>* g_profile = nullptr;
std::chrono::steady_clock::time_point g_profile_start;

void profile_step(Device& device, const std::string& label) {
  if (!g_profile) return;
  device.synchronize();
  const auto now = std::chrono::steady_clock::now();
  g_profile->push_back({label, std::chrono::duration<double, std::milli>(now - g_profile_start).count()});
  g_profile_start = now;
}

int grid_size(int n, int block) { return (n + block - 1) / block; }

// motion_penalty_table(width, height, repair_amount, falloff). Host float32 with
// correctly rounded sqrt; for every default configuration the values sit at
// least 1e-3 away from an integer truncation boundary.
std::vector<int> penalty_host(int width, int height, float repair_amount, double falloff) {
  std::vector<int> table(size_t(width) * height);
  const float scale = float(falloff / double(width / 2));
  for (int i = 0; i < height; ++i) {
    const float y = float(i - height / 2);
    for (int j = 0; j < width; ++j) {
      const float x = float(j - width / 2);
      const float yy = y * y, xx = x * x;
      const float radius = std::sqrt(yy + xx) * scale;
      const float r2 = radius * radius;
      const float curve = 2.0f / (std::exp2(-r2) + 1.0f) - 1.0f;
      const float product = curve * repair_amount;
      const int v = int(product + 0.5f);
      table[size_t(i) * width + j] = v < 1 ? 1 : v;
    }
  }
  table[size_t(height / 2) * width + width / 2] = 0;
  return table;
}

Tensor penalty_table(Device& device, int width, int height, float repair_amount, double falloff = 2.5) {
  uint32_t bits;
  std::memcpy(&bits, &repair_amount, 4);
  char key[96];
  std::snprintf(key, sizeof key, "motion_penalty_%dx%d_%08x_%.17g", width, height, bits, falloff);
  return *device.cached<Tensor>(key, [&] {
    std::vector<int> host = penalty_host(width, height, repair_amount, falloff);
    return upload(device, DType::i32, {height, width}, host.data());
  });
}

struct Search {
  Tensor vectors, error, texture;
};

// Strip geometry shared by the register-blocked searches.
void strip_layout(MotionSearchParams& p, int strip) {
  p.nsx = (p.pw + strip - 1) / strip;
  p.tpb = p.nsx * p.ph;
  require(p.tpb <= kGroupThreads, "motion: search window too large");
  p.bpg = kGroupThreads / p.tpb;
}

MotionSearchParams search_params(const Tensor& current, const Tensor& penalty, int block) {
  MotionSearchParams p{};
  p.h = current.dim(0), p.w = current.dim(1), p.block = block;
  p.gh = (p.h + block - 1) / block, p.gw = (p.w + block - 1) / block;
  p.ph = penalty.dim(0), p.pw = penalty.dim(1);
  return p;
}

// Per-block clamped texture of a packed level (shared by search, regularize and retest).
Tensor packed_texture(Device& device, const Tensor& current) {
  MotionSearchParams p{};
  p.h = current.dim(0), p.w = current.dim(1), p.block = 8, p.gh = (p.h + 7) / 8, p.gw = (p.w + 7) / 8;
  Tensor out = empty(device, DType::u8, {p.gh, p.gw});
  device.launch("motion_packed_texture", grid1(size_t(p.gh) * p.gw), Dim3{64, 1, 1}, {current.b(), out.b()}, p);
  return out;
}

Tensor byte_texture(Device& device, const Tensor& current, int block) {
  MotionSearchParams p{};
  p.h = current.dim(0), p.w = current.dim(1), p.block = block;
  p.gh = (p.h + block - 1) / block, p.gw = (p.w + block - 1) / block;
  Tensor out = empty(device, DType::u8, {p.gh, p.gw});
  device.launch("motion_byte_texture", grid1(size_t(p.gh) * p.gw), Dim3{64, 1, 1}, {current.b(), out.b()}, p);
  return out;
}

// coarse_motion_search. gate: blocks whose gate is zero keep the prior. list:
// only blocks list[0..count) are searched and written into *into (and *err_into if given).
Search packed_search(Device& device, const Tensor& current, const Tensor& reference, const Tensor& prior,
                     const Tensor& penalty, const Tensor& texture, const Tensor* gate, int scale, int blend_amount,
                     const Tensor* list = nullptr, const Tensor* count = nullptr, Tensor* into = nullptr,
                     const Tensor* up_error = nullptr, Tensor* err_into = nullptr) {
  MotionSearchParams p = search_params(current, penalty, 8);
  require(p.h >= 8 && p.w >= 8, "motion: packed search requires complete 8x8 blocks");
  require(prior.dim(0) == p.gh && prior.dim(1) == p.gw, "motion: prior does not match the 8x8 block grid");
  require(p.ph / 2 <= p.h - 8 && p.pw / 2 <= p.w - 8, "motion: search window too large for the analysis image");
  require(p.ph * p.pw <= 1024, "motion: search window too large");
  p.scale = scale, p.blend_amount = blend_amount, p.gated = list ? 2 : gate ? 1 : 0;
  p.threshold = (!gate && up_error) ? 1 : -1;
  // Strip width 4 (motion_packed_search_4).
  const int strip = 4;
  strip_layout(p, strip);
  Search out;
  out.vectors = into ? *into : empty(device, DType::i16, {p.gh, p.gw, 2});
  out.error = err_into ? *err_into : empty(device, DType::u8, {p.gh, p.gw});
  out.texture = texture;
  const Buffer* gate_buf = gate ? gate->b() : up_error ? up_error->b() : prior.b();
  const int full_groups = grid_size(p.gh * p.gw, p.bpg);
  const int groups = list ? std::min(full_groups, 512) : full_groups;
  if (list) p.block = groups;
  device.launch("motion_packed_search_" + std::to_string(strip), grid1(size_t(groups) * p.tpb * p.bpg),
          Dim3{p.tpb * p.bpg, 1, 1},
          {current.b(), reference.b(), prior.b(), penalty.b(), gate_buf, texture.b(),
           list ? list->b() : prior.b(), count ? count->b() : prior.b(), out.vectors.b(), out.error.b()},
          p);
  return out;
}

// Self-checking 3x3 packed search at fine levels (L1/L0): clean interior blocks
// with smooth 3x3 priors and verified strict local minima finish in 3x3; hard blocks
// (motion boundaries, dirt/stains, borders, high residual, or descending +-2 neighbors)
// escalate automatically to exact motion_packed_search_4.
Search packed_search_adaptive_3x3(Device& device, const Tensor& current, const Tensor& reference, const Tensor& prior,
                                  const Tensor& penalty, const Tensor& texture, const Tensor& up_error, int scale,
                                  int blend_amount, Tensor& hard_list, const Tensor& hard_count) {
  MotionSearchParams p = search_params(current, penalty, 8);
  require(p.h >= 8 && p.w >= 8, "motion: packed search requires complete 8x8 blocks");
  require(prior.dim(0) == p.gh && prior.dim(1) == p.gw, "motion: prior does not match the 8x8 block grid");
  require(p.ph / 2 <= p.h - 8 && p.pw / 2 <= p.w - 8, "motion: search window too large for the analysis image");
  p.scale = scale, p.blend_amount = blend_amount;
  p.gated = 24;      // max up_error to attempt 3x3
  p.threshold = 16;  // max texture-normalized error to accept
  p.nsx = 1;         // verify +-2 outer neighbors when winner != (0,0)
  p.bpg = 4;         // 3x3 prior smoothness tolerance (4 * units)
  p.tpb = 384;       // max raw best_sad to accept
  Search out;
  out.vectors = empty(device, DType::i16, {p.gh, p.gw, 2});
  out.error = empty(device, DType::u8, {p.gh, p.gw});
  out.texture = texture;
  hard_list = empty(device, DType::i32, {std::max(p.gh * p.gw, 1)});
  device.launch("motion_packed_search_3x3_escalate", grid1(size_t(p.gh) * p.gw), Dim3{64, 1, 1},
                {current.b(), reference.b(), prior.b(), penalty.b(), up_error.b(), texture.b(), out.vectors.b(),
                 out.error.b(), hard_list.b(), hard_count.b()},
                p);
  return out;
}

Search packed_search(Device& device, const Tensor& current, const Tensor& reference, const Tensor& prior,
                     const Tensor& penalty, const Tensor* gate, int scale, int blend_amount) {
  return packed_search(device, current, reference, prior, penalty, packed_texture(device, current), gate, scale,
                       blend_amount);
}

// search_byte_motion. With gate/error_before, blocks whose gate does not exceed
// thresholds[threshold_index] keep the prior vectors and error_before.
Search byte_search(Device& device, const Tensor& current, const Tensor& reference, const Tensor& prior,
                   const Tensor& penalty, int block, int blend_amount, const Tensor* error_before, const Tensor* gate,
                   const Tensor* thresholds, int threshold_index, bool want_texture = true) {
  MotionSearchParams p = search_params(current, penalty, block);
  require(block == 4 || block == 8 || block == 16, "motion: byte search block must be 4, 8 or 16");
  require(p.h >= block && p.w >= block, "motion: byte search requires complete blocks");
  require(prior.dim(0) == p.gh && prior.dim(1) == p.gw, "motion: prior does not match the byte block grid");
  require(p.ph / 2 <= p.h - block && p.pw / 2 <= p.w - block, "motion: search window too large for the analysis image");
  require(p.ph * p.pw <= 1024, "motion: search window too large");
  require(!error_before == !gate, "motion: gated byte search needs both the gate and prior errors");
  p.scale = 1, p.blend_amount = blend_amount, p.gated = gate ? 1 : 0, p.threshold = gate ? threshold_index : -1;
  const int strip = p.pw <= 3 ? 3 : p.pw <= 5 ? 5 : 9;
  strip_layout(p, strip);
  Search out;
  out.vectors = empty(device, DType::i16, {p.gh, p.gw, 2});
  out.error = empty(device, DType::u8, {p.gh, p.gw});
  if (block == 16 && strip == 3 && !want_texture && !gate && p.pw == 3 && p.ph == 3) {
    device.launch("motion_byte_search_16_3_fused", grid1(size_t(p.gh) * p.gw), Dim3{64, 1, 1},
                  {current.b(), reference.b(), prior.b(), penalty.b(), out.vectors.b(), out.error.b()}, p);
    return out;
  }
  // Only the 16-pixel search uses texture (penalty factor); the others compute it on request.
  const bool texture_needed = block == 16 || want_texture;
  out.texture = texture_needed ? byte_texture(device, current, block) : empty(device, DType::u8, {p.gh, p.gw});
  const std::string kernel = "motion_byte_search_" + std::to_string(block) + "_" + std::to_string(strip);
  device.launch(kernel, grid1(size_t(grid_size(p.gh * p.gw, p.bpg)) * p.tpb * p.bpg), Dim3{p.tpb * p.bpg, 1, 1},
                {current.b(), reference.b(), prior.b(), penalty.b(), error_before ? error_before->b() : prior.b(),
                 gate ? gate->b() : prior.b(), thresholds ? thresholds->b() : penalty.b(), out.texture.b(),
                 out.vectors.b(), out.error.b()},
                p);
  return out;
}

// Threads per block, tuned on Apple M5 Pro (HD): small segments let many
// blocks share a work-group, which matters more than intra-block parallelism.
int upsample_tpb(int block, int channels) { return channels == 4 ? 4 : block == 8 ? 2 : 1; }

// upsample_motion_candidates (channels 4) or upsample_byte_motion (channels 1).
// texture: packed only; also returns the level's block texture (fused kernel).
Search upsample(Device& device, const Tensor& current, const Tensor& reference, const Tensor& coarse, int block,
                int channels, int units, int agreement, int early, Tensor* texture = nullptr,
                bool compute_texture = true) {
  const int h = current.dim(0), w = current.dim(1), gh = (h + block - 1) / block, gw = (w + block - 1) / block;
  require(h >= block && w >= block, "motion: upsampling requires complete blocks");
  require(coarse.dim(0) == (h + 2 * block - 1) / (2 * block) && coarse.dim(1) == (w + 2 * block - 1) / (2 * block),
          "motion: coarse vectors must be half the block grid");
  MotionUpsampleParams p{};
  p.h = h, p.w = w, p.gh = gh, p.gw = gw, p.ch = coarse.dim(0), p.cw = coarse.dim(1);
  p.block = block, p.channels = channels, p.units = units, p.agreement = agreement, p.early = early;
  p.tpb = upsample_tpb(block, channels);
  p.bpg = kGroupThreads / p.tpb;
  Search out;
  out.vectors = empty(device, DType::i16, {gh, gw, 2});
  out.error = empty(device, DType::u8, {gh, gw});
  if (texture || channels == 4) {
    require(channels == 4 && block == 8, "motion: fused texture is for packed upsampling");
    if (texture && compute_texture) *texture = empty(device, DType::u8, {gh, gw});
    p.tpb = (texture && compute_texture) ? 4 : 0;
    const Buffer* tex_buf = (texture && compute_texture) ? texture->b() : out.error.b();
    device.launch("motion_upsample_packed", grid1(size_t(grid_size(gh * gw, 32)) * kGroupThreads), kGroup1,
                  {current.b(), reference.b(), coarse.b(), out.vectors.b(), out.error.b(), tex_buf}, p);
    return out;
  }
  require(channels == 1, "motion: packed upsampling requires the fused texture output");
  if ((block == 8 || block == 4) && w % 4 == 0) {
    device.launch(block == 8 ? "motion_upsample_byte_8" : "motion_upsample_byte_4", grid1(size_t(gh) * gw),
                  Dim3{64, 1, 1}, {current.b(), reference.b(), coarse.b(), out.vectors.b(), out.error.b()}, p);
    return out;
  }
  device.launch("motion_upsample", grid1(size_t(grid_size(gh * gw, p.bpg)) * kGroupThreads), kGroup1,
                {current.b(), reference.b(), coarse.b(), out.vectors.b(), out.error.b()}, p);
  return out;
}

// global_motion_mode; with rows/count also the regularization row candidates
// and the retest counter reset.
Tensor global_mode(Device& device, const Tensor& vectors, int qx, int qy, Tensor* rows = nullptr,
                   Tensor* count = nullptr) {
  Tensor out = empty(device, DType::i16, {2});
  MotionGlobalParams p{int(vectors.numel() / 2), qx, qy, 0, 0};
  require(int64_t(p.n) * 5 < (int64_t(1) << 31), "motion: global mode field too large");
  if (rows) {
    const int gh = vectors.dim(0), gw = vectors.dim(1);
    *rows = empty(device, DType::i16, {gh, 2});
    *count = empty(device, DType::i32, {1});
    if (gh > 20) {
      MotionGridParams rp{gh, gw};
      device.launch("motion_row_candidates", grid1(size_t(gh) * 64), Dim3{64, 1, 1}, {vectors.b(), rows->b()}, rp);
      p.gh = 1;  // reset retest_count[0] = 0; p.gw == 0 skips inline row loop
    } else {
      p.gh = gh;
      p.gw = gw;
    }
  }
  device.launch("motion_global_mode", grid1(kGroupThreads), kGroup1,
                {vectors.b(), out.b(), rows ? rows->b() : out.b(), count ? count->b() : out.b()}, p);
  return out;
}

struct Regularized {
  Tensor vectors, retested, selected;
};

// regularize_motion_candidates with dilate_motion_error(error) as the envelope.
// rows/count come from global_mode(prior, ..., &rows, &count).
Regularized regularize(Device& device, const Tensor& current, const Tensor& reference, const Tensor& prior,
                       const Tensor& block_error, const Tensor& global_vector, const Tensor& rows,
                       const Tensor& count, const Tensor& penalty, const Tensor& texture, int scale, float repair_amount,
                       int blend_amount, bool exact_error_bound = true) {
  const int h = current.dim(0), w = current.dim(1), gh = (h + 7) / 8, gw = (w + 7) / 8;
  require(prior.dim(0) == gh && prior.dim(1) == gw, "motion: regularization grid mismatch");
  Regularized out;
  out.selected = empty(device, DType::i16, {gh, gw, 2});
  out.retested = empty(device, DType::u8, {gh, gw});
  out.vectors = empty(device, DType::i16, {gh, gw, 2});
  Tensor list = empty(device, DType::i32, {gh * gw});
  MotionRegularizeParams p{h, w, gh, gw, scale, 40, 20, 2, penalty.dim(0) + penalty.dim(1), repair_amount,
                           exact_error_bound ? 1 : 0, 32};
  device.launch("motion_regularize", grid1(size_t(gh) * gw), Dim3{64, 1, 1},
          {current.b(), reference.b(), prior.b(), block_error.b(), global_vector.b(), rows.b(), texture.b(),
           out.selected.b(), out.retested.b(), out.vectors.b(), list.b(), count.b()},
          p);
  profile_step(device, "  regularize kernel");
  // Retest search of the listed blocks, written in place into out.vectors.
  packed_search(device, current, reference, out.selected, penalty, texture, nullptr, scale, blend_amount, &list, &count,
                &out.vectors, exact_error_bound ? &out.retested : nullptr);
  return out;
}

Tensor filter_error(Device& device, const Tensor& error) {
  Tensor out = empty(device, DType::u8, error.shape);
  MotionGridParams p{error.dim(0), error.dim(1)};
  device.launch("motion_filter_error", grid2(p.gw, p.gh), kGroup2, {error.b(), out.b()}, p);
  return out;
}

// motion_error_mean / supplied noise, then adaptive_motion_thresholds.
void noise_thresholds(Device& device, const Tensor& error, const Tensor* noise_in, Tensor& noise, Tensor& thresholds) {
  noise = empty(device, DType::f32, {});
  thresholds = empty(device, DType::i32, {2});
  MotionNoiseParams p{int(error.numel()), noise_in ? 1 : 0};
  device.launch("motion_noise", grid1(kGroupThreads), kGroup1,
                {error.b(), noise_in ? noise_in->b() : noise.b(), noise.b(), thresholds.b()}, p);
}

struct Config {
  std::vector<std::pair<int, int>> windows;
  std::vector<float> penalties, regularization;
  std::vector<std::pair<int, int>> byte_windows;
  std::vector<float> byte_penalties;
};

Config default_config(int levels) {
  Config c;
  switch (levels) {
    case 4: c.penalties = {154, 82, 10, 10}; break;
    case 5: c.penalties = {154, 106, 58, 10, 10}; break;
    case 6: c.penalties = {154, 118, 82, 46, 10, 10}; break;
    default:
      c.penalties = {154.0f, float(127.19999694824219), float(100.4000015258789), float(73.5999984741211),
                     float(46.80000305175781), 20.0f, 20.0f};
  }
  c.windows.push_back({25, 17});
  for (int i = 0; i < levels - (levels == 7 ? 3 : 2); ++i) c.windows.push_back({13, 9});
  for (int i = 0; i < (levels == 7 ? 2 : 1); ++i) c.windows.push_back({7, 5});
  c.regularization.assign(levels, 8.0f);
  c.regularization[0] = 4.0f;
  if (levels == 7) {
    c.byte_windows = {{3, 3}, {5, 5}};
    c.byte_penalties = {16, 40};
  } else {
    c.byte_windows = {{3, 3}, {9, 9}, {5, 5}};
    c.byte_penalties = {16, 20, 10};
  }
  return c;
}

}  // namespace

PairMotion estimate_pair(Device& device, const Prepared& current, const Prepared& reference, const Tensor& seed,
                         const Tensor* motion_noise) {
  const int levels = int(current.packed.size());
  require(levels >= 4 && levels <= 7 && int(reference.packed.size()) == levels,
          "motion: the pair search requires four to seven pyramid levels");
  require(current.half_luma.shape == reference.half_luma.shape, "motion: analysis dimensions must agree");
  require(seed.dtype == DType::i16, "motion: seed must be int16");
  const Config config = default_config(levels);
  PairMotion out;
  Tensor flow = seed;
  for (int index = 0; index < levels; ++index) {
    const int level = levels - 1 - index;
    const Tensor& a = current.packed[level];
    const Tensor& b = reference.packed[level];
    require(a.shape == b.shape, "motion: analysis dimensions must agree");
    const int scale = 1 << level;
    const std::string tag = "L" + std::to_string(level) + " ";
    profile_step(device, "start");
    Tensor texture, up_err;
    if (index) {
      Search up = upsample(device, a, b, flow, 8, 4, 2 * scale, 16, 40, &texture);
      flow = std::move(up.vectors);
      up_err = std::move(up.error);
    } else {
      texture = packed_texture(device, a);
    }
    profile_step(device, tag + "upsample");
    Tensor table = penalty_table(device, config.windows[index].first, config.windows[index].second,
                                 config.penalties[index]);
    const bool use_adaptive = index > 0 && level <= 1 && table.dim(0) >= 5 && table.dim(1) >= 5;
    Search search;
    if (use_adaptive) {
      Tensor hard_list;
      Tensor hard_count = zeros(device, DType::i32, {1});
      search = packed_search_adaptive_3x3(device, a, b, flow, table, texture, up_err, scale, 4, hard_list, hard_count);
      packed_search(device, a, b, flow, table, texture, nullptr, scale, 4, &hard_list, &hard_count, &search.vectors,
                    &up_err, &search.error);
    } else {
      search = packed_search(device, a, b, flow, table, texture, nullptr, scale, 4, nullptr, nullptr, nullptr,
                             index ? &up_err : nullptr);
    }
    profile_step(device, tag + "search");
    Tensor rows, count;
    Tensor global_vector = global_mode(device, search.vectors, 2 * scale, 2 * scale, &rows, &count);
    profile_step(device, tag + "global");
    Regularized regular = regularize(device, a, b, search.vectors, search.error, global_vector, rows, count, table,
                                     texture, scale, config.regularization[index], 4);
    profile_step(device, tag + "regularize+retest");
    if (index == 2) out.history = regular.vectors;
    if (index == 3 && levels != 4) out.scene_error = search.error;
    if (index < levels - 1) out.levels.push_back(regular.vectors);
    flow = regular.vectors;
  }
  const Tensor& a = current.half_luma;
  const Tensor& b = reference.half_luma;
  const int byte_count = levels == 7 ? 2 : 3;
  const int blocks[3] = {16, 8, 4};
  Tensor thresholds;
  for (int index = 0; index < byte_count; ++index) {
    const int block = blocks[index];
    Tensor table = penalty_table(device, config.byte_windows[index].first, config.byte_windows[index].second,
                                 config.byte_penalties[index]);
    Search search;
    if (index == 0) {
      search = byte_search(device, a, b, flow, table, block, 4, nullptr, nullptr, nullptr, -1, false);
      profile_step(device, "B16 search");
      noise_thresholds(device, search.error, motion_noise, out.motion_noise, thresholds);
      profile_step(device, "noise");
      if (levels == 4) out.scene_error = search.error;
    } else {
      const std::string tag = "B" + std::to_string(block) + " ";
      Search up = upsample(device, a, b, flow, block, 1, 1, 8, 52);
      profile_step(device, tag + "upsample");
      if ((a.dim(1) & 3) == 0 && ((block == 8 && ((table.dim(0) == 9 && table.dim(1) == 9) ||
                                                  (table.dim(0) == 5 && table.dim(1) == 5))) ||
                                  (block == 4 && table.dim(0) == 5 && table.dim(1) == 5))) {
        MotionSearchParams p = search_params(a, table, block);
        p.scale = 1, p.blend_amount = 4, p.gated = 2, p.threshold = index - 1;
        search.vectors = empty(device, DType::i16, {p.gh, p.gw, 2});
        search.error = empty(device, DType::u8, {p.gh, p.gw});
        Tensor active_list = empty(device, DType::i32, {std::max(p.gh * p.gw, 1)});
        Tensor active_count = zeros(device, DType::i32, {1});
        MotionFilterCompactParams fp{p.gh, p.gw, index - 1};
        device.launch("motion_filter_compact", grid2(p.gw, p.gh), kGroup2,
                      {up.error.b(), up.vectors.b(), thresholds.b(), search.vectors.b(), search.error.b(),
                       active_list.b(), active_count.b()},
                      fp);
        if (block == 4) {
          const int full_groups = grid_size(p.gh * p.gw, 64);
          const int groups = std::min(full_groups, 512);
          p.block = groups * 64;
          device.launch("motion_byte_search_4_5_list", grid1(size_t(groups) * 64), Dim3{64, 1, 1},
                        {a.b(), b.b(), up.vectors.b(), table.b(), active_list.b(), active_count.b(),
                         search.vectors.b(), search.error.b()},
                        p);
        } else {
          const int strip = table.dim(0) == 9 ? 9 : 5;
          strip_layout(p, strip);
          const int full_groups = grid_size(p.gh * p.gw, p.bpg);
          const int groups = std::min(full_groups, 512);
          p.block = groups;
          device.launch(strip == 9 ? "motion_byte_search_8_9_list" : "motion_byte_search_8_5_list",
                        grid1(size_t(groups) * p.tpb * p.bpg), Dim3{p.tpb * p.bpg, 1, 1},
                        {a.b(), b.b(), up.vectors.b(), table.b(), active_list.b(), active_count.b(),
                         search.vectors.b(), search.error.b()},
                        p);
        }
      } else {
        Tensor gate = filter_error(device, up.error);
        search = byte_search(device, a, b, up.vectors, table, block, 4, &up.error, &gate, &thresholds, index - 1, false);
      }
      profile_step(device, tag + "search");
    }
    out.levels.push_back(search.vectors);
    flow = search.vectors;
  }
  out.vectors = flow;
  return out;
}

std::vector<PairMotion> estimate_pairs_batch(Device& device, const Prepared& current,
                                             const std::vector<const Prepared*>& references,
                                             const std::vector<Tensor>& seeds,
                                             const std::vector<int>& noise_source) {
  const size_t n = references.size();
  require(seeds.size() == n && noise_source.size() == n, "motion: batch argument count mismatch");
  if (n == 0) return {};
  if (n == 1) return {estimate_pair(device, current, *references[0], seeds[0], nullptr)};
  const int levels = int(current.packed.size());
  require(levels >= 4 && levels <= 7, "motion: the pair search requires four to seven pyramid levels");
  for (size_t i = 0; i < n; ++i) {
    require(int(references[i]->packed.size()) == levels,
            "motion: the pair search requires four to seven pyramid levels");
    require(current.half_luma.shape == references[i]->half_luma.shape, "motion: analysis dimensions must agree");
    require(seeds[i].dtype == DType::i16, "motion: seed must be int16");
  }
  const Config config = default_config(levels);
  const int byte_count = levels == 7 ? 2 : 3;
  // Pre-fetch cached penalty tables outside the concurrent scope so first-use uploads never break encoding.
  std::vector<Tensor> packed_tables(levels), byte_tables(byte_count);
  for (int index = 0; index < levels; ++index)
    packed_tables[index] =
        penalty_table(device, config.windows[index].first, config.windows[index].second, config.penalties[index]);
  for (int index = 0; index < byte_count; ++index)
    byte_tables[index] = penalty_table(device, config.byte_windows[index].first, config.byte_windows[index].second,
                                       config.byte_penalties[index]);

  std::vector<PairMotion> outs(n);
  std::vector<Tensor> flows = seeds;
  device.begin_concurrent();
  for (int index = 0; index < levels; ++index) {
    const int level = levels - 1 - index;
    const Tensor& a = current.packed[level];
    for (size_t i = 0; i < n; ++i)
      require(a.shape == references[i]->packed[level].shape, "motion: analysis dimensions must agree");
    const int scale = 1 << level;
    const bool use_adaptive = index > 0 && level <= 1 && packed_tables[index].dim(0) >= 5 &&
                              packed_tables[index].dim(1) >= 5;
    Tensor shared_tex;
    std::vector<Tensor> up_errs(n);
    std::vector<Tensor> hard_counts(n);
    if (index) {
      for (size_t i = 0; i < n; ++i) {
        Search up = upsample(device, a, references[i]->packed[level], flows[i], 8, 4, 2 * scale, 16, 40,
                             i == 0 ? &shared_tex : nullptr, i == 0);
        flows[i] = std::move(up.vectors);
        up_errs[i] = std::move(up.error);
        if (use_adaptive) hard_counts[i] = zeros(device, DType::i32, {1});
      }
    } else {
      shared_tex = packed_texture(device, a);
    }
    device.barrier();

    std::vector<Search> searches(n);
    if (use_adaptive) {
      std::vector<Tensor> hard_lists(n);
      for (size_t i = 0; i < n; ++i) {
        searches[i] = packed_search_adaptive_3x3(device, a, references[i]->packed[level], flows[i],
                                                 packed_tables[index], shared_tex, up_errs[i], scale, 4,
                                                 hard_lists[i], hard_counts[i]);
      }
      device.barrier();
      for (size_t i = 0; i < n; ++i) {
        packed_search(device, a, references[i]->packed[level], flows[i], packed_tables[index], shared_tex, nullptr,
                      scale, 4, &hard_lists[i], &hard_counts[i], &searches[i].vectors, &up_errs[i],
                      &searches[i].error);
      }
      device.barrier();
    } else {
      for (size_t i = 0; i < n; ++i) {
        searches[i] = packed_search(device, a, references[i]->packed[level], flows[i], packed_tables[index], shared_tex,
                                    nullptr, scale, 4, nullptr, nullptr, nullptr, index ? &up_errs[i] : nullptr);
      }
      device.barrier();
    }

    std::vector<Tensor> rows(n), counts(n), globals(n);
    for (size_t i = 0; i < n; ++i)
      globals[i] = global_mode(device, searches[i].vectors, 2 * scale, 2 * scale, &rows[i], &counts[i]);
    device.barrier();

    const int h = a.dim(0), w = a.dim(1), gh = (h + 7) / 8, gw = (w + 7) / 8;
    MotionRegularizeParams rp{h,
                              w,
                              gh,
                              gw,
                              scale,
                              40,
                              20,
                              2,
                              int(packed_tables[index].dim(0) + packed_tables[index].dim(1)),
                              config.regularization[index],
                              1,
                              32};
    std::vector<Tensor> reg_sel(n), reg_ret(n), reg_vec(n), reg_list(n);
    for (size_t i = 0; i < n; ++i) {
      reg_sel[i] = empty(device, DType::i16, {gh, gw, 2});
      reg_ret[i] = empty(device, DType::u8, {gh, gw});
      reg_vec[i] = empty(device, DType::i16, {gh, gw, 2});
      reg_list[i] = empty(device, DType::i32, {gh * gw});
      device.launch("motion_regularize", grid1(size_t(gh) * gw), Dim3{64, 1, 1},
                    {a.b(), references[i]->packed[level].b(), searches[i].vectors.b(), searches[i].error.b(),
                     globals[i].b(), rows[i].b(), shared_tex.b(), reg_sel[i].b(), reg_ret[i].b(), reg_vec[i].b(),
                     reg_list[i].b(), counts[i].b()},
                    rp);
    }
    device.barrier();

    for (size_t i = 0; i < n; ++i) {
      packed_search(device, a, references[i]->packed[level], reg_sel[i], packed_tables[index], shared_tex, nullptr,
                    scale, 4, &reg_list[i], &counts[i], &reg_vec[i], &reg_ret[i]);
    }
    device.barrier();

    for (size_t i = 0; i < n; ++i) {
      if (index == 2) outs[i].history = reg_vec[i];
      if (index == 3 && levels != 4) outs[i].scene_error = searches[i].error;
      if (index < levels - 1) outs[i].levels.push_back(reg_vec[i]);
      flows[i] = reg_vec[i];
    }
  }

  const Tensor& a = current.half_luma;
  const int blocks[3] = {16, 8, 4};
  std::vector<Tensor> thresholds(n);
  for (int index = 0; index < byte_count; ++index) {
    const int block = blocks[index];
    const Tensor& table = byte_tables[index];
    std::vector<Search> searches(n);
    if (index == 0) {
      for (size_t i = 0; i < n; ++i)
        searches[i] = byte_search(device, a, references[i]->half_luma, flows[i], table, block, 4, nullptr, nullptr,
                                  nullptr, -1, false);
      device.barrier();
      bool has_dependent = false;
      for (size_t i = 0; i < n; ++i) {
        if (noise_source[i] < 0) {
          noise_thresholds(device, searches[i].error, nullptr, outs[i].motion_noise, thresholds[i]);
        } else {
          has_dependent = true;
        }
        if (levels == 4) outs[i].scene_error = searches[i].error;
      }
      if (has_dependent) {
        device.barrier();
        for (size_t i = 0; i < n; ++i) {
          if (noise_source[i] >= 0) {
            noise_thresholds(device, searches[i].error, &outs[noise_source[i]].motion_noise, outs[i].motion_noise,
                             thresholds[i]);
          }
        }
      }
      device.barrier();
    } else {
      const bool use_list = (a.dim(1) & 3) == 0 && ((block == 8 && ((table.dim(0) == 9 && table.dim(1) == 9) ||
                                                                     (table.dim(0) == 5 && table.dim(1) == 5))) ||
                                                    (block == 4 && table.dim(0) == 5 && table.dim(1) == 5));
      std::vector<Search> ups(n);
      std::vector<Tensor> active_lists(n), active_counts(n);
      MotionSearchParams p = search_params(a, table, block);
      for (size_t i = 0; i < n; ++i) {
        ups[i] = upsample(device, a, references[i]->half_luma, flows[i], block, 1, 1, 8, 52);
        if (use_list) active_counts[i] = zeros(device, DType::i32, {1});
      }
      device.barrier();

      if (use_list) {
        p.scale = 1, p.blend_amount = 4, p.gated = 2, p.threshold = index - 1;
        MotionFilterCompactParams fp{p.gh, p.gw, index - 1};
        for (size_t i = 0; i < n; ++i) {
          searches[i].vectors = empty(device, DType::i16, {p.gh, p.gw, 2});
          searches[i].error = empty(device, DType::u8, {p.gh, p.gw});
          active_lists[i] = empty(device, DType::i32, {std::max(p.gh * p.gw, 1)});
          device.launch("motion_filter_compact", grid2(p.gw, p.gh), kGroup2,
                        {ups[i].error.b(), ups[i].vectors.b(), thresholds[i].b(), searches[i].vectors.b(),
                         searches[i].error.b(), active_lists[i].b(), active_counts[i].b()},
                        fp);
        }
        device.barrier();
        if (block == 4) {
          const int full_groups = grid_size(p.gh * p.gw, 64);
          const int groups = std::min(full_groups, 512);
          p.block = groups * 64;
          for (size_t i = 0; i < n; ++i) {
            device.launch("motion_byte_search_4_5_list", grid1(size_t(groups) * 64), Dim3{64, 1, 1},
                          {a.b(), references[i]->half_luma.b(), ups[i].vectors.b(), table.b(), active_lists[i].b(),
                           active_counts[i].b(), searches[i].vectors.b(), searches[i].error.b()},
                          p);
          }
        } else {
          const int strip = table.dim(0) == 9 ? 9 : 5;
          strip_layout(p, strip);
          const int full_groups = grid_size(p.gh * p.gw, p.bpg);
          const int groups = std::min(full_groups, 512);
          p.block = groups;
          const char* kname = strip == 9 ? "motion_byte_search_8_9_list" : "motion_byte_search_8_5_list";
          for (size_t i = 0; i < n; ++i) {
            device.launch(kname,
                          grid1(size_t(groups) * p.tpb * p.bpg), Dim3{p.tpb * p.bpg, 1, 1},
                          {a.b(), references[i]->half_luma.b(), ups[i].vectors.b(), table.b(), active_lists[i].b(),
                           active_counts[i].b(), searches[i].vectors.b(), searches[i].error.b()},
                          p);
          }
        }
        device.barrier();
      } else {
        std::vector<Tensor> gates(n);
        for (size_t i = 0; i < n; ++i) gates[i] = filter_error(device, ups[i].error);
        device.barrier();
        for (size_t i = 0; i < n; ++i) {
          searches[i] = byte_search(device, a, references[i]->half_luma, ups[i].vectors, table, block, 4, &ups[i].error,
                                    &gates[i], &thresholds[i], index - 1, false);
        }
        device.barrier();
      }
    }
    for (size_t i = 0; i < n; ++i) {
      outs[i].levels.push_back(searches[i].vectors);
      flows[i] = searches[i].vectors;
    }
  }
  device.end_concurrent();
  for (size_t i = 0; i < n; ++i) outs[i].vectors = flows[i];
  return outs;
}

Tensor reduce_motion_vectors(Device& device, const Tensor& source) {
  require(source.shape.size() == 3 && source.dim(2) == 2 && source.dtype == DType::i16 && source.numel(),
          "reduce_motion_vectors: expected a nonempty HxWx2 int16 field");
  MotionReduceParams p{source.dim(0), source.dim(1), (source.dim(0) + 3) / 4, (source.dim(1) + 3) / 4};
  Tensor out = empty(device, DType::i16, {p.oh, p.ow, 2});
  device.launch("motion_reduce_vectors", grid2(p.ow, p.oh), kGroup2, {source.b(), out.b()}, p);
  return out;
}

Tensor error_mean(Device& device, const Tensor& error) {
  require(error.dtype == DType::u8 && error.numel(), "error_mean: expected a nonempty byte plane");
  Tensor out = empty(device, DType::f32, {});
  SizeParams p{int(error.numel())};
  device.launch("motion_error_mean", grid1(kGroupThreads), kGroup1, {error.b(), out.b()}, p);
  return out;
}

namespace {

// ---- Development stages ----

const Tensor* optional(const std::vector<Tensor>& in, size_t i) {
  return i < in.size() && in[i].numel() ? &in[i] : nullptr;
}

// in: current, reference (H,W,4) u8, prior i16, penalty i32, [gate u8]. s: scale, blend_amount.
std::vector<Tensor> debug_coarse(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Search r = packed_search(device, in.at(0), in.at(1), in.at(2), in.at(3), optional(in, 4), int(s.at(0)), int(s.at(1)));
  return {r.vectors, r.error, r.texture};
}

// in: current, reference, coarse. s: block, channels, units, agreement, early.
std::vector<Tensor> debug_upsample(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Tensor texture;
  const bool packed = int(s.at(1)) == 4 && int(s.at(0)) == 8;
  Search r = upsample(device, in.at(0), in.at(1), in.at(2), int(s.at(0)), int(s.at(1)), int(s.at(2)), int(s.at(3)),
                      int(s.at(4)), packed ? &texture : nullptr);
  if (packed) return {r.vectors, r.error, texture};
  return {r.vectors, r.error};
}

std::vector<Tensor> debug_global(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  return {global_mode(device, in.at(0), int(s.at(0)), int(s.at(1)))};
}

// in: current, reference, prior, raw block error, global, penalty. s: scale, repair_amount, blend_amount.
std::vector<Tensor> debug_regularize(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Tensor rows, count;
  global_mode(device, in.at(2), 2, 2, &rows, &count);
  Regularized r = regularize(device, in.at(0), in.at(1), in.at(2), in.at(3), in.at(4), rows, count, in.at(5),
                             packed_texture(device, in.at(0)), int(s.at(0)), float(s.at(1)), int(s.at(2)), false);
  return {r.vectors, r.retested, r.selected};
}

std::vector<Tensor> debug_penalty(Device& device, const std::vector<Tensor>&, const std::vector<double>& s) {
  return {penalty_table(device, int(s.at(0)), int(s.at(1)), float(s.at(2)), s.at(3))};
}

// in: current, reference, prior, penalty, [error_before, gate, thresholds i32[2]]. s: block, blend_amount, index.
std::vector<Tensor> debug_byte(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  const Tensor* gate = optional(in, 5);
  Search r = byte_search(device, in.at(0), in.at(1), in.at(2), in.at(3), int(s.at(0)), int(s.at(1)), optional(in, 4),
                         gate, optional(in, 6), gate ? int(s.at(2)) : -1);
  return {r.vectors, r.error, r.texture};
}

std::vector<Tensor> debug_filter(Device& device, const std::vector<Tensor>& in, const std::vector<double>&) {
  return {filter_error(device, in.at(0))};
}

// in: error u8, [noise f32 {}]. out: noise, thresholds (2,) i32.
std::vector<Tensor> debug_noise(Device& device, const std::vector<Tensor>& in, const std::vector<double>&) {
  Tensor noise, thresholds;
  noise_thresholds(device, in.at(0), optional(in, 1), noise, thresholds);
  return {noise, thresholds};
}

std::vector<Tensor> debug_reduce(Device& device, const std::vector<Tensor>& in, const std::vector<double>&) {
  return {reduce_motion_vectors(device, in.at(0))};
}

std::vector<Tensor> debug_error_mean(Device& device, const std::vector<Tensor>& in, const std::vector<double>&) {
  return {error_mean(device, in.at(0))};
}

// in: current half luma, reference half luma, seed, noise (empty for none),
// current packed levels..., reference packed levels... s: levels.
void pair_inputs(const std::vector<Tensor>& in, const std::vector<double>& s, Prepared& cur, Prepared& ref,
                 const Tensor*& noise) {
  const int levels = int(s.at(0));
  require(int(in.size()) == 4 + 2 * levels, "motion_estimate_pair: wrong number of inputs");
  cur.half_luma = in[0];
  ref.half_luma = in[1];
  noise = optional(in, 3);
  for (int i = 0; i < levels; ++i) {
    cur.packed.push_back(in[4 + i]);
    ref.packed.push_back(in[4 + levels + i]);
  }
}

// out: vectors, history, scene_error, motion_noise, levels...
std::vector<Tensor> debug_pair(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Prepared cur, ref;
  const Tensor* noise;
  pair_inputs(in, s, cur, ref, noise);
  PairMotion m = estimate_pair(device, cur, ref, in[2], noise);
  std::vector<Tensor> out{m.vectors, m.history, m.scene_error, m.motion_noise};
  for (auto& t : m.levels) out.push_back(t);
  return out;
}

// Same inputs plus s[1] = iterations. Returns per-iteration milliseconds of
// queued GPU work (inputs already resident; each iteration synchronizes).
std::vector<Tensor> debug_pair_time(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Prepared cur, ref;
  const Tensor* noise;
  pair_inputs(in, s, cur, ref, noise);
  const int iterations = int(s.at(1));
  device.synchronize();
  std::vector<float> times;
  for (int i = 0; i < iterations; ++i) {
    const auto start = std::chrono::steady_clock::now();
    PairMotion m = estimate_pair(device, cur, ref, in[2], noise);
    device.synchronize();
    const auto end = std::chrono::steady_clock::now();
    times.push_back(float(std::chrono::duration<double, std::milli>(end - start).count()));
  }
  return {upload(device, DType::f32, {int64_t(times.size())}, times.data())};
}

// Same inputs as motion_estimate_pair plus s[1] = iterations. Prints the
// fastest per-step time over the iterations to stderr; returns the step times
// of the fastest iteration (ms).
std::vector<Tensor> debug_profile(Device& device, const std::vector<Tensor>& in, const std::vector<double>& s) {
  Prepared cur, ref;
  const Tensor* noise;
  pair_inputs(in, s, cur, ref, noise);
  std::vector<std::pair<std::string, double>> best;
  for (int i = 0; i < int(s.at(1)); ++i) {
    std::vector<std::pair<std::string, double>> steps;
    device.synchronize();
    g_profile = &steps;
    g_profile_start = std::chrono::steady_clock::now();
    estimate_pair(device, cur, ref, in[2], noise);
    g_profile = nullptr;
    if (best.empty()) best = steps;
    for (size_t k = 0; k < steps.size() && k < best.size(); ++k) best[k].second = std::min(best[k].second, steps[k].second);
  }
  std::vector<float> times;
  for (auto& step : best) {
    if (step.first != "start") std::fprintf(stderr, "%-24s %8.3f ms\n", step.first.c_str(), step.second);
    times.push_back(float(step.second));
  }
  return {upload(device, DType::f32, {int64_t(times.size())}, times.data())};
}

ADR_STAGE("motion_profile", debug_profile);
ADR_STAGE("motion_coarse_search", debug_coarse);
ADR_STAGE("motion_upsample", debug_upsample);
ADR_STAGE("motion_global_mode", debug_global);
ADR_STAGE("motion_regularize", debug_regularize);
ADR_STAGE("motion_penalty_table", debug_penalty);
ADR_STAGE("motion_search_byte", debug_byte);
ADR_STAGE("motion_filter_error", debug_filter);
ADR_STAGE("motion_noise", debug_noise);
ADR_STAGE("motion_reduce_vectors", debug_reduce);
ADR_STAGE("motion_error_mean", debug_error_mean);
ADR_STAGE("motion_estimate_pair", debug_pair);
ADR_STAGE("motion_estimate_pair_time", debug_pair_time);

}  // namespace
}  // namespace adr
