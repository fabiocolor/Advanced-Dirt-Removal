// Detail guard (Controls::detail_guard, off by default): after repair, checks every repaired spot
// against the frames before and after and gives back the source where the evidence says the cleaning
// removed real picture detail rather than dirt.
//
// Stage B (high-frequency temporal check): a spot is given back when cleaning kept little of its
//   high-frequency energy (cleaned/source >= 0.60), the cleaned spot matches the aligned neighbours no
//   better than the source (cs >= 0.80), and its correlation with them is no higher than the source's.
//   It is kept repaired when:
//   - the source has under 0.40x the high-frequency level of the unrepaired ring around it (no detail
//     to protect; e.g. the halo of a half-cleaned speck);
//   - 45% or more of the removed signal is colour off the grey axis (dye-layer stains);
//   - the spot differs from the aligned neighbours at least 1.5x more than its ring does, and has under
//     1.5x the ring's high-frequency level (a contained single-frame defect).
// Stage B+ (moving features): a constant-velocity DoG(2,16) track through t-1/t+1 that the source
//   follows (NCC >= 0.78) and the cleaned frame breaks (by >= 0.35).
// Given-back spots are blended to the source through a feathered mask. Host code, so every backend
// produces the same frames.
#include "stages/detail_guard.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#include "kernels/params_detail_guard.h"
#include "stages/stages.h"

namespace adr {

namespace {

inline float linear_to_cineon_unit(float v) {
  static const double offset = std::pow(10.0, (95.0 - 685.0) * 0.002 / 0.6);
  static const double gain = 1.0 / (1.0 - offset);
  const double lv = (685.0 + std::log10(std::max((double(v) + gain - 1.0) / gain, 1e-10)) * 0.6 / 0.002) / 1023.0;
  return float(std::clamp(lv, 0.0, 1.0));
}

inline void parallel_for(int n, const std::function<void(int, int)>& fn, int min_per_thread = 1) {
  if (n <= 0) return;
  const int hw = std::max(1, int(std::thread::hardware_concurrency()));
  const int threads = std::min(hw, std::max(1, n / std::max(1, min_per_thread)));
  if (threads <= 1) {
    fn(0, n);
    return;
  }
  std::vector<std::thread> pool;
  pool.reserve(threads - 1);
  const int chunk = (n + threads - 1) / threads;
  for (int t = 1; t < threads; ++t) {
    const int a = t * chunk;
    const int b = std::min(n, a + chunk);
    if (a < b) pool.emplace_back(fn, a, b);
  }
  fn(0, std::min(n, chunk));
  for (auto& th : pool) th.join();
}

// Fast 1D replicate-padded box blur (O(1) per sample) on 3-channel interleaved float ROI.
void box_blur_h_rgb(const float* src, float* dst, int h, int w, int r) {
  const float inv = 1.0f / float(2 * r + 1);
  for (int y = 0; y < h; ++y) {
    const float* srow = src + size_t(y) * w * 3;
    float* drow = dst + size_t(y) * w * 3;
    float s0 = srow[0] * (r + 1), s1 = srow[1] * (r + 1), s2 = srow[2] * (r + 1);
    for (int i = 1; i <= r; ++i) {
      const int ix = std::min(i, w - 1) * 3;
      s0 += srow[ix];
      s1 += srow[ix + 1];
      s2 += srow[ix + 2];
    }
    for (int x = 0; x < w; ++x) {
      drow[x * 3] = s0 * inv;
      drow[x * 3 + 1] = s1 * inv;
      drow[x * 3 + 2] = s2 * inv;
      const int add_x = std::min(x + r + 1, w - 1) * 3;
      const int sub_x = std::max(x - r, 0) * 3;
      s0 += srow[add_x] - srow[sub_x];
      s1 += srow[add_x + 1] - srow[sub_x + 1];
      s2 += srow[add_x + 2] - srow[sub_x + 2];
    }
  }
}

void box_blur_v_rgb(const float* src, float* dst, int h, int w, int r) {
  const float inv = 1.0f / float(2 * r + 1);
  const int stride = w * 3;
  std::vector<float> acc(stride);
  for (int c = 0; c < stride; ++c) acc[c] = src[c] * float(r + 1);
  for (int j = 1; j <= r; ++j) {
    const float* row = src + size_t(std::min(j, h - 1)) * stride;
    for (int c = 0; c < stride; ++c) acc[c] += row[c];
  }
  for (int y = 0; y < h; ++y) {
    float* drow = dst + size_t(y) * stride;
    for (int c = 0; c < stride; ++c) drow[c] = acc[c] * inv;
    const float* arow = src + size_t(std::min(y + r + 1, h - 1)) * stride;
    const float* srow = src + size_t(std::max(y - r, 0)) * stride;
    for (int c = 0; c < stride; ++c) acc[c] += arow[c] - srow[c];
  }
}

// 3-pass box blur approximating Gaussian with standard deviation `sigma` (Kovesi boxesForGauss).
void gauss_blur_rgb_roi(const float* src, float* dst, float* tmp, int h, int w, float sigma) {
  const float w_ideal = std::sqrt((12.0f * sigma * sigma / 3.0f) + 1.0f);
  int wl = int(std::floor(w_ideal));
  if (wl % 2 == 0) --wl;
  wl = std::max(1, wl);
  const int wu = wl + 2;
  const float m_ideal = (12.0f * sigma * sigma - 3.0f * wl * wl - 12.0f * wl - 9.0f) / (-4.0f * wl - 4.0f);
  const int m = std::clamp(int(std::round(m_ideal)), 0, 3);
  const float* in = src;
  for (int pass = 0; pass < 3; ++pass) {
    const int rad = ((pass < m) ? wl : wu) / 2;
    if (rad <= 0) {
      if (in != dst) std::memcpy(dst, in, size_t(h) * w * 3 * sizeof(float));
    } else {
      box_blur_h_rgb(in, tmp, h, w, rad);
      box_blur_v_rgb(tmp, dst, h, w, rad);
    }
    in = dst;
  }
}

void extract_roi_u8(const uint8_t* full, int ux0, int uy0, int uw, int uh, int rx0, int ry0, int rw, int rh,
                    std::vector<uint8_t>& out) {
  out.resize(size_t(rh) * rw);
  for (int y = 0; y < rh; ++y) {
    const int sy = std::clamp(ry0 + y - uy0, 0, uh - 1);
    const uint8_t* srow = full + size_t(sy) * uw;
    uint8_t* drow = out.data() + size_t(y) * rw;
    for (int x = 0; x < rw; ++x) {
      const int sx = std::clamp(rx0 + x - ux0, 0, uw - 1);
      drow[x] = srow[sx];
    }
  }
}

void extract_roi_sub(const float* full, int ux0, int uy0, int uw, int uh, int rx0, int ry0, int rw, int rh,
                     std::vector<float>& out) {
  out.resize(size_t(rh) * rw * 3);
  for (int y = 0; y < rh; ++y) {
    const int sy = std::clamp(ry0 + y - uy0, 0, uh - 1);
    const float* srow = full + size_t(sy) * uw * 3;
    float* drow = out.data() + size_t(y) * rw * 3;
    for (int x = 0; x < rw; ++x) {
      const int sx = std::clamp(rx0 + x - ux0, 0, uw - 1) * 3;
      drow[x * 3] = srow[sx];
      drow[x * 3 + 1] = srow[sx + 1];
      drow[x * 3 + 2] = srow[sx + 2];
    }
  }
}

// Compute H = img - Gauss(img, sigma) on an ROI.
void compute_hf_roi(const float* roi, int rw, int rh, float sigma, std::vector<float>& hf_out,
                    std::vector<float>& tmp) {
  const size_t n = size_t(rw) * rh * 3;
  hf_out.resize(n);
  tmp.resize(n);
  gauss_blur_rgb_roi(roi, hf_out.data(), tmp.data(), rh, rw, sigma);
  for (size_t i = 0; i < n; ++i) hf_out[i] = roi[i] - hf_out[i];
}

// Compute DoG = Gauss(img, 2.0) - Gauss(img, 16.0) on an ROI.
void compute_dog_roi(const float* roi, int rw, int rh, std::vector<float>& dog_out,
                     std::vector<float>& b2, std::vector<float>& tmp) {
  const size_t n = size_t(rw) * rh * 3;
  dog_out.resize(n);
  b2.resize(n);
  tmp.resize(n);
  gauss_blur_rgb_roi(roi, dog_out.data(), tmp.data(), rh, rw, 2.0f);
  gauss_blur_rgb_roi(roi, b2.data(), tmp.data(), rh, rw, 16.0f);
  for (size_t i = 0; i < n; ++i) dog_out[i] -= b2[i];
}

struct Comp {
  int x0 = 1e9, y0 = 1e9, x1 = -1, y1 = -1;
  int area = 0;
  float max_d = 0.f;
  std::vector<int> pixels;  // global y*w + x
};

// 3-stage coarse-to-fine rim alignment (step 4 -> step 2 -> step 1) in ROI coordinates.
std::pair<int, int> align_rim_roi(const float* H_src, const float* H_ref, const std::vector<int>& rx,
                                  const std::vector<int>& ry, int rw, int rh, int max_shift) {
  const int n = int(rx.size());
  if (n < 4) return {0, 0};
  std::vector<float> sr(size_t(n) * 3);
  for (int i = 0; i < n; ++i) {
    const int idx = (ry[i] * rw + rx[i]) * 3;
    sr[i * 3] = H_src[idx];
    sr[i * 3 + 1] = H_src[idx + 1];
    sr[i * 3 + 2] = H_src[idx + 2];
  }
  auto eval = [&](int dx, int dy) -> float {
    double acc = 0.0;
    for (int i = 0; i < n; ++i) {
      const int xx = std::clamp(rx[i] + dx, 0, rw - 1);
      const int yy = std::clamp(ry[i] + dy, 0, rh - 1);
      const int idx = (yy * rw + xx) * 3;
      const float d0 = sr[i * 3] - H_ref[idx];
      const float d1 = sr[i * 3 + 1] - H_ref[idx + 1];
      const float d2 = sr[i * 3 + 2] - H_ref[idx + 2];
      acc += double(d0 * d0 + d1 * d1 + d2 * d2);
    }
    return float(acc / double(n * 3));
  };

  struct Cand {
    float err;
    int dx, dy;
  };
  std::vector<Cand> top;
  for (int dy = -max_shift; dy <= max_shift; dy += 4)
    for (int dx = -max_shift; dx <= max_shift; dx += 4) top.push_back({eval(dx, dy), dx, dy});
  std::partial_sort(top.begin(), top.begin() + std::min<size_t>(2, top.size()), top.end(),
                    [](const Cand& a, const Cand& b) { return a.err < b.err; });

  std::vector<Cand> seeds;
  for (size_t i = 0; i < std::min<size_t>(2, top.size()); ++i) seeds.push_back(top[i]);
  seeds.push_back({0.f, 0, 0});

  Cand best{1e30f, 0, 0};
  for (const auto& s : seeds) {
    for (int dy : {s.dy - 2, s.dy, s.dy + 2}) {
      if (dy < -max_shift || dy > max_shift) continue;
      for (int dx : {s.dx - 2, s.dx, s.dx + 2}) {
        if (dx < -max_shift || dx > max_shift) continue;
        const float e = eval(dx, dy);
        if (e < best.err) best = {e, dx, dy};
      }
    }
  }
  const int bx = best.dx, by = best.dy;
  for (int dy : {by - 1, by, by + 1}) {
    if (dy < -max_shift || dy > max_shift) continue;
    for (int dx : {bx - 1, bx, bx + 1}) {
      if (dx < -max_shift || dx > max_shift) continue;
      const float e = eval(dx, dy);
      if (e < best.err) best = {e, dx, dy};
    }
  }
  return {best.dx, best.dy};
}

inline float sample_ncc(const std::vector<float>& a0, double an, const float* B, const std::vector<int>& mx,
                        const std::vector<int>& my, int dx, int dy, int rw, int rh) {
  const int n = int(mx.size());
  const int m = n * 3;
  double mean_b = 0.0;
  for (int i = 0; i < n; ++i) {
    const int idx = (std::clamp(my[i] + dy, 0, rh - 1) * rw + std::clamp(mx[i] + dx, 0, rw - 1)) * 3;
    mean_b += double(B[idx]) + double(B[idx + 1]) + double(B[idx + 2]);
  }
  mean_b /= double(m);
  double dot = 0.0, bn2 = 0.0;
  for (int i = 0; i < n; ++i) {
    const int idx = (std::clamp(my[i] + dy, 0, rh - 1) * rw + std::clamp(mx[i] + dx, 0, rw - 1)) * 3;
    const double b0 = double(B[idx]) - mean_b;
    const double b1 = double(B[idx + 1]) - mean_b;
    const double b2 = double(B[idx + 2]) - mean_b;
    dot += double(a0[i * 3]) * b0 + double(a0[i * 3 + 1]) * b1 + double(a0[i * 3 + 2]) * b2;
    bn2 += b0 * b0 + b1 * b1 + b2 * b2;
  }
  return float(dot / (an * std::sqrt(bn2) + 1e-6));
}

// Constant-velocity DoG correlation check (Stage B+).
std::pair<float, float> const_vel_dog_roi(const float* Ds, const float* Dp, const float* Dn, const float* Dc,
                                          const std::vector<int>& mx, const std::vector<int>& my, int rw, int rh,
                                          int max_v) {
  const int n = int(mx.size());
  const int m = n * 3;
  if (n < 8) return {-1.f, -1.f};
  std::vector<float> s0(m), c0(m);
  double sm = 0.0, cm = 0.0;
  for (int i = 0; i < n; ++i) {
    const int idx = (my[i] * rw + mx[i]) * 3;
    sm += Ds[idx] + Ds[idx + 1] + Ds[idx + 2];
    cm += Dc[idx] + Dc[idx + 1] + Dc[idx + 2];
  }
  sm /= double(m);
  cm /= double(m);
  double sn2 = 0.0, cn2 = 0.0;
  for (int i = 0; i < n; ++i) {
    const int idx = (my[i] * rw + mx[i]) * 3;
    for (int k = 0; k < 3; ++k) {
      const float sv = float(Ds[idx + k] - sm);
      const float cv = float(Dc[idx + k] - cm);
      s0[i * 3 + k] = sv;
      c0[i * 3 + k] = cv;
      sn2 += double(sv) * sv;
      cn2 += double(cv) * cv;
    }
  }
  const double sn = std::sqrt(sn2) + 1e-6;
  const double cn = std::sqrt(cn2) + 1e-6;

  struct VCand {
    float sc;
    int vx, vy;
  };
  std::vector<VCand> top;
  for (int vy = -max_v; vy <= max_v; vy += 3) {
    for (int vx = -max_v; vx <= max_v; vx += 3) {
      const float np = sample_ncc(s0, sn, Dp, mx, my, -vx, -vy, rw, rh);
      const float nn = sample_ncc(s0, sn, Dn, mx, my, vx, vy, rw, rh);
      top.push_back({std::min(np, nn), vx, vy});
    }
  }
  std::partial_sort(top.begin(), top.begin() + std::min<size_t>(2, top.size()), top.end(),
                    [](const VCand& a, const VCand& b) { return a.sc > b.sc; });

  float best_s = -2.0f, best_c = -2.0f;
  for (size_t k = 0; k < std::min<size_t>(2, top.size()); ++k) {
    const int sx = top[k].vx, sy = top[k].vy;
    for (int vy = std::max(-max_v, sy - 2); vy <= std::min(max_v, sy + 2); ++vy) {
      for (int vx = std::max(-max_v, sx - 2); vx <= std::min(max_v, sx + 2); ++vx) {
        const float np = sample_ncc(s0, sn, Dp, mx, my, -vx, -vy, rw, rh);
        const float nn = sample_ncc(s0, sn, Dn, mx, my, vx, vy, rw, rh);
        const float sc = std::min(np, nn);
        if (sc > best_s) {
          best_s = sc;
          const float cp = sample_ncc(c0, cn, Dp, mx, my, -vx, -vy, rw, rh);
          const float cn_ = sample_ncc(c0, cn, Dn, mx, my, vx, vy, rw, rh);
          best_c = std::min(cp, cn_);
        }
      }
    }
  }
  return {best_s, best_c};
}


// Stage B abstain rules for a spot Stage B would give back. The ring is the unrepaired pixels within
// 8 px of the spot; t-1 and t+1 are aligned to the source on it. Keeps the repair when the removed
// signal is mostly colour, or when the spot is a contained anomaly against both neighbours without
// extra high-frequency detail. h_prv and h_nxt hold Stage B's high-pass of r_prv and r_nxt.
bool keep_stage_b_repair(const Comp& c, int w, int h, int rx0, int ry0, int rw, int rh, int max_shift,
                         const uint8_t* roi_rep, const std::vector<int>& mx, const std::vector<int>& my,
                         const float* r_prv, const float* r_cur, const float* r_nxt, const float* r_cln,
                         const std::vector<float>& h_cur, const std::vector<float>& h_prv,
                         const std::vector<float>& h_nxt, float src_rim) {
  std::vector<int> qx, qy;
  const int bx0 = std::max(0, c.x0 - 9), by0 = std::max(0, c.y0 - 9);
  const int bx1 = std::min(w - 1, c.x1 + 9), by1 = std::min(h - 1, c.y1 + 9);
  const int lw = bx1 - bx0 + 1;
  std::vector<uint8_t> inside_mask(size_t(lw) * (by1 - by0 + 1), 0);
  for (int q : c.pixels) inside_mask[(q / w - by0) * lw + (q % w - bx0)] = 1;
  for (int y = by0; y <= by1; ++y) {
    for (int x = bx0; x <= bx1; ++x) {
      const bool inside = inside_mask[(y - by0) * lw + (x - bx0)];
      bool near = false;
      for (int dy = -8; dy <= 8 && !near && !inside; dy += 2) {
        for (int dx = -8; dx <= 8; dx += 2) {
          const int yy = y + dy, xx = x + dx;
          if (yy >= by0 && yy <= by1 && xx >= bx0 && xx <= bx1 && inside_mask[(yy - by0) * lw + (xx - bx0)]) {
            near = true;
            break;
          }
        }
      }
      if (near && !inside && !roi_rep[size_t(y - ry0) * rw + (x - rx0)]) {
        qx.push_back(x - rx0);
        qy.push_back(y - ry0);
      }
    }
  }
  if (qx.size() < 8) return false;

  // Share of the removed signal (source - cleaned) that lies off the grey axis.
  double total = 0, off_grey = 0;
  for (size_t i = 0; i < mx.size(); ++i) {
    const int o = (my[i] * rw + mx[i]) * 3;
    double v[3];
    for (int k = 0; k < 3; ++k) v[k] = double(r_cur[o + k]) - r_cln[o + k];
    const double m = (v[0] + v[1] + v[2]) / 3;
    for (int k = 0; k < 3; ++k) {
      total += v[k] * v[k];
      off_grey += (v[k] - m) * (v[k] - m);
    }
  }
  if (float(off_grey / (total + 1e-12)) >= 0.45f) return true;

  // Containment: residual against an aligned neighbour after removing the ring's mean offset, RMS inside
  // the spot over RMS on the ring; the better of the two neighbours counts.
  auto at = [&](const float* a, int y, int x, int k) {
    return double(a[(std::clamp(y, 0, rh - 1) * rw + std::clamp(x, 0, rw - 1)) * 3 + k]);
  };
  auto contain = [&](const float* ref, std::pair<int, int> d) {
    auto residual = [&](int y, int x, double* v) {
      for (int k = 0; k < 3; ++k) v[k] = at(r_cur, y, x, k) - at(ref, y + d.second, x + d.first, k);
    };
    double off[3] = {0, 0, 0}, v[3];
    for (size_t i = 0; i < qx.size(); ++i) {
      residual(qy[i], qx[i], v);
      for (int k = 0; k < 3; ++k) off[k] += v[k];
    }
    for (int k = 0; k < 3; ++k) off[k] /= qx.size();
    double e_in = 0, e_ring = 0;
    for (size_t i = 0; i < qx.size(); ++i) {
      residual(qy[i], qx[i], v);
      for (int k = 0; k < 3; ++k) e_ring += (v[k] - off[k]) * (v[k] - off[k]);
    }
    for (size_t i = 0; i < mx.size(); ++i) {
      residual(my[i], mx[i], v);
      for (int k = 0; k < 3; ++k) e_in += (v[k] - off[k]) * (v[k] - off[k]);
    }
    return float(std::sqrt((e_in / mx.size()) / (e_ring / qx.size() + 1e-12)));
  };
  const auto ap = align_rim_roi(h_cur.data(), h_prv.data(), qx, qy, rw, rh, max_shift);
  const auto an = align_rim_roi(h_cur.data(), h_nxt.data(), qx, qy, rw, rh, max_shift);
  const float contained = std::min(contain(r_prv, ap), contain(r_nxt, an));
  return contained >= 1.5f && src_rim < 1.5f;
}

}  // namespace

void apply_detail_guard(Device& device, const Tensor& prev_orig, bool has_prev, const Tensor& curr_orig,
                        const Tensor& next_orig, bool has_next, Tensor& output, int h, int w,
                        const Controls& controls) {
  if (!has_prev || !has_next || !prev_orig.buf || !next_orig.buf || !curr_orig.buf || !output.buf) return;
  const size_t npix = size_t(h) * w;
  const bool hdr = controls.extended_range;

  const float scale = std::max(1.0f, float(w) / 1000.0f);
  const float sigma = std::min(10.0f, 6.0f * std::sqrt(scale));
  const int max_shift = std::min(24, int(std::round(16.0f * std::sqrt(scale))));
  const int min_area = int(std::round(18.0f * scale));
  const int pad_hf = max_shift + int(std::ceil(sigma * 2.5f)) + 8;

  // Step 1 (GPU): full-frame perceptual diff + sparse compaction of active repaired pixels.
  Tensor d_any_rep = empty(device, DType::u8, {h, w});
  Tensor d_active_pos = empty(device, DType::i32, {int64_t(npix)});
  Tensor d_active_diff = empty(device, DType::f32, {int64_t(npix)});
  Tensor d_active_count = zeros(device, DType::i32, {1});
  DetailGuardDiffParams dp_params{h, w, hdr ? 1 : 0, int(npix)};
  device.launch("dg_diff_compact", grid2(w, h), kGroup2,
                {curr_orig.b(), output.b(), d_any_rep.b(), d_active_pos.b(), d_active_diff.b(), d_active_count.b()},
                dp_params);

  int raw_count = 0;
  device.download(&raw_count, d_active_count.buf, sizeof(int));
  if (raw_count < min_area) return;
  const int count = std::min(raw_count, int(npix));

  std::vector<int> active_pos(static_cast<size_t>(count));
  std::vector<float> active_diff(static_cast<size_t>(count));
  device.download(active_pos.data(), d_active_pos.buf, size_t(count) * sizeof(int));

  if (hdr) {
    // Exact double-precision Cineon threshold over the sparse candidate list only (100% cross-backend identical).
    Tensor d_pairs = empty(device, DType::f32, {int64_t(count) * 6});
    SizeParams gp{count};
    device.launch("dg_gather_pairs", grid1(count), kGroup1,
                  {curr_orig.b(), output.b(), d_active_pos.b(), d_pairs.b()}, gp);
    std::vector<float> pairs(size_t(count) * 6);
    device.download(pairs.data(), d_pairs.buf, pairs.size() * sizeof(float));
    int out_n = 0;
    for (int i = 0; i < count; ++i) {
      const float* q = pairs.data() + size_t(i) * 6;
      float md = 0.f;
      for (int c = 0; c < 3; ++c) md = std::max(md, std::fabs(linear_to_cineon_unit(q[c]) - linear_to_cineon_unit(q[3 + c])));
      if (md > 0.015f) {
        active_pos[size_t(out_n)] = active_pos[size_t(i)];
        active_diff[size_t(out_n)] = md;
        ++out_n;
      }
    }
    if (out_n < min_area) return;
    active_pos.resize(size_t(out_n));
    active_diff.resize(size_t(out_n));
    Tensor d_exact_pos = upload(device, DType::i32, {int64_t(out_n)}, active_pos.data());
    SizeParams mp{out_n};
    device.launch("dg_mark_active", grid1(out_n), kGroup1, {d_exact_pos.b(), d_any_rep.b()}, mp);
  } else {
    device.download(active_diff.data(), d_active_diff.buf, size_t(count) * sizeof(float));
  }

  // Step 2: Sparse O(N_active) row-bucketed 8-connected components (no full-frame CPU allocations).
  const int n_active = int(active_pos.size());
  std::vector<int> row_cnt(size_t(h), 0);
  for (int i = 0; i < n_active; ++i) ++row_cnt[size_t(active_pos[size_t(i)] / w)];
  std::vector<int> row_off(size_t(h) + 1, 0);
  for (int y = 0; y < h; ++y) row_off[size_t(y + 1)] = row_off[size_t(y)] + row_cnt[size_t(y)];
  std::vector<int> row_cur = row_off;
  struct ActiveItem {
    int x;
    float diff;
  };
  std::vector<ActiveItem> sorted(static_cast<size_t>(n_active));
  for (int i = 0; i < n_active; ++i) {
    const int p = active_pos[size_t(i)];
    const int y = p / w, x = p - y * w;
    sorted[size_t(row_cur[size_t(y)]++)] = {x, active_diff[size_t(i)]};
  }
  for (int y = 0; y < h; ++y) {
    const int a = row_off[size_t(y)], b = row_off[size_t(y + 1)];
    if (b - a > 1) {
      std::sort(sorted.begin() + a, sorted.begin() + b,
                [](const ActiveItem& u, const ActiveItem& v) { return u.x < v.x; });
    }
  }

  std::vector<int> parent(static_cast<size_t>(n_active));
  for (int i = 0; i < n_active; ++i) parent[size_t(i)] = i;
  auto find_root = [&](int a) {
    while (parent[size_t(a)] != a) {
      parent[size_t(a)] = parent[size_t(parent[size_t(a)])];
      a = parent[size_t(a)];
    }
    return a;
  };
  auto unite = [&](int a, int b) {
    a = find_root(a);
    b = find_root(b);
    if (a != b) parent[size_t(b)] = a;
  };

  for (int y = 0; y < h; ++y) {
    const int a = row_off[size_t(y)], b = row_off[size_t(y + 1)];
    if (a == b) continue;
    int up = y > 0 ? row_off[size_t(y - 1)] : 0;
    const int up_end = y > 0 ? row_off[size_t(y)] : 0;
    for (int i = a; i < b; ++i) {
      const int x = sorted[size_t(i)].x;
      if (i > a && sorted[size_t(i - 1)].x == x - 1) unite(i, i - 1);
      while (up < up_end && sorted[size_t(up)].x < x - 1) ++up;
      for (int u = up; u < up_end && sorted[size_t(u)].x <= x + 1; ++u) unite(i, u);
    }
  }

  std::vector<int> root_to_cid(size_t(n_active), -1);
  std::vector<Comp> comps;
  for (int y = 0; y < h; ++y) {
    const int a = row_off[size_t(y)], b = row_off[size_t(y + 1)];
    for (int i = a; i < b; ++i) {
      const int r = find_root(i);
      int cid = root_to_cid[size_t(r)];
      if (cid < 0) {
        cid = int(comps.size());
        root_to_cid[size_t(r)] = cid;
        comps.emplace_back();
      }
      Comp& c = comps[size_t(cid)];
      const int x = sorted[size_t(i)].x;
      c.x0 = std::min(c.x0, x);
      c.y0 = std::min(c.y0, y);
      c.x1 = std::max(c.x1, x);
      c.y1 = std::max(c.y1, y);
      c.area++;
      c.max_d = std::max(c.max_d, sorted[size_t(i)].diff);
      c.pixels.push_back(y * w + x);
    }
  }

  // Filter qualifying components.
  std::vector<int> active_cids;
  active_cids.reserve(comps.size());
  for (int cid = 0; cid < int(comps.size()); ++cid) {
    const Comp& c = comps[size_t(cid)];
    if (c.area < min_area) continue;
    const int bw = c.x1 - c.x0 + 1, bh = c.y1 - c.y0 + 1;
    if (bw > w / 2 && bh > h / 2) continue;
    const float cx = c.x0 + bw * 0.5f, cy = c.y0 + bh * 0.5f;
    // Skip extreme film-perforation / sprocket edge strip (within 5% of frame edges).
    if (cx < w * 0.05f || cx > w * 0.95f || cy < h * 0.05f || cy > h * 0.95f) continue;
    active_cids.push_back(cid);
  }
  if (active_cids.empty()) return;

  // Step 3 (GPU): Extract ONLY tight padded ROIs (or their union bbox if overlapping ROIs exceed it).
  struct RoiDesc {
    int rx0, ry0, rw, rh, offset, need_dog;
  };
  std::vector<RoiDesc> descs(active_cids.size());
  int64_t sum_roi_pixels = 0;
  int ux0 = w, uy0 = h, ux1 = -1, uy1 = -1;
  for (size_t idx = 0; idx < active_cids.size(); ++idx) {
    const Comp& c = comps[size_t(active_cids[idx])];
    const int bw = c.x1 - c.x0 + 1, bh = c.y1 - c.y0 + 1;
    const int need_dog = (c.max_d >= 0.08f && bw < 300 && bh < 300) ? 1 : 0;
    const int pad = need_dog ? std::max(pad_hf, max_shift + 36) : pad_hf;
    const int rx0 = c.x0 - pad, ry0 = c.y0 - pad;
    const int rw = bw + 2 * pad, rh = bh + 2 * pad;
    descs[idx] = {rx0, ry0, rw, rh, int(sum_roi_pixels), need_dog};
    sum_roi_pixels += int64_t(rw) * rh;
    ux0 = std::min(ux0, std::max(0, rx0));
    uy0 = std::min(uy0, std::max(0, ry0));
    ux1 = std::max(ux1, std::min(w - 1, rx0 + rw - 1));
    uy1 = std::max(uy1, std::min(h - 1, ry0 + rh - 1));
  }
  const int uw = ux1 - ux0 + 1, uh = uy1 - uy0 + 1;
  const bool use_union = sum_roi_pixels > int64_t(uw) * uh;
  const int total_extract_pixels = use_union ? (uw * uh) : int(sum_roi_pixels);

  std::vector<int> roi_table;
  if (use_union) {
    roi_table = {ux0, uy0, uw, uh, 0};
  } else {
    roi_table.resize(active_cids.size() * 5);
    for (size_t idx = 0; idx < active_cids.size(); ++idx) {
      roi_table[idx * 5 + 0] = descs[idx].rx0;
      roi_table[idx * 5 + 1] = descs[idx].ry0;
      roi_table[idx * 5 + 2] = descs[idx].rw;
      roi_table[idx * 5 + 3] = descs[idx].rh;
      roi_table[idx * 5 + 4] = descs[idx].offset;
    }
  }
  const int n_extract_rois = use_union ? 1 : int(active_cids.size());
  Tensor d_rois = upload(device, DType::i32, {int64_t(roi_table.size())}, roi_table.data());
  Tensor d_out_prv = empty(device, DType::f32, {int64_t(total_extract_pixels) * 3});
  Tensor d_out_cur = empty(device, DType::f32, {int64_t(total_extract_pixels) * 3});
  Tensor d_out_nxt = empty(device, DType::f32, {int64_t(total_extract_pixels) * 3});
  Tensor d_out_cln = empty(device, DType::f32, {int64_t(total_extract_pixels) * 3});
  Tensor d_out_rep = empty(device, DType::u8, {int64_t(total_extract_pixels)});
  DetailGuardExtractParams ep{h, w, n_extract_rois, total_extract_pixels, hdr ? 1 : 0};
  device.launch("dg_extract_rois", grid1(total_extract_pixels), kGroup1,
                {prev_orig.b(), curr_orig.b(), next_orig.b(), output.b(), d_any_rep.b(), d_rois.b(), d_out_prv.b(),
                 d_out_cur.b(), d_out_nxt.b(), d_out_cln.b(), d_out_rep.b()},
                ep);

  std::vector<float> buf_prv(size_t(total_extract_pixels) * 3);
  std::vector<float> buf_cur(size_t(total_extract_pixels) * 3);
  std::vector<float> buf_nxt(size_t(total_extract_pixels) * 3);
  std::vector<float> buf_cln(size_t(total_extract_pixels) * 3);
  std::vector<uint8_t> buf_rep(static_cast<size_t>(total_extract_pixels));
  device.download(buf_prv.data(), d_out_prv.buf, buf_prv.size() * sizeof(float));
  device.download(buf_cur.data(), d_out_cur.buf, buf_cur.size() * sizeof(float));
  device.download(buf_nxt.data(), d_out_nxt.buf, buf_nxt.size() * sizeof(float));
  device.download(buf_cln.data(), d_out_cln.buf, buf_cln.size() * sizeof(float));
  device.download(buf_rep.data(), d_out_rep.buf, buf_rep.size());

  if (hdr) {
    const int n_samples = int(buf_prv.size());
    parallel_for(n_samples, [&](int a, int b) {
      for (int i = a; i < b; ++i) {
        buf_prv[size_t(i)] = linear_to_cineon_unit(buf_prv[size_t(i)]);
        buf_cur[size_t(i)] = linear_to_cineon_unit(buf_cur[size_t(i)]);
        buf_nxt[size_t(i)] = linear_to_cineon_unit(buf_nxt[size_t(i)]);
        buf_cln[size_t(i)] = linear_to_cineon_unit(buf_cln[size_t(i)]);
      }
    }, 4096);
  }

  // Step 4: Evaluate qualifying components in parallel across all CPU cores (1+ component per thread).
  std::vector<uint8_t> rejected(comps.size(), 0);
  parallel_for(int(active_cids.size()), [&](int i0, int i1) {
    std::vector<float> s_prv, s_cur, s_nxt, s_cln;
    std::vector<uint8_t> s_rep;
    std::vector<float> h_prv, h_cur, h_nxt, h_cln, tmp;
    std::vector<float> d_prv, d_cur, d_nxt, d_cln, b2;
    std::vector<uint8_t> loc_m, dil1, dil5;
    std::vector<int> mx, my, rx, ry;

    for (int idx = i0; idx < i1; ++idx) {
      const int cid = active_cids[size_t(idx)];
      const Comp& c = comps[size_t(cid)];
      const RoiDesc& rd = descs[size_t(idx)];
      const int rx0 = rd.rx0, ry0 = rd.ry0, rw = rd.rw, rh = rd.rh;
      const int need_dog = rd.need_dog;

      const float* r_prv = nullptr;
      const float* r_cur = nullptr;
      const float* r_nxt = nullptr;
      const float* r_cln = nullptr;
      const uint8_t* roi_rep = nullptr;
      if (use_union) {
        extract_roi_sub(buf_prv.data(), ux0, uy0, uw, uh, rx0, ry0, rw, rh, s_prv);
        extract_roi_sub(buf_cur.data(), ux0, uy0, uw, uh, rx0, ry0, rw, rh, s_cur);
        extract_roi_sub(buf_nxt.data(), ux0, uy0, uw, uh, rx0, ry0, rw, rh, s_nxt);
        extract_roi_sub(buf_cln.data(), ux0, uy0, uw, uh, rx0, ry0, rw, rh, s_cln);
        extract_roi_u8(buf_rep.data(), ux0, uy0, uw, uh, rx0, ry0, rw, rh, s_rep);
        r_prv = s_prv.data();
        r_cur = s_cur.data();
        r_nxt = s_nxt.data();
        r_cln = s_cln.data();
        roi_rep = s_rep.data();
      } else {
        const size_t off3 = size_t(rd.offset) * 3;
        r_prv = buf_prv.data() + off3;
        r_cur = buf_cur.data() + off3;
        r_nxt = buf_nxt.data() + off3;
        r_cln = buf_cln.data() + off3;
        roi_rep = buf_rep.data() + size_t(rd.offset);
      }

      compute_hf_roi(r_cur, rw, rh, sigma, h_cur, tmp);
      compute_hf_roi(r_cln, rw, rh, sigma, h_cln, tmp);

      mx.clear();
      my.clear();
      mx.reserve(c.pixels.size());
      my.reserve(c.pixels.size());
      double e_src = 0.0, e_cln = 0.0;
      for (int p : c.pixels) {
        const int gx = p % w, gy = p / w;
        const int lx = gx - rx0, ly = gy - ry0;
        mx.push_back(lx);
        my.push_back(ly);
        const int o = (ly * rw + lx) * 3;
        e_src += double(h_cur[o]) * h_cur[o] + double(h_cur[o + 1]) * h_cur[o + 1] + double(h_cur[o + 2]) * h_cur[o + 2];
        e_cln += double(h_cln[o]) * h_cln[o] + double(h_cln[o + 1]) * h_cln[o + 1] + double(h_cln[o + 2]) * h_cln[o + 2];
      }
      const double inv_m = 1.0 / double(c.pixels.size() * 3);
      const float er_hf = float(std::sqrt(e_cln * inv_m) / (std::sqrt(e_src * inv_m) + 1e-4));

      bool rej = false;
      int stage = 0;  // 1 Stage B, 2 Stage B+
      float src_rim = -1.f;
      // Stage B: HF Temporal Verification (cs_hf >= 0.80 && er_hf >= 0.60 && dCorr <= 0.0)
      if (er_hf >= 0.60f) {
        compute_hf_roi(r_prv, rw, rh, sigma, h_prv, tmp);
        compute_hf_roi(r_nxt, rw, rh, sigma, h_nxt, tmp);

        // Local rim mask inside [c.x0-7..c.x1+7, c.y0-7..c.y1+7]
        const int bx0 = std::max(0, c.x0 - 7), by0 = std::max(0, c.y0 - 7);
        const int bx1 = std::min(w - 1, c.x1 + 7), by1 = std::min(h - 1, c.y1 + 7);
        const int lw = bx1 - bx0 + 1, lh = by1 - by0 + 1;
        loc_m.assign(size_t(lw) * lh, 0);
        for (int p : c.pixels) loc_m[(p / w - by0) * lw + (p % w - bx0)] = 1;

        auto dilate_rect = [&](const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int rad) {
          out.assign(size_t(lw) * lh, 0);
          std::vector<uint8_t> htmp(size_t(lw) * lh, 0);
          for (int y = 0; y < lh; ++y) {
            int cnt = 0;
            for (int x = 0; x <= std::min(rad, lw - 1); ++x) cnt += in[y * lw + x];
            for (int x = 0; x < lw; ++x) {
              htmp[y * lw + x] = cnt > 0 ? 1 : 0;
              if (x + rad + 1 < lw) cnt += in[y * lw + x + rad + 1];
              if (x - rad >= 0) cnt -= in[y * lw + x - rad];
            }
          }
          for (int x = 0; x < lw; ++x) {
            int cnt = 0;
            for (int y = 0; y <= std::min(rad, lh - 1); ++y) cnt += htmp[y * lw + x];
            for (int y = 0; y < lh; ++y) {
              out[y * lw + x] = cnt > 0 ? 1 : 0;
              if (y + rad + 1 < lh) cnt += htmp[(y + rad + 1) * lw + x];
              if (y - rad >= 0) cnt -= htmp[(y - rad) * lw + x];
            }
          }
        };
        dilate_rect(loc_m, dil1, 1);
        dilate_rect(loc_m, dil5, 5);
        rx.clear();
        ry.clear();
        for (int y = 0; y < lh; ++y) {
          for (int x = 0; x < lw; ++x) {
            const int li = y * lw + x;
            if (dil5[li] && !dil1[li] && !roi_rep[size_t(by0 + y - ry0) * rw + (bx0 + x - rx0)]) {
              rx.push_back((bx0 + x) - rx0);
              ry.push_back((by0 + y) - ry0);
            }
          }
        }
        if (rx.size() > 96) {
          const size_t step = rx.size() / 96;
          std::vector<int> rx2, ry2;
          for (size_t i = 0; i < rx.size(); i += step) {
            rx2.push_back(rx[i]);
            ry2.push_back(ry[i]);
          }
          rx.swap(rx2);
          ry.swap(ry2);
        }
        const auto dp = align_rim_roi(h_cur.data(), h_prv.data(), rx, ry, rw, rh, max_shift);
        const auto dn = align_rim_roi(h_cur.data(), h_nxt.data(), rx, ry, rw, rh, max_shift);

        const int nm = int(mx.size());
        const int tot3 = nm * 3;
        double d_cp = 0.0, d_cn = 0.0, d_sp = 0.0, d_sn = 0.0;
        double ms = 0.0, mc = 0.0, mp = 0.0, mn = 0.0;
        for (int i = 0; i < nm; ++i) {
          const int os = (my[i] * rw + mx[i]) * 3;
          const int op = (std::clamp(my[i] + dp.second, 0, rh - 1) * rw + std::clamp(mx[i] + dp.first, 0, rw - 1)) * 3;
          const int on = (std::clamp(my[i] + dn.second, 0, rh - 1) * rw + std::clamp(mx[i] + dn.first, 0, rw - 1)) * 3;
          for (int k = 0; k < 3; ++k) {
            const double sv = h_cur[os + k], cv = h_cln[os + k], pv = h_prv[op + k], nv = h_nxt[on + k];
            d_cp += (cv - pv) * (cv - pv);
            d_cn += (cv - nv) * (cv - nv);
            d_sp += (sv - pv) * (sv - pv);
            d_sn += (sv - nv) * (sv - nv);
            ms += sv;
            mc += cv;
            mp += pv;
            mn += nv;
          }
        }
        const float cs_hf = float((std::sqrt(d_cp / tot3) + std::sqrt(d_cn / tot3)) /
                                  (std::sqrt(d_sp / tot3) + std::sqrt(d_sn / tot3) + 1e-5));
        if (cs_hf >= 0.80f) {
          ms /= tot3;
          mc /= tot3;
          mp /= tot3;
          mn /= tot3;
          double ss = 0.0, cc = 0.0, pp = 0.0, nn = 0.0;
          double sp = 0.0, sn = 0.0, cp = 0.0, cn = 0.0;
          for (int i = 0; i < nm; ++i) {
            const int os = (my[i] * rw + mx[i]) * 3;
            const int op = (std::clamp(my[i] + dp.second, 0, rh - 1) * rw + std::clamp(mx[i] + dp.first, 0, rw - 1)) * 3;
            const int on = (std::clamp(my[i] + dn.second, 0, rh - 1) * rw + std::clamp(mx[i] + dn.first, 0, rw - 1)) * 3;
            for (int k = 0; k < 3; ++k) {
              const double sv = h_cur[os + k] - ms, cv = h_cln[os + k] - mc;
              const double pv = h_prv[op + k] - mp, nv = h_nxt[on + k] - mn;
              ss += sv * sv;
              cc += cv * cv;
              pp += pv * pv;
              nn += nv * nv;
              sp += sv * pv;
              sn += sv * nv;
              cp += cv * pv;
              cn += cv * nv;
            }
          }
          const float r_sp = float(sp / (std::sqrt(ss * pp) + 1e-6));
          const float r_sn = float(sn / (std::sqrt(ss * nn) + 1e-6));
          const float r_cp = float(cp / (std::sqrt(cc * pp) + 1e-6));
          const float r_cn = float(cn / (std::sqrt(cc * nn) + 1e-6));
          // Zero-parameter physical guard: only veto when cleaning made temporal HF correlation equal or worse!
          if (std::min(r_cp, r_cn) <= std::min(r_sp, r_sn)) { rej = true; stage = 1; }
          if (rx.size() >= 4) {
            double e_rim = 0.0;
            for (size_t i = 0; i < rx.size(); ++i) {
              const int o = (ry[i] * rw + rx[i]) * 3;
              e_rim += double(h_cur[o]) * h_cur[o] + double(h_cur[o + 1]) * h_cur[o + 1] + double(h_cur[o + 2]) * h_cur[o + 2];
            }
            const double rim_rms = std::sqrt(e_rim / double(rx.size() * 3));
            const float src_vs_rim = float(std::sqrt(e_src * inv_m) / (rim_rms + 1e-5));
            src_rim = src_vs_rim;
            // No detail to protect: keep the repair.
            if (rej && src_vs_rim < 0.40f) { rej = false; stage = 0; }
          }
        }
      }

      // Stage B+: Constant-Velocity Mid-Freq DoG Guard for punched-out moving highlights/features.
      if (!rej && need_dog) {
        compute_dog_roi(r_cur, rw, rh, d_cur, b2, tmp);
        compute_dog_roi(r_cln, rw, rh, d_cln, b2, tmp);
        compute_dog_roi(r_prv, rw, rh, d_prv, b2, tmp);
        compute_dog_roi(r_nxt, rw, rh, d_nxt, b2, tmp);

        // Dilate mask by radius 3 (7x7 ellipse) inside component bbox + 4.
        const int bx0 = std::max(0, c.x0 - 4), by0 = std::max(0, c.y0 - 4);
        const int bx1 = std::min(w - 1, c.x1 + 4), by1 = std::min(h - 1, c.y1 + 4);
        const int lw = bx1 - bx0 + 1, lh = by1 - by0 + 1;
        loc_m.assign(size_t(lw) * lh, 0);
        for (int p : c.pixels) loc_m[(p / w - by0) * lw + (p % w - bx0)] = 1;
        std::vector<int> dmx, dmy;
        for (int y = 0; y < lh; ++y) {
          for (int x = 0; x < lw; ++x) {
            bool hit = false;
            for (int dy = -3; dy <= 3 && !hit; ++dy) {
              const int yy = y + dy;
              if (yy < 0 || yy >= lh) continue;
              for (int dx = -3; dx <= 3; ++dx) {
                if (dx * dx + dy * dy > 10) continue;
                const int xx = x + dx;
                if (xx >= 0 && xx < lw && loc_m[yy * lw + xx]) {
                  hit = true;
                  break;
                }
              }
            }
            if (hit) {
              dmx.push_back((bx0 + x) - rx0);
              dmy.push_back((by0 + y) - ry0);
            }
          }
        }
        if (dmx.size() > 192) {
          const size_t step = dmx.size() / 192;
          std::vector<int> x2, y2;
          for (size_t i = 0; i < dmx.size(); i += step) {
            x2.push_back(dmx[i]);
            y2.push_back(dmy[i]);
          }
          dmx.swap(x2);
          dmy.swap(y2);
        }
        const auto [src_ncc, cln_ncc] =
            const_vel_dog_roi(d_cur.data(), d_prv.data(), d_nxt.data(), d_cln.data(), dmx, dmy, rw, rh, max_shift);
        if (src_ncc >= 0.78f && (src_ncc - cln_ncc) >= 0.35f) { rej = true; stage = 2; }
      }

      // Stage B abstain rules, measured against the unrepaired ring within 8 px of the spot.
      if (rej && stage == 1 && keep_stage_b_repair(c, w, h, rx0, ry0, rw, rh, max_shift, roi_rep, mx, my, r_prv, r_cur,
                                                   r_nxt, r_cln, h_cur, h_prv, h_nxt, src_rim)) {
        rej = false;
      }
      if (rej) rejected[size_t(cid)] = 1;
    }
  }, 1);

  // Step 5 (GPU): Scatter rejected pixels, 3-pass radius-1 box blur, and blend back to exact original in place.
  std::vector<int> rej_pixels;
  int rx_min = w, ry_min = h, rx_max = -1, ry_max = -1;
  for (int cid : active_cids) {
    if (!rejected[size_t(cid)]) continue;
    const Comp& c = comps[size_t(cid)];
    rx_min = std::min(rx_min, c.x0);
    ry_min = std::min(ry_min, c.y0);
    rx_max = std::max(rx_max, c.x1);
    ry_max = std::max(ry_max, c.y1);
    rej_pixels.insert(rej_pixels.end(), c.pixels.begin(), c.pixels.end());
  }
  if (rej_pixels.empty()) return;

  const int bx0 = std::max(0, rx_min - 4), by0 = std::max(0, ry_min - 4);
  const int bx1 = std::min(w - 1, rx_max + 4), by1 = std::min(h - 1, ry_max + 4);
  const int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;

  Tensor d_rej = upload(device, DType::i32, {int64_t(rej_pixels.size())}, rej_pixels.data());
  Tensor d_mask = zeros(device, DType::f32, {bh, bw});
  Tensor d_tmp = empty(device, DType::f32, {bh, bw});
  Tensor d_alpha = empty(device, DType::f32, {bh, bw});

  DetailGuardMaskParams mp{int(rej_pixels.size()), w, bx0, by0, bw, bh};
  device.launch("dg_scatter_mask", grid1(rej_pixels.size()), kGroup1, {d_rej.b(), d_mask.b()}, mp);

  DetailGuardBlendParams bp{w, h, bx0, by0, bw, bh};
  for (int pass = 0; pass < 3; ++pass) {
    const Tensor& in = (pass == 0) ? d_mask : (pass == 1) ? d_alpha : d_mask;
    Tensor& out = (pass == 1) ? d_mask : d_alpha;
    device.launch("dg_box1_h", grid2(bw, bh), kGroup2, {in.b(), d_tmp.b()}, bp);
    device.launch("dg_box1_v", grid2(bw, bh), kGroup2, {d_tmp.b(), out.b()}, bp);
  }
  device.launch("dg_blend_restore", grid2(bw, bh), kGroup2, {curr_orig.b(), d_alpha.b(), output.b()}, bp);
}

}  // namespace adr
