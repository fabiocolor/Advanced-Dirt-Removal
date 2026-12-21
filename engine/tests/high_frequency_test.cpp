// High frequency view (spec v1): adr_high_frequency against the spec's golden fixture
// (tests/high_frequency/high_frequency_golden.json, within its 1e-4 tolerance), and the
// view through adr_finish_frame.
//   adr_high_frequency_test path/to/high_frequency_golden.json
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../cli/src/json.h"
#include "adr/adr.h"

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}
const adrcli::Json& field(const adrcli::Json& object, const std::string& name) {
  for (auto& kv : object.o)
    if (kv.first == name) return kv.second;
  throw std::runtime_error("fixture has no field " + name);
}
std::vector<float> numbers(const adrcli::Json& array) {
  std::vector<float> out;
  for (auto& v : array.a) out.push_back(float(v.n));
  return out;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s high_frequency_golden.json\n", argv[0]);
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 2;
  }
  std::stringstream text;
  text << in.rdbuf();
  const adrcli::Json doc = adrcli::JsonParser(text.str()).parse();
  check(field(doc, "spec").s == "fabiocolor-high-frequency-view.v1", "fixture is spec v1");
  const int w = int(field(doc, "width").n), h = int(field(doc, "height").n);
  const double tolerance = field(doc, "tolerance").n;
  const std::vector<float> input = numbers(field(doc, "input"));
  check(input.size() == size_t(w) * h * 3, "fixture input size");

  // The engine function against every case of the golden fixture.
  for (auto& c : field(doc, "cases").a) {
    const double sigma = field(c, "sigma").n, gain = field(c, "gain").n;
    const std::vector<float> expected = numbers(field(c, "output"));
    std::vector<float> rgb = input;
    check(adr_high_frequency(rgb.data(), w, h, sigma, gain) == 0, "adr_high_frequency succeeds");
    double worst = 0;
    for (size_t k = 0; k < rgb.size() && k < expected.size(); ++k)
      worst = std::max(worst, std::fabs(double(rgb[k]) - double(expected[k])));
    char line[160];
    std::snprintf(line, sizeof line, "sigma %g gain %g: max error %.3g (tolerance %g)", sigma, gain, worst, tolerance);
    std::printf("%s\n", line);
    check(expected.size() == rgb.size() && worst <= tolerance, line);
  }

  // Through adr_finish_frame: the High frequency view of the restored picture, with
  // sigma and gain clamped to the spec's ranges; opaque alpha is the host's business.
  {
    std::vector<float> source(input.size(), .25f), out(input.size()), direct = input;
    adr_finish_settings s;
    adr_finish_settings_default(&s);
    check(s.hf_sigma == 6 && s.hf_gain == 4, "finish defaults: sigma 6, gain 4");
    s.view = ADR_VIEW_HIGH_FREQUENCY;
    char error[256] = {};
    check(adr_finish_frame(&s, source.data(), input.data(), w, h, nullptr, out.data(), error, sizeof error) == 0,
          std::string("finish with the high frequency view: ") + error);
    adr_high_frequency(direct.data(), w, h, 6, 4);
    check(out == direct, "finish view equals adr_high_frequency of the restored picture");
    s.hf_sigma = 500;
    s.hf_gain = 99;
    adr_finish_frame(&s, source.data(), input.data(), w, h, nullptr, out.data(), error, sizeof error);
    direct = input;
    adr_high_frequency(direct.data(), w, h, 50, 20);
    check(out == direct, "finish clamps sigma to 50 and gain to 20");
    s.hf_sigma = .01;
    s.hf_gain = -3;
    adr_finish_frame(&s, source.data(), input.data(), w, h, nullptr, out.data(), error, sizeof error);
    direct = input;
    adr_high_frequency(direct.data(), w, h, .5, 0);
    check(out == direct, "finish clamps sigma to 0.5 and gain to 0");
    s.view = ADR_VIEW_HIGH_FREQUENCY + 1;
    check(adr_finish_frame(&s, source.data(), input.data(), w, h, nullptr, out.data(), error, sizeof error) == -1,
          "finish rejects an unknown view");
  }

  // A flat frame is exactly mid grey, including blurs wider than the frame and the
  // small sigma a reduced-resolution preview passes.
  for (double sigma : {.1, .5, 6., 50.})
    for (double gain : {0., 4., 20.}) {
      std::vector<float> flat(size_t(37) * 29 * 3, .6180339f);
      adr_high_frequency(flat.data(), 37, 29, sigma, gain);
      bool grey = true;
      for (float v : flat) grey &= v == .5f;
      check(grey, "flat frame is exactly 0.5");
    }
  std::vector<float> one(3, .3f);
  check(adr_high_frequency(nullptr, 1, 1, 6, 4) == -1, "null frame rejected");
  check(adr_high_frequency(one.data(), 0, 1, 6, 4) == -1, "empty frame rejected");
  check(adr_high_frequency(one.data(), 1, 1, NAN, 4) == -1, "NaN sigma rejected");
  check(adr_high_frequency(one.data(), 1, 1, 6, 4) == 0 && one[0] == .5f, "1x1 frame is mid grey");

  if (failures) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("high frequency view: matches the spec v1 golden fixture\n");
  return 0;
}
