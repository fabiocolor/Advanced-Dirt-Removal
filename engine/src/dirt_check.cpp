// C API: the neighbour test of Dirt check. CPU only.
//
// Auto recovery gives a repaired spot back when its model believes the spot is
// real picture. It can be wrong about large, dark or hair-shaped dirt. Real
// picture that the cleaning took away is almost always something that moved:
// it is still in the previous or the next frame, a little way off. Dirt that
// lasts one frame is in neither. So for every sizeable spot that auto recovery
// would give back, this looks for the spot's content in both neighbouring
// frames, around the frames' overall shift. When neither has anything like it,
// while the area around the spot does line up, the spot keeps its repair.
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "adr/adr.h"

namespace {

void set_error(char* error, int bytes, const char* message) {
  if (!error || bytes <= 0) return;
  std::strncpy(error, message, size_t(bytes) - 1);
  error[bytes - 1] = 0;
}

struct DirtPool {
  std::mutex lock;
  std::condition_variable cv, done_cv;
  std::vector<std::thread> workers;
  const std::function<void(int, int)>* task = nullptr;
  int n = 0, chunk = 16, active_workers = 0, gen = 0, rem = 0;
  bool stop = false;
  DirtPool() {
    const int t = std::max(1, std::min(16, int(std::thread::hardware_concurrency())));
    for (int id = 1; id < t; ++id) {
      workers.emplace_back([this, id] {
        int seen = 0;
        for (;;) {
          const std::function<void(int, int)>* fn = nullptr;
          int total = 0, ch = 16, aw = 0;
          {
            std::unique_lock<std::mutex> ul(lock);
            cv.wait(ul, [&] { return stop || gen != seen; });
            if (stop) return;
            seen = gen;
            fn = task;
            total = n;
            ch = chunk;
            aw = active_workers;
          }
          if (id < aw) {
            const int a = id * ch, b = std::min(total, a + ch);
            if (a < b) (*fn)(a, b);
          }
          std::lock_guard<std::mutex> g(lock);
          if (--rem == 0) done_cv.notify_one();
        }
      });
    }
  }
  ~DirtPool() {
    {
      std::lock_guard<std::mutex> g(lock);
      stop = true;
    }
    cv.notify_all();
    for (auto& w : workers)
      if (w.joinable()) w.join();
  }
  void run(int total, const std::function<void(int, int)>& fn, int min_chunk) {
    const int threads = int(workers.size()) + 1;
    if (threads <= 1 || total < min_chunk * 2) {
      fn(0, total);
      return;
    }
    std::unique_lock<std::mutex> ul(lock);
    if (rem > 0) {
      ul.unlock();
      fn(0, total);
      return;
    }
    const int ch = std::max(min_chunk, (total + threads - 1) / threads);
    const int aw = std::min(threads, (total + ch - 1) / ch);
    if (aw <= 1) {
      ul.unlock();
      fn(0, total);
      return;
    }
    task = &fn;
    n = total;
    chunk = ch;
    active_workers = aw;
    rem = int(workers.size());
    ++gen;
    ul.unlock();
    cv.notify_all();
    fn(0, std::min(total, ch));
    ul.lock();
    done_cv.wait(ul, [&] { return rem == 0; });
  }
};

void parallel_for(int n, const std::function<void(int, int)>& fn, int min_chunk = 16) {
  static DirtPool pool;
  pool.run(n, fn, min_chunk);
}

struct Plane {
  int w = 0, h = 0;
  std::vector<float> v;
  float at(int x, int y) const { return v[size_t(y) * w + x]; }
};

Plane luma(const float* rgb, int w, int h) {
  Plane p{w, h, std::vector<float>(size_t(w) * h)};
  parallel_for(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      const float* s = rgb + size_t(y) * w * 3;
      float* d = p.v.data() + size_t(y) * w;
      for (int x = 0; x < w; ++x)
        d[x] = 0.2126f * s[x * 3] + 0.7152f * s[x * 3 + 1] + 0.0722f * s[x * 3 + 2];
    }
  });
  return p;
}

// Exact two-pass separable [1 2 1]/4 smooth: H1+H2 fused per row in L1 cache,
// then V1+V2 fused per row (H and V linear operators commute identically, even
// with replicate borders). Reuses tmp buffer to avoid OS page faults.
inline void h121_row(const float* src, float* dst, int w) {
  dst[0] = 0.25f * src[0] + 0.5f * src[0] + 0.25f * src[std::min(w - 1, 1)];
  for (int x = 1; x < w - 1; ++x) dst[x] = 0.25f * src[x - 1] + 0.5f * src[x] + 0.25f * src[x + 1];
  if (w > 1) dst[w - 1] = 0.25f * src[w - 2] + 0.5f * src[w - 1] + 0.25f * src[w - 1];
}

void smooth_vertical2(const Plane& h2, Plane& out) {
  const int w = h2.w, h = h2.h;
  out.w = w;
  out.h = h;
  out.v.resize(size_t(w) * h);
  parallel_for(h, [&](int y0, int y1) {
    std::vector<float> r_u(static_cast<size_t>(w)), r_m(static_cast<size_t>(w)), r_d(static_cast<size_t>(w));
    auto v1_row = [&](int y, float* dst) {
      const int u = std::max(0, y - 1), d = std::min(h - 1, y + 1);
      const float* su = h2.v.data() + size_t(u) * w;
      const float* sm = h2.v.data() + size_t(y) * w;
      const float* sd = h2.v.data() + size_t(d) * w;
      for (int x = 0; x < w; ++x) dst[x] = 0.25f * su[x] + 0.5f * sm[x] + 0.25f * sd[x];
    };
    if (y0 >= y1) return;
    v1_row(std::max(0, y0 - 1), r_u.data());
    v1_row(y0, r_m.data());
    for (int y = y0; y < y1; ++y) {
      if (y + 1 < h)
        v1_row(y + 1, r_d.data());
      else
        std::memcpy(r_d.data(), r_m.data(), size_t(w) * sizeof(float));
      float* dst = out.v.data() + size_t(y) * w;
      for (int x = 0; x < w; ++x) dst[x] = 0.25f * r_u[x] + 0.5f * r_m[x] + 0.25f * r_d[x];
      std::swap(r_u, r_m);
      std::swap(r_m, r_d);
    }
  });
}

void smooth_into(const Plane& in, Plane& tmp_h, Plane& out) {
  const int w = in.w, h = in.h;
  tmp_h.w = w;
  tmp_h.h = h;
  tmp_h.v.resize(size_t(w) * h);
  parallel_for(h, [&](int y0, int y1) {
    std::vector<float> r1(static_cast<size_t>(w));
    for (int y = y0; y < y1; ++y) {
      h121_row(in.v.data() + size_t(y) * w, r1.data(), w);
      h121_row(r1.data(), tmp_h.v.data() + size_t(y) * w, w);
    }
  });
  smooth_vertical2(tmp_h, out);
}

void luma_smooth_into(const float* rgb, int w, int h, Plane& tmp_h, Plane& out) {
  tmp_h.w = w;
  tmp_h.h = h;
  tmp_h.v.resize(size_t(w) * h);
  parallel_for(h, [&](int y0, int y1) {
    std::vector<float> r0(static_cast<size_t>(w)), r1(static_cast<size_t>(w));
    for (int y = y0; y < y1; ++y) {
      const float* s = rgb + size_t(y) * w * 3;
      for (int x = 0; x < w; ++x)
        r0[size_t(x)] = 0.2126f * s[x * 3] + 0.7152f * s[x * 3 + 1] + 0.0722f * s[x * 3 + 2];
      h121_row(r0.data(), r1.data(), w);
      h121_row(r1.data(), tmp_h.v.data() + size_t(y) * w, w);
    }
  });
  smooth_vertical2(tmp_h, out);
}

struct DirtScratch {
  Plane tmp_h, c, p, n;
  std::vector<uint8_t> cand, dil_x, grown, seen;
};

DirtScratch& dirt_scratch() {
  static thread_local DirtScratch ds;
  return ds;
}

Plane shrink(const Plane& in, int f) {
  Plane out{in.w / f, in.h / f, std::vector<float>(size_t(in.w / f) * (in.h / f), 0.f)};
  const float inv = 1.f / float(f * f);
  parallel_for(out.h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y)
      for (int x = 0; x < out.w; ++x) {
        float s = 0;
        for (int j = 0; j < f; ++j)
          for (int i = 0; i < f; ++i) s += in.at(x * f + i, y * f + j);
        out.v[size_t(y) * out.w + x] = s * inv;
      }
  });
  return out;
}

// Mean absolute difference between a and b displaced by (dx, dy), over the
// central part of a: the frames' overall shift is the displacement that minimises it.
double frame_error(const Plane& a, const Plane& b, int dx, int dy, int margin) {
  double e = 0;
  size_t n = 0;
  int x0 = margin;
  if (x0 + dx < 0) {
    const int need = -dx - x0;
    x0 += (need + 1) & ~1;
  }
  const int x1 = std::min(a.w - margin, b.w - dx);
  if (x0 >= x1) return 1e9;
  const size_t row_n = size_t((x1 - x0 + 1) / 2);
  for (int y = margin; y < a.h - margin; y += 2) {
    const int by = y + dy;
    if (by < 0 || by >= b.h) continue;
    const float* ra = a.v.data() + size_t(y) * a.w;
    const float* rb = b.v.data() + size_t(by) * b.w + dx;
    for (int x = x0; x < x1; x += 2) e += std::fabs(ra[x] - rb[x]);
    n += row_n;
  }
  return n ? e / double(n) : 1e9;
}

// Overall shift from current to neighbour: coarse search at 1/8 size, refined at 1/2.
void global_shift_pre(const Plane& c8, const Plane& c2, const Plane& nb, int& sx, int& sy) {
  const Plane n8 = shrink(nb, 8);
  const int r8 = std::max(4, c8.w / 16);
  struct Shift { int dx, dy; };
  std::vector<Shift> s8;
  s8.reserve(size_t(2 * r8 + 1) * size_t(2 * r8 + 1));
  for (int dy = -r8; dy <= r8; ++dy)
    for (int dx = -r8; dx <= r8; ++dx) s8.push_back({dx, dy});
  std::vector<double> e8(s8.size());
  parallel_for(int(s8.size()), [&](int a, int b) {
    for (int k = a; k < b; ++k) e8[size_t(k)] = frame_error(c8, n8, s8[size_t(k)].dx, s8[size_t(k)].dy, r8);
  }, 4);
  double best = 1e18;
  int bx = 0, by = 0;
  for (size_t k = 0; k < s8.size(); ++k)
    if (e8[k] < best) best = e8[k], bx = s8[k].dx, by = s8[k].dy;

  const Plane n2 = shrink(nb, 2);
  const int m = r8 * 4 + 4;
  std::vector<Shift> s2;
  s2.reserve(81);
  for (int dy = by * 4 - 4; dy <= by * 4 + 4; ++dy)
    for (int dx = bx * 4 - 4; dx <= bx * 4 + 4; ++dx) s2.push_back({dx, dy});
  std::vector<double> e2(s2.size());
  parallel_for(int(s2.size()), [&](int a, int b) {
    for (int k = a; k < b; ++k) e2[size_t(k)] = frame_error(c2, n2, s2[size_t(k)].dx, s2[size_t(k)].dy, m);
  }, 2);
  int fx = bx * 4, fy = by * 4;
  best = 1e18;
  for (size_t k = 0; k < s2.size(); ++k)
    if (e2[k] < best) best = e2[k], fx = s2[k].dx, fy = s2[k].dy;
  sx = fx * 2;
  sy = fy * 2;
}

struct Box { int x0, y0, x1, y1; };
struct SpotPx { int x, y; float cv; };

// Best match of the spot's pixels in the neighbour around the shift, and the
// error of the surroundings (box pixels outside the spot) at the shift itself.
void match(const Plane& cur, const Plane& nb, const std::vector<uint8_t>& spot, const std::vector<SpotPx>& spx,
           const Box& b, int sx, int sy, int radius, double& best, double& noise) {
  const int bw = b.x1 - b.x0;
  const int nbw = nb.w;
  const float* nbv = nb.v.data();
  const size_t n_spx = spx.size();
  const double inv_n = n_spx ? 1.0 / double(n_spx) : 0.0;
  auto error = [&](int dx, int dy) {
    if (b.x0 + dx < 0 || b.y0 + dy < 0 || b.x1 + dx > nb.w || b.y1 + dy > nb.h || !n_spx) return 1e9;
    double e = 0;
    const int off = dy * nbw + dx;
    for (size_t k = 0; k < n_spx; ++k) e += std::fabs(spx[k].cv - nbv[size_t(spx[k].y * nbw + spx[k].x + off)]);
    return e * inv_n;
  };
  best = 1e9;
  int bx = sx, by = sy;
  for (int dy = sy - radius; dy <= sy + radius; dy += 2)
    for (int dx = sx - radius; dx <= sx + radius; dx += 2) {
      const double e = error(dx, dy);
      if (e < best) best = e, bx = dx, by = dy;
    }
  for (int dy = by - 1; dy <= by + 1; ++dy)
    for (int dx = bx - 1; dx <= bx + 1; ++dx) best = std::min(best, error(dx, dy));
  double e = 0;
  size_t n = 0;
  for (int y = b.y0; y < b.y1; ++y)
    for (int x = b.x0; x < b.x1; ++x) {
      const int nx = x + sx, ny = y + sy;
      if (spot[size_t(y - b.y0) * bw + x - b.x0] || nx < 0 || ny < 0 || nx >= nb.w || ny >= nb.h) continue;
      e += std::fabs(cur.at(x, y) - nb.at(nx, ny));
      ++n;
    }
  noise = n >= 16 ? e / double(n) : -1;
}

struct Found { Box box; std::vector<int> members; };

struct ShiftContext {
  bool ready = false;
  Plane* c = nullptr;
  Plane* p = nullptr;
  Plane* n = nullptr;
  int psx = 0, psy = 0, nsx = 0, nsy = 0;
};

// The spots of candidate (grown by 2 pixels into 8-connected groups) whose
// content is in neither neighbour around the frames' overall shift.
std::vector<Found> unmatched(const Plane& raw, const float* prev, const float* next, const std::vector<uint8_t>& candidate,
                             int w, int h, int search, ShiftContext* precomputed = nullptr) {
  const size_t count = size_t(w) * h;
  auto& ds = dirt_scratch();
  auto& grown = ds.grown;
  grown.assign(count, 0);
  // Separable 5x5 dilation (equivalent to growing each candidate pixel by radius 2).
  auto& dil_x = ds.dil_x;
  dil_x.assign(count, 0);
  parallel_for(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      const uint8_t* src = candidate.data() + size_t(y) * w;
      uint8_t* dst = dil_x.data() + size_t(y) * w;
      for (int x = 0; x < w; ++x) {
        if (!src[x]) continue;
        const int a = std::max(0, x - 2), b = std::min(w - 1, x + 2);
        for (int i = a; i <= b; ++i) dst[i] = 1;
      }
    }
  });
  parallel_for(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      const int a = std::max(0, y - 2), b = std::min(h - 1, y + 2);
      uint8_t* dst = grown.data() + size_t(y) * w;
      for (int j = a; j <= b; ++j) {
        const uint8_t* row = dil_x.data() + size_t(j) * w;
        for (int x = 0; x < w; ++x) dst[x] |= row[x];
      }
    }
  });
  const double scale = double(count) / (1440.0 * 1080.0);
  const int min_area = std::max(40, int(std::lround(120 * scale)));
  const int max_side = std::max(96, int(std::lround(260 * std::sqrt(scale))));
  const int radius = std::max(16, int(std::lround(search * std::sqrt(scale)))) & ~1;
  const int margin = 8;
  const int ring = std::max(24, int(std::lround(48 * std::sqrt(scale))));

  std::vector<Found> cands;
  std::vector<int> stack, members;
  auto& seen = ds.seen;
  seen.assign(count, 0);
  for (size_t start = 0; start < count; ++start) {
    if (start + 8 <= count) {
      uint64_t w64 = 0;
      std::memcpy(&w64, grown.data() + start, 8);
      if (w64 == 0) {
        start += 7;
        continue;
      }
    }
    if (!grown[start] || seen[start]) continue;
    members.clear();
    stack.assign(1, int(start));
    seen[start] = 1;
    Box box{w, h, 0, 0};
    int area = 0;
    while (!stack.empty()) {
      const int i = stack.back();
      stack.pop_back();
      members.push_back(i);
      const int x = i % w, y = i / w;
      box.x0 = std::min(box.x0, x), box.y0 = std::min(box.y0, y);
      box.x1 = std::max(box.x1, x + 1), box.y1 = std::max(box.y1, y + 1);
      area += candidate[size_t(i)];
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
          const int nx = x + dx, ny = y + dy;
          if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
          const size_t j = size_t(ny) * w + nx;
          if (grown[j] && !seen[j]) seen[j] = 1, stack.push_back(int(j));
        }
    }
    if (area < min_area || box.x1 - box.x0 > max_side || box.y1 - box.y0 > max_side) continue;
    cands.push_back({box, members});
  }
  if (cands.empty()) return {};

  ShiftContext localCtx;
  ShiftContext& ctx = precomputed ? *precomputed : localCtx;
  if (!ctx.ready) {
    smooth_into(raw, ds.tmp_h, ds.c);
    luma_smooth_into(prev, w, h, ds.tmp_h, ds.p);
    luma_smooth_into(next, w, h, ds.tmp_h, ds.n);
    ctx.c = &ds.c;
    ctx.p = &ds.p;
    ctx.n = &ds.n;
    const Plane c8 = shrink(*ctx.c, 8), c2 = shrink(*ctx.c, 2);
    global_shift_pre(c8, c2, *ctx.p, ctx.psx, ctx.psy);
    global_shift_pre(c8, c2, *ctx.n, ctx.nsx, ctx.nsy);
    ctx.ready = true;
  }

  std::vector<uint8_t> pass(cands.size(), 0);
  parallel_for(int(cands.size()), [&](int a, int b_idx) {
    for (int ci = a; ci < b_idx; ++ci) {
      const Box& box = cands[size_t(ci)].box;
      const Box b{std::max(0, box.x0 - margin), std::max(0, box.y0 - margin), std::min(w, box.x1 + margin),
                  std::min(h, box.y1 + margin)};
      const int bw = b.x1 - b.x0;
      // 2: spot pixel (compared); 1: the spot's grown edge (left out of both); 0: surroundings.
      std::vector<uint8_t> spot(size_t(bw) * (b.y1 - b.y0), 0);
      for (int i : cands[size_t(ci)].members) {
        const int x = i % w, y = i / w;
        spot[size_t(y - b.y0) * bw + x - b.x0] = candidate[size_t(i)] ? 2 : 1;
      }
      std::vector<SpotPx> spx;
      spx.reserve(cands[size_t(ci)].members.size());
      for (int y = b.y0; y < b.y1; ++y)
        for (int x = b.x0; x < b.x1; ++x)
          if (spot[size_t(y - b.y0) * bw + x - b.x0] == 2) spx.push_back({x, y, ctx.c->at(x, y)});
      double bp, np, bn, nn;
      match(*ctx.c, *ctx.p, spot, spx, b, ctx.psx, ctx.psy, radius, bp, np);
      match(*ctx.c, *ctx.n, spot, spx, b, ctx.nsx, ctx.nsy, radius, bn, nn);
      if (np < 0) np = nn;
      if (nn < 0) nn = np;
      if (np < 0) continue;  // nothing around the spot lines up with either neighbour
      if (!(bp > std::max(1.6 * np, 0.04) && bn > std::max(1.6 * nn, 0.04))) continue;
      // Moving texture (water spray, rain, sparkle) is also in neither neighbour.
      // Unlike dirt, the picture around it changes against both neighbours.
      size_t changed = 0, total = 0;
      for (int y = std::max(0, b.y0 - ring); y < std::min(h, b.y1 + ring); y += 2)
        for (int x = std::max(0, b.x0 - ring); x < std::min(w, b.x1 + ring); x += 2) {
          if (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1) continue;
          const int px = std::clamp(x + ctx.psx, 0, w - 1), py = std::clamp(y + ctx.psy, 0, h - 1);
          const int qx = std::clamp(x + ctx.nsx, 0, w - 1), qy = std::clamp(y + ctx.nsy, 0, h - 1);
          const float v = ctx.c->at(x, y);
          changed += std::fabs(v - ctx.p->at(px, py)) > 0.06f && std::fabs(v - ctx.n->at(qx, qy)) > 0.06f;
          ++total;
        }
      if (total && changed > 0.03 * double(total)) continue;
      pass[size_t(ci)] = 1;
    }
  }, 1);

  std::vector<Found> out;
  for (size_t ci = 0; ci < cands.size(); ++ci)
    if (pass[ci]) out.push_back(std::move(cands[ci]));
  // ... and it comes in showers: a spot with three or more others close by is
  // taken as moving texture too. Dirt is scattered.
  const double near = 210 * std::sqrt(scale);
  std::vector<uint8_t> crowded(out.size(), 0);
  for (size_t i = 0; i < out.size(); ++i) {
    const double xi = 0.5 * (out[i].box.x0 + out[i].box.x1), yi = 0.5 * (out[i].box.y0 + out[i].box.y1);
    int others = 0;
    for (size_t j = 0; j < out.size(); ++j)
      if (j != i && std::hypot(0.5 * (out[j].box.x0 + out[j].box.x1) - xi, 0.5 * (out[j].box.y0 + out[j].box.y1) - yi) < near)
        ++others;
    crowded[i] = others >= 3;
  }
  std::vector<Found> kept;
  for (size_t i = 0; i < out.size(); ++i)
    if (!crowded[i]) kept.push_back(std::move(out[i]));
  return kept;
}

// Pixels that differ from both neighbours, aligned at the overall shift, in the
// same direction: darker than both or lighter than both.
const std::vector<uint8_t>& outliers_fast(const float* current, const float* prev, const float* next, int w, int h,
                                          ShiftContext& ctx) {
  auto& ds = dirt_scratch();
  luma_smooth_into(current, w, h, ds.tmp_h, ds.c);
  luma_smooth_into(prev, w, h, ds.tmp_h, ds.p);
  luma_smooth_into(next, w, h, ds.tmp_h, ds.n);
  ctx.c = &ds.c;
  ctx.p = &ds.p;
  ctx.n = &ds.n;
  const Plane c8 = shrink(*ctx.c, 8), c2 = shrink(*ctx.c, 2);
  global_shift_pre(c8, c2, *ctx.p, ctx.psx, ctx.psy);
  global_shift_pre(c8, c2, *ctx.n, ctx.nsx, ctx.nsy);
  ctx.ready = true;
  auto& out = ds.cand;
  out.resize(size_t(w) * h);
  parallel_for(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      const int py = std::clamp(y + ctx.psy, 0, h - 1);
      const int ny = std::clamp(y + ctx.nsy, 0, h - 1);
      const float* rc = ctx.c->v.data() + size_t(y) * w;
      const float* rp = ctx.p->v.data() + size_t(py) * w;
      const float* rn = ctx.n->v.data() + size_t(ny) * w;
      uint8_t* dst = out.data() + size_t(y) * w;
      for (int x = 0; x < w; ++x) {
        const int px = std::clamp(x + ctx.psx, 0, w - 1);
        const int nx = std::clamp(x + ctx.nsx, 0, w - 1);
        const float v = rc[x], dp = v - rp[px], dn = v - rn[nx];
        dst[x] = (dp > 0.06f && dn > 0.06f) || (dp < -0.06f && dn < -0.06f);
      }
    }
  });
  return out;
}

}  // namespace

extern "C" {

ADR_API int adr_dirt_unmatched(const float* prev, const float* current, const float* next, const float* cleaned,
                               int width, int height, unsigned char* probability, int* kept_pixels, char* error,
                               int error_bytes) {
  try {
    if (!prev || !current || !next || !cleaned || !probability) throw std::runtime_error("dirt check: missing input");
    if (width < 64 || height < 64) throw std::runtime_error("dirt check: frame too small");
    const int w = width, h = height;
    const Plane raw = luma(current, w, h), clean = luma(cleaned, w, h);
    const size_t count = size_t(w) * h;
    // Spot pixels: repaired visibly, and given back or eligible to be (probability above 1).
    std::vector<uint8_t> repaired(count, 0);
    parallel_for(h, [&](int y0, int y1) {
      for (int y = y0; y < y1; ++y) {
        const size_t base = size_t(y) * w;
        for (int x = 0; x < w; ++x) {
          const size_t i = base + size_t(x);
          repaired[i] = probability[i] > 1 && std::fabs(clean.v[i] - raw.v[i]) > 0.03f;
        }
      }
    });
    int kept = 0, kept_px = 0;
    for (const Found& f : unmatched(raw, prev, next, repaired, w, h, 24)) {
      ++kept;
      for (int i : f.members)
        if (probability[i] > 1) probability[i] = 1, ++kept_px;
    }
    if (kept_pixels) *kept_pixels = kept_px;
    return kept;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_dirt_find(const float* prev, const float* current, const float* next, int width, int height,
                          adr_figue_box* boxes, int capacity, char* error, int error_bytes) {
  try {
    if (!prev || !current || !next || (!boxes && capacity > 0)) throw std::runtime_error("find dirt: missing input");
    if (width < 64 || height < 64) throw std::runtime_error("find dirt: frame too small");
    ShiftContext ctx;
    const auto& cand = outliers_fast(current, prev, next, width, height, ctx);
    auto found = unmatched(*ctx.c, prev, next, cand, width, height, 48, &ctx);
    std::stable_sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
      return a.members.size() > b.members.size();
    });
    int n = 0;
    for (const Found& f : found) {
      if (n == capacity) break;
      boxes[n++] = {std::max(0, f.box.x0 - 4), std::max(0, f.box.y0 - 4), std::min(width, f.box.x1 + 4),
                    std::min(height, f.box.y1 + 4)};
    }
    return n;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_find_dirt(adr_figue* model, const float* prev, const float* current, const float* next, int width,
                          int height, adr_figue_box* boxes, int capacity, char* error, int error_bytes) {
  if (!boxes || capacity < ADR_FIGUE_MAX_BOXES) {
    set_error(error, error_bytes, "find dirt: room for at least ADR_FIGUE_MAX_BOXES boxes is needed");
    return -1;
  }
  int n = 0;
  if (model) {
    n = adr_figue_frame(model, prev, current, next, width, height, boxes, error, error_bytes);
    if (n < 0) return -1;
  }
  std::vector<adr_figue_box> more(static_cast<size_t>(capacity));
  const int m = adr_dirt_find(prev, current, next, width, height, more.data(), capacity, error, error_bytes);
  if (m < 0) return -1;
  const int model_boxes = n;
  for (int k = 0; k < m && n < capacity; ++k) {
    const adr_figue_box& b = more[size_t(k)];
    bool overlaps = false;
    for (int j = 0; j < model_boxes && !overlaps; ++j)
      overlaps = b.x0 < boxes[j].x1 && boxes[j].x0 < b.x1 && b.y0 < boxes[j].y1 && boxes[j].y0 < b.y1;
    if (!overlaps) boxes[n++] = b;
  }
  return n;
}

}  // extern "C"
