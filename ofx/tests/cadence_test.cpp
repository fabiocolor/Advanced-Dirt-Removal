// Repeated-frame groupings (ofx/src/cadence.h): fixed counts with a phase,
// detection from neighbour differences, irregular 16 and 18 fps on 24 fps
// patterns, and the virtual (distinct frame) <-> shot frame mapping.
#include "../src/cadence.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const std::string& what) {
  if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what.c_str()); ++failures; }
}
std::string join(const std::vector<int>& v) {
  std::string s;
  for (size_t k = 0; k < v.size(); ++k) s += (k ? "," : "") + std::to_string(v[k]);
  return s;
}
// Group sizes repeating `pattern` over n frames.
std::vector<int> expand(const std::vector<int>& pattern, int n) {
  std::vector<int> runs;
  for (int k = 0, total = 0; total < n; ++k) {
    const int r = std::min(pattern[size_t(k) % pattern.size()], n - total);
    runs.push_back(r);
    total += r;
  }
  return runs;
}
// Neighbour differences for a run pattern: copies ~noise, new frames ~grain.
std::vector<double> differences(const std::vector<int>& runs, double copy, double fresh, unsigned seed) {
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> jitter(0.7, 1.3);
  std::vector<double> d{0};
  for (size_t g = 0; g < runs.size(); ++g)
    for (int k = 0; k < runs[g]; ++k)
      if (g || k) d.push_back(k ? copy * jitter(rng) : fresh * jitter(rng));
  return d;
}
void consistent(const cadence::Map& m, const std::string& name) {
  const auto v = m.virtualRange();
  for (int t = m.first; t <= m.last; ++t) {
    const int r = m.representative(t);
    check(r <= t && m.representative(r) == r, name + ": representative of " + std::to_string(t));
    check(m.toHost(m.toVirtual(t)) == r, name + ": virtual round trip at " + std::to_string(t));
    check(m.toVirtual(t) >= v[0] && m.toVirtual(t) <= v[1], name + ": virtual range");
  }
  for (int x = v[0]; x <= v[1]; ++x) check(m.toVirtual(m.toHost(x)) == x, name + ": host round trip");
}
}  // namespace

int main() {
  // Off and a single frame.
  {
    auto m = cadence::identity(10, 20);
    check(m.identity() && m.count() == 11 && m.representative(15) == 15 && m.signature() == "none", "identity");
    consistent(m, "identity");
  }
  // Every 2 frames from frame 0: 0,0,1,1,...; phase 1: 0,1,1,2,2,...
  {
    auto m = cadence::fixed(100, 107, 2, 0);
    check(join(m.runs()) == "2,2,2,2", "fixed 2 phase 0: " + join(m.runs()));
    check(m.representative(101) == 100 && m.representative(103) == 102 && m.toVirtual(103) == 101, "fixed 2 mapping");
    consistent(m, "fixed 2");
    auto p = cadence::fixed(100, 107, 2, 1);
    check(join(p.runs()) == "1,2,2,2,1", "fixed 2 phase 1: " + join(p.runs()));
    auto q = cadence::fixed(0, 9, 3, 2);
    check(join(q.runs()) == "2,3,3,2", "fixed 3 phase 2: " + join(q.runs()));
    consistent(q, "fixed 3 phase 2");
    check(m.signature() != p.signature(), "signatures differ with the phase");
    auto span = m.hostSpan(101, 102);
    check(span[0] == 102 && span[1] == 105, "host span");
  }
  // Detection: exact copies (difference 0) of 16 fps on 24 (2,1) and 18 on 24 (2,1,1),
  // re-encoded copies (small noise), every 2 (12 on 24) and every 3 (8 on 24).
  struct Case { const char* name; std::vector<int> pattern; double copy; };
  const Case cases[] = {
    {"16 on 24 exact", {2, 1}, 0},
    {"18 on 24 exact", {2, 1, 1}, 0},
    {"16 on 24 noisy copies", {2, 1}, 0.0006},
    {"18 on 24 noisy copies", {2, 1, 1}, 0.0008},
    {"mixed optical holds", {1, 2, 3, 4, 1}, 0.0008},
    {"12 on 24", {2}, 0},
    {"8 on 24", {3}, 0.0004},
    {"6x optical hold", {6}, 0.0004},
    {"8x optical hold", {8}, 0.0004},
    {"18 on 24 offset", {1, 2, 1}, 0},
  };
  unsigned seed = 1;
  for (const auto& c : cases) {
    const int n = 96;
    const auto runs = expand(c.pattern, n);
    const auto d = differences(runs, c.copy, 0.02, seed++);
    double used = 0;
    const auto m = cadence::detect(0, n - 1, d, 0, &used);
    check(join(m.runs()) == join(runs), std::string(c.name) + ": found " + join(m.runs()) + " expected " + join(runs));
    consistent(m, c.name);
  }
  // No repeats: grain everywhere, plus a cut and a flash (much larger differences).
  {
    std::vector<int> ones(120, 1);
    auto d = differences(ones, 0, 0.02, 99);
    d[40] = 0.3, d[80] = 0.12, d[81] = 0.12;
    const auto m = cadence::detect(0, 119, d, 0);
    check(m.identity(), "no repeats stays identity: " + m.summary());
  }
  // No repeats: hard cut from a quiet low-motion shot to a bright moving shot must stay identity.
  {
    std::vector<double> d(48, 0.0);
    for (int k = 1; k < 24; ++k) d[size_t(k)] = 0.004 + 0.0001 * (k % 5);
    d[24] = 0.25;
    for (int k = 25; k < 48; ++k) d[size_t(k)] = 0.035 + 0.001 * (k % 5);
    const auto m = cadence::detect(0, 47, d, 0);
    check(m.identity(), "quiet-to-bright cut stays identity: " + m.summary());
  }
  // Short 6x and 8x optical holds (only 3 distinct frames) still detect automatically.
  {
    for (int hold : {6, 8}) {
      const int n = hold * 3;
      const auto runs = expand({hold}, n);
      const auto d = differences(runs, 0.0, 0.02, unsigned(hold));
      const auto m = cadence::detect(0, n - 1, d, 0);
      check(join(m.runs()) == join(runs), "short " + std::to_string(hold) + "x hold: found " + join(m.runs()));
      consistent(m, "short hold");
    }
  }
  // Mixed exact-zero and sub-LSB compressed copies (e.g. H.264 skip frame alongside noisy copies)
  // must split between copies and fresh frames rather than between 0.0 and sub-LSB noise.
  {
    const auto runs = expand({2, 1, 1}, 36);
    auto d = differences(runs, 0.0002, 0.015, 42);
    d[1] = 0.0;  // one exact-zero skip-frame copy
    const auto m = cadence::detect(0, 35, d, 0);
    check(join(m.runs()) == join(runs), "mixed zero and noisy copies: found " + join(m.runs()));
    consistent(m, "mixed zero and noisy copies");
  }
  // A still (every difference ~0): one picture.
  {
    std::vector<double> d(30, 0.0);
    check(cadence::detect(0, 29, d, 0).count() == 1, "still");
  }
  // Explicit tolerance (percent of full range).
  {
    const auto runs = expand({2, 1}, 30);
    auto d = differences(runs, 0.004, 0.01, 7);  // copies too noisy for the automatic split
    check(join(cadence::detect(0, 29, d, 0.6).runs()) == join(runs), "tolerance");
  }
  // Frame difference measure.
  {
    std::vector<float> a(300 * 200 * 3, 0.5f), b = a;
    check(cadence::difference(a.data(), b.data(), 300, 200) == 0, "identical frames");
    for (auto& x : b) x += 0.01f;
    const double v = cadence::difference(a.data(), b.data(), 300, 200);
    check(v > 0.0099 && v < 0.0101, "uniform difference");
  }
  if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
  std::puts("cadence: all checks passed");
  return 0;
}
