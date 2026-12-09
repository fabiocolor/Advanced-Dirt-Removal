// C API: finishing after the cleaning engine (input encoding, masks, the
// auto-recovery matte and the checking views). CPU only and independent of the
// GPU stages: nothing here changes how dirt is detected or repaired.
//
// The arithmetic is written exactly as the OFX plugin's finishing stage (the
// same expressions in the same order, compiled without contraction), so a host
// that uses these functions produces the plugin's pixels bit for bit, with one
// exception for speed: the Cineon conversion back to log (adr_cineon_delta) uses
// single-precision log10, within 0.001 of a 10-bit code of the plugin's values.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <initializer_list>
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

// Row-parallel loop; every pixel is independent, so the split never changes results.
template <class F>
void parallel_rows(int h, F f) {
  const int n = std::max(1, std::min<int>(16, int(std::thread::hardware_concurrency())));
  if (n == 1 || h < 64) {
    f(0, h);
    return;
  }
  std::vector<std::thread> pool;
  const int step = (h + n - 1) / n;
  for (int k = 0; k < n; ++k) {
    const int a = k * step, b = std::min(h, a + step);
    if (a < b) pool.emplace_back([=, &f] { f(a, b); });
  }
  for (auto& t : pool) t.join();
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

// Fast Cineon conversions. Scans are integer codes divided by 2^bits - 1, so
// the log -> linear direction and the source's own linear -> log value come
// from tables built with the exact functions above (identical results). Other
// values (floating-point files) use single-precision maths, and the cleaned
// value always goes back to log in single precision: about four times faster,
// within 0.001 of a 10-bit code.
const double cineon_exponent = 0.002 / 0.6 * 2.302585092994045684;  // ln 10
const float cineon_lift_f = float(cineon_gain - 1.0),
            cineon_inverse_gain_f = float(1.0 / cineon_gain);

inline float fast_linear_to_cineon(float v) {
  return (685.0f + std::log10(std::max((v + cineon_lift_f) * cineon_inverse_gain_f, 1e-10f)) * 300.0f) * (1.0f / 1023.0f);
}
inline float fast_cineon_to_linear(float v) {
  return float(cineon_gain * std::exp((double(v) * 1023.0 - 685.0) * cineon_exponent) - (cineon_gain - 1.0));
}

struct CineonTable {
  int top;  // 2^bits - 1
  std::vector<float> code, linear, log;
  explicit CineonTable(int t) : top(t), code(size_t(t) + 1), linear(size_t(t) + 1), log(size_t(t) + 1) {
    for (int i = 0; i <= top; ++i) {
      code[size_t(i)] = float(i) / float(top);  // as the file readers compute it
      linear[size_t(i)] = cineon_to_linear(code[size_t(i)]);
      log[size_t(i)] = linear_to_cineon(linear[size_t(i)]);
    }
  }
  int find(float v) const {
    const float s = v * float(top) + 0.5f;
    if (!(s >= 0.0f && s < float(top) + 1.0f)) return -1;
    const int i = int(s);
    return code[size_t(i)] == v ? i : -1;
  }
};
// 10-bit first; 16-bit also covers 8-bit codes (k/255 == 257k/65535 exactly).
const CineonTable& table10() { static const CineonTable t(1023); return t; }
const CineonTable& table16() { static const CineonTable t(65535); return t; }
const CineonTable& table12() { static const CineonTable t(4095); return t; }

// A source sample's linear value and that value back in log.
inline void cineon_source(float v, float& linear, float& log) {
  for (const CineonTable* t : {&table10(), &table16(), &table12()}) {
    const int i = t->find(v);
    if (i >= 0) {
      linear = t->linear[size_t(i)];
      log = t->log[size_t(i)];
      return;
    }
  }
  linear = fast_cineon_to_linear(v);
  log = fast_linear_to_cineon(linear);
}

template <class F>
void parallel_samples(size_t count, F f) {
  // Blocks of 1024 RGB pixels, as the plugin splits its conversions.
  parallel_rows(int(count / 3 / 1024) + 1, [&](int a, int b) {
    for (size_t k = size_t(a) * 3072; k < std::min(count, size_t(b) * 3072); ++k) f(k);
  });
}

}  // namespace

extern "C" {

ADR_API void adr_cineon_to_linear(const float* log_values, float* linear, size_t count) {
  parallel_samples(count, [&](size_t k) {
    float log;
    cineon_source(log_values[k], linear[k], log);
  });
}

ADR_API void adr_cineon_delta(const float* source_log, const float* cleaned_linear, float* output, size_t count) {
  parallel_samples(count, [&](size_t k) {
    float ref, ref_log;
    cineon_source(source_log[k], ref, ref_log);
    const float c = cleaned_linear[k];
    output[k] = c == ref ? source_log[k] : source_log[k] + (fast_linear_to_cineon(c) - ref_log);
  });
}

ADR_API void adr_recovery_neighbours(int f, int first, int last, int* previous, int* next) {
  const int p = f - 1 >= first ? f - 1 : f + 2 <= last ? f + 2 : f + 1 <= last ? f + 1 : f;
  const int n = f + 1 <= last ? f + 1 : f - 2 >= first ? f - 2 : f - 1 >= first ? f - 1 : f;
  if (previous) *previous = p;
  if (next) *next = n;
}

ADR_API void adr_recovery_matte(const unsigned char* probability, size_t count, double confidence, unsigned char* matte) {
  if (!std::isfinite(confidence)) confidence = .8;
  confidence = std::max(.5, std::min(.99, confidence));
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
    if (settings->view < ADR_VIEW_RESTORED || settings->view > ADR_VIEW_RECOVERY_MATTE)
      throw std::invalid_argument("finish: unknown view");
    const adr_masks none{};
    const adr_masks& mk = masks ? *masks : none;
    if (settings->mask_mode == ADR_MASK_SPANISH && mk.recovery_matte)
      throw std::invalid_argument(
          "Auto recovery cannot be used with Spanish dirt removal. Set Auto recovery to Off, or turn Spanish dirt "
          "removal off.");
    const int w = width, h = height;
    // The plugin's internal mask modes (1 recovery, 2 Spanish) and views (4 red, 3 true difference, 7 matte).
    const int mask_mode = settings->mask_mode == ADR_MASK_SPANISH ? 2 : 1;
    static const int view_of_choice[] = {0, 4, 3, 7};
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
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

}  // extern "C"
