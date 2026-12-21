// C API: finishing after the cleaning engine (input encoding, masks, the
// auto-recovery matte and the checking views). CPU only and independent of the
// GPU stages: nothing here changes how dirt is detected or repaired.
//
// The arithmetic is written exactly as the OFX plugin's finishing stage (the
// same expressions in the same order, compiled without contraction), so a host
// that uses these functions produces identical pixels to the plugin.
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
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

struct FinishPool {
  std::mutex lock;
  std::condition_variable cv, done_cv;
  std::vector<std::thread> workers;
  void (*invoker)(const void*, int, int) = nullptr;
  const void* ctx = nullptr;
  int h = 0, threads = 1, gen = 0, rem = 0;
  bool stop = false;
  FinishPool() {
    threads = std::max(1, std::min<int>(16, int(std::thread::hardware_concurrency())));
    for (int id = 1; id < threads; ++id) {
      workers.emplace_back([this, id] {
        int seen = 0;
        for (;;) {
          void (*inv)(const void*, int, int) = nullptr;
          const void* c = nullptr;
          int total = 0, tcnt = 1;
          {
            std::unique_lock<std::mutex> ul(lock);
            cv.wait(ul, [&] { return stop || gen != seen; });
            if (stop) return;
            seen = gen;
            inv = invoker;
            c = ctx;
            total = h;
            tcnt = threads;
          }
          const int step = (total + tcnt - 1) / tcnt;
          const int a = id * step, b = std::min(total, a + step);
          if (a < b) inv(c, a, b);
          std::lock_guard<std::mutex> g(lock);
          if (--rem == 0) done_cv.notify_one();
        }
      });
    }
  }
  ~FinishPool() {
    {
      std::lock_guard<std::mutex> g(lock);
      stop = true;
    }
    cv.notify_all();
    for (auto& w : workers)
      if (w.joinable()) w.join();
  }
  template <class F>
  void run(int total, F& f) {
    if (threads <= 1 || total < 64) {
      f(0, total);
      return;
    }
    std::unique_lock<std::mutex> ul(lock);
    if (rem > 0) {
      ul.unlock();
      f(0, total);
      return;
    }
    invoker = [](const void* p, int a, int b) { (*static_cast<const F*>(p))(a, b); };
    ctx = &f;
    h = total;
    rem = threads - 1;
    ++gen;
    ul.unlock();
    cv.notify_all();
    const int step = (total + threads - 1) / threads;
    const int b = std::min(total, step);
    if (b > 0) f(0, b);
    ul.lock();
    done_cv.wait(ul, [&] { return rem == 0; });
  }
};

// Row-parallel loop; every pixel is independent, so the split never changes results.
template <class F>
void parallel_rows(int h, F f) {
  static FinishPool pool;
  pool.run(h, f);
}

// Cineon log (black 95, white 685, film gamma 0.6) <-> linear; values as code / 1023.
const double cineon_offset = std::pow(10.0, (95.0 - 685.0) * 0.002 / 0.6);
const double cineon_gain = 1.0 / (1.0 - cineon_offset);
inline float cineon_to_linear(float v) {
  return float(cineon_gain * std::pow(10.0, (double(v) * 1023.0 - 685.0) * 0.002 / 0.6) - (cineon_gain - 1.0));
}
inline float linear_to_cineon(float v) {
  return float((685.0 + std::log10(std::max((double(v) + cineon_gain - 1.0) / cineon_gain, 1e-10)) * 0.6 / 0.002) / 1023.0);
}

template <class F>
void parallel_samples(size_t count, F f) {
  // Blocks of 1024 RGB pixels, as the plugin splits its conversions.
  parallel_rows(int(count / 3 / 1024) + 1, [&](int a, int b) {
    for (size_t k = size_t(a) * 3072; k < std::min(count, size_t(b) * 3072); ++k) f(k);
  });
}

struct CineonLut {
  uint32_t in_bits[1024];
  float lin[1024];
  float rt_log[1024];
  CineonLut() {
    for (int i = 0; i < 1024; ++i) {
      const float v = float(i) / 1023.f;
      std::memcpy(&in_bits[i], &v, 4);
      lin[i] = cineon_to_linear(v);
      rt_log[i] = linear_to_cineon(lin[i]);
    }
  }
};

const CineonLut& cineon_lut() {
  static const CineonLut lut;
  return lut;
}

// High frequency view (spec v1): out = 0.5 + (x - G_sigma(x)) * gain per channel.
// Moved from the OFX plugin with its arithmetic unchanged, so the plugin's pixels
// stay bit for bit. Both passes accumulate weighted differences from the centre
// pixel, so a flat area is exactly 0.5 for any sigma and gain.
void high_frequency(float* rgb, int w, int h, double sigma, double gain) {
  sigma = std::max(sigma, 1e-3);
  const int r = std::max(1, int(std::ceil(3 * sigma)));
  std::vector<float> wt(size_t(r) + 1);
  double sum = 0;
  for (int t = 0; t <= r; ++t) {
    wt[t] = float(std::exp(-.5 * t * t / (sigma * sigma)));
    sum += t ? 2 * wt[t] : wt[t];
  }
  for (auto& v : wt) v = float(v / sum);
  const size_t n = size_t(w) * 3;
  // Horizontal: hd = Gh*x - x. Vertical: Gv*(hd + x) - x, i.e. blur - x.
  std::vector<float> hd(n * size_t(h));
  parallel_rows(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      const float* row = rgb + size_t(y) * n;
      float* dst = &hd[size_t(y) * n];
      for (int x = 0; x < w; ++x)
        for (int c = 0; c < 3; ++c) {
          const float centre = row[x * 3 + c];
          float acc = 0;
          for (int t = 1; t <= r; ++t) {
            const int a = std::max(0, x - t), b = std::min(w - 1, x + t);
            acc += wt[t] * ((row[a * 3 + c] - centre) + (row[b * 3 + c] - centre));
          }
          dst[x * 3 + c] = acc;
        }
    }
  });
  std::vector<float> out(n * size_t(h));
  const float g = float(gain);
  parallel_rows(h, [&](int y0, int y1) {
    std::vector<float> acc(n);
    for (int y = y0; y < y1; ++y) {
      const float* xr = rgb + size_t(y) * n;
      const float* hr = &hd[size_t(y) * n];
      for (size_t k = 0; k < n; ++k) acc[k] = wt[0] * hr[k];
      for (int t = 1; t <= r; ++t) {
        const size_t ya = size_t(std::max(0, y - t)), yb = size_t(std::min(h - 1, y + t));
        const float *ha = &hd[ya * n], *hb = &hd[yb * n], *xa = rgb + ya * n, *xb = rgb + yb * n;
        const float q = wt[t];
        for (size_t k = 0; k < n; ++k) acc[k] += q * ((ha[k] + (xa[k] - xr[k])) + (hb[k] + (xb[k] - xr[k])));
      }
      float* o = &out[size_t(y) * n];
      for (size_t k = 0; k < n; ++k) o[k] = .5f - acc[k] * g;
    }
  });
  std::memcpy(rgb, out.data(), out.size() * sizeof(float));
}

}  // namespace

extern "C" {

ADR_API int adr_high_frequency(float* rgb, int width, int height, double sigma, double gain) {
  if (!rgb || width <= 0 || height <= 0 || !std::isfinite(sigma) || !std::isfinite(gain)) return -1;
  try {
    high_frequency(rgb, width, height, sigma, gain);
    return 0;
  } catch (const std::exception&) {
    return -1;
  }
}

ADR_API void adr_cineon_to_linear(const float* log_values, float* linear, size_t count) {
  const auto& lut = cineon_lut();
  parallel_samples(count, [&](size_t k) {
    const float v = log_values[k];
    if (v >= 0.f && v <= 1.f) {
      const int idx = int(v * 1023.f + 0.5f);
      uint32_t vb;
      std::memcpy(&vb, &v, 4);
      if (vb == lut.in_bits[idx]) {
        linear[k] = lut.lin[idx];
        return;
      }
    }
    linear[k] = cineon_to_linear(v);
  });
}

ADR_API void adr_cineon_delta(const float* source_log, const float* cleaned_linear, float* output, size_t count) {
  const auto& lut = cineon_lut();
  parallel_samples(count, [&](size_t k) {
    const float s = source_log[k];
    const float c = cleaned_linear[k];
    if (s >= 0.f && s <= 1.f) {
      const int idx = int(s * 1023.f + 0.5f);
      uint32_t sb;
      std::memcpy(&sb, &s, 4);
      if (sb == lut.in_bits[idx]) {
        const float ref = lut.lin[idx];
        output[k] = c == ref ? s : s + (linear_to_cineon(c) - lut.rt_log[idx]);
        return;
      }
    }
    const float ref = cineon_to_linear(s);
    output[k] = c == ref ? s : s + (linear_to_cineon(c) - linear_to_cineon(ref));
  });
}

ADR_API void adr_recovery_neighbours(int f, int first, int last, int* previous, int* next) {
  const int p = f - 1 >= first ? f - 1 : f + 2 <= last ? f + 2 : f + 1 <= last ? f + 1 : f;
  const int n = f + 1 <= last ? f + 1 : f - 2 >= first ? f - 2 : f - 1 >= first ? f - 1 : f;
  if (previous) *previous = p;
  if (next) *next = n;
}

ADR_API void adr_recovery_matte(const unsigned char* probability, size_t count, double confidence, unsigned char* matte) {
  if (!std::isfinite(confidence)) confidence = .5;
  confidence = std::max(.2, std::min(.99, confidence));
  const uint8_t cut = uint8_t(1 + std::nearbyint(confidence * 254));
  for (size_t k = 0; k < count; ++k) matte[k] = probability[k] >= cut;
}

ADR_API void adr_finish_settings_default(adr_finish_settings* s) {
  s->mask_mode = ADR_MASK_RECOVERY;
  s->view = ADR_VIEW_RESTORED;
  s->difference_threshold = .1;
  s->red_intensity = 8;
  s->red_opacity = .85;
  s->gray_background = 1;
  s->difference_gain = 4;
  s->hf_sigma = 6;
  s->hf_gain = 4;
}

ADR_API int adr_mask_planes(const float* mask, int mask_width, int mask_height, int channels, int width, int height,
                            float* coverage, float* colour, char* error, int error_bytes) {
  if (!mask || !coverage || mask_width <= 0 || mask_height <= 0 || width <= 0 || height <= 0 ||
      (channels != 1 && channels != 3 && channels != 4)) {
    set_error(error, error_bytes, "mask: expected 1, 3 or 4 channels and positive sizes");
    return -1;
  }
  const int w = width, h = height, mw = mask_width, mh = mask_height;
  // The same pixel when the sizes agree; otherwise mapped by position (normalised coordinates).
  const bool pixel_mapped = mw == w && mh == h;
  parallel_rows(h, [&](int y0, int y1) {
    for (int y = y0; y < y1; ++y) {
      // Bottom-up row, as the plugin addresses host images, then back to top-down storage.
      const int from_bottom = pixel_mapped ? h - 1 - y : int((h - 1 - y + .5) * mh / h);
      const float* row = mask + size_t(mh - 1 - from_bottom) * size_t(mw) * size_t(channels);
      for (int x = 0; x < w; ++x) {
        const int X = pixel_mapped ? x : int((x + .5) * mw / w);
        const float* px = row + size_t(X) * size_t(channels);
        float a, r;
        if (channels == 1) {
          a = px[0];
          r = a;
        } else if (channels == 3) {
          a = px[0];
          r = a;
        } else {
          a = px[3];
          r = px[0];
        }
        a = std::min(1.f, std::max(0.f, a));
        const size_t k = size_t(y) * w + x;
        coverage[k] = a;
        if (colour) colour[k] = a > 1e-6f ? std::min(1.f, std::max(0.f, r / a)) : 1.f;
      }
    }
  });
  return 0;
}

ADR_API int adr_finish_frame(const adr_finish_settings* settings, const float* source, const float* cleaned, int width,
                             int height, const adr_masks* masks, float* output, char* error, int error_bytes) {
  try {
    if (!settings || !source || !cleaned || !output || width <= 0 || height <= 0)
      throw std::invalid_argument("finish: missing frame or settings");
    if (settings->mask_mode != ADR_MASK_RECOVERY && settings->mask_mode != ADR_MASK_SPANISH)
      throw std::invalid_argument("finish: unknown mask mode");
    if (settings->view < ADR_VIEW_RESTORED || settings->view > ADR_VIEW_HIGH_FREQUENCY)
      throw std::invalid_argument("finish: unknown view");
    const adr_masks none{};
    const adr_masks& mk = masks ? *masks : none;
    if (settings->mask_mode == ADR_MASK_SPANISH && mk.recovery_matte)
      throw std::invalid_argument(
          "Auto recovery cannot be used with Spanish dirt removal. Set Auto recovery to Off, or turn Spanish dirt "
          "removal off.");
    const int w = width, h = height;
    // The plugin's internal mask modes (1 recovery, 2 Spanish) and views (4 red, 3 true difference, 7 matte,
    // 8 high frequency).
    const int mask_mode = settings->mask_mode == ADR_MASK_SPANISH ? 2 : 1;
    static const int view_of_choice[] = {0, 4, 3, 7, 8};
    const int view = view_of_choice[settings->view];
    const double amount = 1;
    const bool auto_on = mk.recovery_matte != nullptr;
    const bool have_mask = mk.coverage != nullptr;
    const bool painted = mk.paint_value != nullptr;
    const float thr = float(settings->difference_threshold / 100.0);
    const double red_intensity = settings->red_intensity, red_opacity = settings->red_opacity,
                 gray = settings->gray_background, gain = settings->difference_gain;
    parallel_rows(h, [&](int y0, int y1) {
      for (int y = y0; y < y1; ++y)
        for (int x = 0; x < w; ++x) {
          const size_t k = size_t(y) * w + x;
          const float A = auto_on ? float(mk.recovery_matte[k]) : 0.f;
          const float m = have_mask ? mk.coverage[k] : 0.f, st = have_mask && mk.colour ? mk.colour[k] : 1.f;
          const float P = painted ? mk.paint_value[k] : 0.f,
                      T = painted && mk.paint_touched ? mk.paint_touched[k] : 0.f;
          float gate;
          if (mask_mode == 1)
            gate = 1.f - (auto_on ? A * (1.f - m) * (1.f - T) + st * m * (1.f - T) + P : m * (1.f - T) + P);
          else
            gate = m * (1.f - T) + P;
          const float g = std::max(0.f, std::min(1.f, gate * float(amount)));
          float res[3], sv[3];
          for (int c = 0; c < 3; ++c) {
            sv[c] = source[k * 3 + c];
            const float rv = cleaned[k * 3 + c];
            res[c] = g <= 0 ? sv[c] : g >= 1 ? rv : sv[c] + (rv - sv[c]) * g;
          }
          float* o = &output[k * 3];
          const float d = std::max(std::fabs(res[0] - sv[0]), std::max(std::fabs(res[1] - sv[1]), std::fabs(res[2] - sv[2])));
          switch (view) {
            case 0:
            case 8:  // high frequency: filtered below
              o[0] = res[0];
              o[1] = res[1];
              o[2] = res[2];
              break;
            case 3:
              for (int c = 0; c < 3; ++c) o[c] = std::fabs(res[c] - sv[c]) * float(gain);
              break;
            case 4: {
              const float changed = std::min(d * float(red_intensity), 1.f);
              const float red = d > thr ? changed : 0.f;
              const float op = red * float(red_opacity);
              const float lum = (0.2126f * sv[0] + 0.7152f * sv[1] + 0.0722f * sv[2]) * float(gray);
              o[0] = lum * (1 - op) + op;
              o[1] = lum * (1 - op);
              o[2] = lum * (1 - op);
              break;
            }
            default:
              o[0] = o[1] = o[2] = A;
              break;
          }
        }
    });
    if (view == 8) {
      // Clamped to the spec's ranges; NaN gives the default.
      const double sigma = std::isfinite(settings->hf_sigma) ? std::max(.5, std::min(50., settings->hf_sigma)) : 6.;
      const double hf_gain = std::isfinite(settings->hf_gain) ? std::max(0., std::min(20., settings->hf_gain)) : 4.;
      high_frequency(output, w, h, sigma, hf_gain);
    }
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

}  // extern "C"
