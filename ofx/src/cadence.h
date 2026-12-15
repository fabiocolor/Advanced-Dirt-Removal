// Repeated frames: footage whose film frames were repeated to reach a higher
// frame rate (for example 16 or 18 fps film on a 24 fps timeline). The
// cleaning engine compares each frame with its neighbours, so a speck that
// appears on two identical neighbours looks like picture detail. With a
// cadence the plugin cleans the distinct film frames only, then gives every
// copy the cleaned picture of the first frame of its group, byte for byte.
//
// A Map describes the shot: the distinct frames ("virtual" frames, numbered
// from the first frame of the shot) and the shot frame each one is read from
// (the first frame of its group). The identity map leaves everything as it was.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace cadence {

enum Mode { Off = 0, Fixed = 1, Detect = 2 };

struct Map {
  int first = 0, last = -1;  // shot frame range (host times)
  std::vector<int> group;    // per shot frame: index of its distinct frame
  std::vector<int> starts;   // per distinct frame: its first shot frame (host time)
  bool identity() const { return starts.empty() || int(starts.size()) == last - first + 1; }
  int frames() const { return last - first + 1; }
  int count() const { return starts.empty() ? frames() : int(starts.size()); }
  bool contains(int t) const { return t >= first && t <= last; }
  // Distinct index of a shot frame.
  int index(int t) const { return group.empty() ? t - first : group[size_t(t - first)]; }
  // The shot frame whose picture every copy of t receives.
  int representative(int t) const { return starts.empty() ? t : starts[size_t(index(t))]; }
  // Virtual time (first + distinct index) <-> host time of its representative.
  int toVirtual(int t) const { return first + index(t); }
  int toHost(int v) const { return starts.empty() ? v : starts[size_t(v - first)]; }
  std::array<int, 2> virtualRange() const { return {first, first + count() - 1}; }
  // Shot frames covered by distinct frames [a, b] (virtual times).
  std::array<int, 2> hostSpan(int a, int b) const {
    a = std::max(a, first), b = std::min(b, first + count() - 1);
    if (starts.empty()) return {a, b};
    const int end = b - first + 1 < int(starts.size()) ? starts[size_t(b - first + 1)] - 1 : last;
    return {starts[size_t(a - first)], end};
  }
  // Group sizes, in order.
  std::vector<int> runs() const {
    std::vector<int> out;
    for (size_t k = 0; k < starts.size(); ++k)
      out.push_back((k + 1 < starts.size() ? starts[k + 1] : last + 1) - starts[k]);
    return out;
  }
  // Stable text identifying the grouping (part of cache keys).
  std::string signature() const {
    if (identity()) return "none";
    uint64_t h = 1469598103934665603ull;  // FNV-1a over the group sizes
    for (int r : runs()) { h ^= uint64_t(r); h *= 1099511628211ull; }
    std::ostringstream s;
    s << count() << '/' << frames() << ':' << std::hex << h;
    return s.str();
  }
  // Short human summary for the log: "48 distinct of 72 frames; groups 2,1,2,1,...".
  std::string summary(size_t shown = 24) const {
    std::ostringstream s;
    s << count() << " distinct of " << frames() << " frames";
    if (identity()) return s.str() + "; no repeats";
    const auto r = runs();
    s << "; groups ";
    for (size_t k = 0; k < r.size() && k < shown; ++k) s << (k ? "," : "") << r[k];
    if (r.size() > shown) s << ",...";
    return s.str();
  }
};

inline Map fromStarts(int first, int last, const std::vector<int>& starts) {
  Map m;
  m.first = first, m.last = last;
  if (int(starts.size()) == last - first + 1) return m;  // nothing repeats
  m.starts = starts;
  m.group.resize(size_t(last - first + 1));
  for (size_t k = 0, g = 0; k < m.group.size(); ++k) {
    if (g + 1 < starts.size() && first + int(k) == starts[g + 1]) ++g;
    m.group[k] = int(g);
  }
  return m;
}

inline Map identity(int first, int last) { Map m; m.first = first, m.last = last; return m; }

// Every film frame repeated n times. phase: the shot frame (0-based) where
// the first complete group starts; the frames before it are the end of a
// film frame that began before the shot.
inline Map fixed(int first, int last, int n, int phase) {
  if (n < 1 || n > 16 || last < first) throw std::invalid_argument("invalid repeat count");
  phase = ((phase % n) + n) % n;
  std::vector<int> starts;
  for (int k = 0; k <= last - first; ++k)
    if (k == 0 || (k - phase) % n == 0) starts.push_back(first + k);
  return fromStarts(first, last, starts);
}

// Mean absolute difference of two packed RGB frames over every second pixel
// of every second row (values as delivered, all three channels).
inline double difference(const float* a, const float* b, int w, int h) {
  double sum = 0;
  size_t n = 0;
  for (int y = 0; y < h; y += 2) {
    double row = 0;
    const float *p = a + size_t(y) * w * 3, *q = b + size_t(y) * w * 3;
    for (int x = 0; x < w; x += 2)
      for (int c = 0; c < 3; ++c) row += std::fabs(double(p[x * 3 + c]) - double(q[x * 3 + c]));
    sum += row;
    n += size_t((w + 1) / 2) * 3;
  }
  return n ? sum / double(n) : 0;
}

// Automatic repeat threshold from the differences between neighbouring
// frames. Repeats differ by far less than distinct frames (an exact copy by
// nothing; a re-encoded copy by compression noise; a new film frame by at
// least its new grain). Split the sorted differences at the largest ratio
// between neighbours, keeping at least a ninth of the transitions as new
// frames (up to eight copies of each frame, matching the fixed repeat range)
// so that cuts and flashes never become the split, and capping the copy side
// below quiet-shot motion/grain so a cut from a quiet scene to a busy one
// never freezes the quiet shot. Returns a negative value when nothing repeats.
inline double automaticThreshold(std::vector<double> d) {
  if (d.empty()) return -1;
  std::sort(d.begin(), d.end());
  const size_t m = d.size(), minimumNew = std::max<size_t>(1, m / 9);
  const double floor = 1e-4;
  double best = 0, threshold = -1;
  for (size_t s = 1; s + minimumNew <= m; ++s) {
    const double lo = std::max(d[s - 1], floor), hi = std::max(d[s], floor);
    const double ratio = hi / lo;
    if (ratio >= 4 && ratio > best && d[s - 1] < 0.0025) best = ratio, threshold = std::sqrt(lo * hi);
  }
  if (threshold < 0 && d.back() < 1e-6) return 1e-6;  // a still: every frame is the same picture
  return threshold;
}

// Groups from neighbour differences: diffs[k] compares shot frames k-1 and k
// (diffs[0] is unused). tolerance > 0: repeats differ by at most this mean
// difference (percent of full range); 0: automatic. The returned threshold is a fraction.
inline Map detect(int first, int last, const std::vector<double>& diffs, double tolerancePercent, double* used = nullptr) {
  const int n = last - first + 1;
  if (n < 1 || int(diffs.size()) != n) throw std::invalid_argument("invalid repeat detection input");
  const double threshold = tolerancePercent > 0 ? tolerancePercent / 100.0 : automaticThreshold(std::vector<double>(diffs.begin() + 1, diffs.end()));
  if (used) *used = threshold;
  std::vector<int> starts{first};
  for (int k = 1; k < n; ++k)
    if (!(diffs[size_t(k)] <= threshold)) starts.push_back(first + k);
  return fromStarts(first, last, starts);
}

}  // namespace cadence
