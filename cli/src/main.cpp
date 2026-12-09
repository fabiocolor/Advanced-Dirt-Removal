// adr: Advanced Dirt Removal on the command line, without an OFX host.
//
// Reads DPX/OpenEXR sequences (or single frames), cleans the requested frames
// with their neighbours as temporal context, and writes only those frames to an
// output folder. Every plugin control is available under the plugin's own
// name; the result is the plugin's result (see docs/CLI.md for the parity
// checks). A JSON summary describes the run for scripts and agents.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../../engine/tools/sha256.h"
#include "../../ofx/src/paint.h"
#include "adr/adr.h"
#include "controls.h"
#include "image_io.h"
#include "json.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#ifndef ADR_CLI_VERSION
#define ADR_CLI_VERSION "dev"
#endif
#ifndef ADR_CLI_DEFAULT_MODEL
#define ADR_CLI_DEFAULT_MODEL ""
#endif

namespace fs = std::filesystem;
using namespace adrcli;

namespace {

// ------------------------------------------------------------------ exit codes
enum Exit {
  kOk = 0,
  kProcessing = 1,  // a frame failed while cleaning, finishing or writing
  kUsage = 2,       // bad arguments or control values
  kInput = 3,       // input frames, masks or strokes missing, unreadable or inconsistent
  kOutput = 4,      // output refused (would overwrite input, input folder, existing files) or not writable
  kEngine = 5,      // no usable GPU/CPU backend, or the recovery model is unavailable
};

struct Failure : std::runtime_error {
  int code;
  std::string kind;
  Failure(int c, std::string k, const std::string& m) : std::runtime_error(m), code(c), kind(std::move(k)) {}
};
[[noreturn]] void usage_error(const std::string& m) { throw Failure(kUsage, "usage", m); }
[[noreturn]] void input_error(const std::string& m) { throw Failure(kInput, "input", m); }
[[noreturn]] void output_error(const std::string& m) { throw Failure(kOutput, "output", m); }

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
double ms_since(double t0) { return (now() - t0) * 1000.0; }

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
std::string slug(const std::string& s) {
  std::string out;
  for (char c : lower(s)) out += (c == ' ' || c == '-') ? '_' : c;
  return out;
}

// ------------------------------------------------------------------ controls
struct Values {
  std::map<std::string, double> v;  // every control, by plugin name
  std::set<std::string> changed;
  Values() {
    for (auto& c : controls()) v[c.name] = c.initial;
  }
  int i(const std::string& n) const { return int(v.at(n)); }
  double d(const std::string& n) const { return v.at(n); }
};

double parse_number(const std::string& name, const std::string& text) {
  const char* s = text.c_str();
  char* end = nullptr;
  const double v = std::strtod(s, &end);
  if (end == s || *end || !std::isfinite(v)) usage_error("control " + name + ": '" + text + "' is not a number");
  return v;
}

void set_control(Values& values, const std::string& raw_name, const std::string& text) {
  const std::string name = slug(raw_name);
  const Control* c = find_control(name);
  if (!c) usage_error("unknown control '" + raw_name + "' (run 'adr params' for the list)");
  double v = 0;
  const std::string t = lower(text);
  if (c->kind == Kind::Bool) {
    if (t == "1" || t == "on" || t == "true" || t == "yes") v = 1;
    else if (t == "0" || t == "off" || t == "false" || t == "no") v = 0;
    else usage_error("control " + name + ": expected on/off, true/false or 1/0, got '" + text + "'");
  } else if (c->kind == Kind::Choice) {
    bool found = false;
    for (size_t k = 0; k < c->choices.size(); ++k) {
      const std::string label = slug(c->choices[k]);
      if (slug(t) == label || std::to_string(k) == t || (name == "mask_mode" && k == 1 && t == "spanish")) {
        v = double(k);
        found = true;
      }
    }
    if (!found) {
      std::string list;
      for (size_t k = 0; k < c->choices.size(); ++k) list += std::string(k ? ", " : "") + std::to_string(k) + " " + c->choices[k];
      usage_error("control " + name + ": '" + text + "' is not one of " + list);
    }
  } else {
    v = parse_number(name, text);
    if (c->kind == Kind::Int && v != std::floor(v)) usage_error("control " + name + " takes a whole number");
    if (v < c->minimum || v > c->maximum) {
      std::ostringstream m;
      m << "control " << name << " = " << text << " is outside " << c->minimum << ".." << c->maximum;
      usage_error(m.str());
    }
  }
  values.v[name] = v;
  if (v != c->initial) values.changed.insert(name);
  else values.changed.erase(name);
}

adr_controls engine_controls(const Values& values, std::string& identity) {
  adr_controls c;
  adr_controls_default(&c);
  c.enabled = values.i("enabled");
  c.mode = values.i("analyse");
  c.remove_dark = values.i("remove_dark");
  c.remove_light = values.i("remove_light");
  c.repair_amount = float(values.d("repair_amount"));  // the engine evaluates controls in float32, as the plugin
  c.analysis_detail = float(values.d("analysis_detail"));
  c.sensitivity = float(values.d("sensitivity"));
  c.extra_sensitivity = values.i("extra_sensitivity");
  c.motion_guard = float(values.d("motion_guard"));
  c.shot_changes = values.i("shot_changes");
  c.shot_guard = float(values.d("shot_guard"));
  c.blend_repairs = values.i("blend_repairs");
  c.blend_amount = float(values.d("blend_amount"));
  c.extended_range = values.i("extended_range");
  c.flash_guard = values.i("flash_guard");
  c.limit_spot_size = values.i("limit_spot_size");
  c.largest_spot = values.i("largest_spot");
  if (values.i("encoding") == 1) c.extended_range = 1;  // Cineon is cleaned as extended-range linear
  std::ostringstream id;
  id << "enabled=" << c.enabled << ";mode=" << c.mode << ";sens=" << c.sensitivity;
  identity = id.str();
  return c;
}

Json control_value_json(const Control& c, double v) {
  if (c.kind == Kind::Bool) return Json(v != 0);
  if (c.kind == Kind::Choice) return Json(c.choices[size_t(v)]);
  if (c.kind == Kind::Int) return Json(int(v));
  return Json(v);
}

Json controls_json(const Values* values) {
  Json list = Json::array();
  for (auto& c : controls()) {
    Json j = Json::object();
    j["name"] = c.name;
    j["label"] = c.label;
    j["type"] = c.kind == Kind::Bool ? "bool" : c.kind == Kind::Choice ? "choice" : c.kind == Kind::Int ? "int" : "double";
    j["group"] = c.group;
    j["default"] = control_value_json(c, c.initial);
    if (c.kind == Kind::Int || c.kind == Kind::Double) {
      j["min"] = c.minimum;
      j["max"] = c.maximum;
    }
    if (c.kind == Kind::Choice) {
      Json ch = Json::array();
      for (auto* s : c.choices) ch.push(s);
      j["choices"] = ch;
    }
    if (values) j["value"] = control_value_json(c, values->d(c.name));
    j["hint"] = c.hint;
    list.push(j);
  }
  return list;
}

// ------------------------------------------------------------------ sequences
struct Sequence {
  std::string spec;          // as given
  std::string pattern;       // resolved printf-style pattern (or the single file)
  std::map<int, std::string> files;  // frame number -> path
  bool single = false;
  bool from_file = false;    // given as one file of a numbered sequence
  int file_frame = 0;        // that file's frame number
};

bool image_extension(const fs::path& p) {
  const std::string e = lower(p.extension().string());
  return e == ".dpx" || e == ".exr";
}
bool mask_extension(const fs::path& p) {
  const std::string e = lower(p.extension().string());
  return e == ".dpx" || e == ".exr" || e == ".pgm" || e == ".ppm";
}

// Splits a file name at its last run of digits: prefix, digits, suffix.
bool split_frame(const std::string& name, std::string& prefix, std::string& digits, std::string& suffix) {
  const size_t dot = name.find_last_of('.');
  const size_t stem_end = dot == std::string::npos ? name.size() : dot;
  size_t end = stem_end;
  while (end > 0 && !std::isdigit(static_cast<unsigned char>(name[end - 1]))) --end;
  if (end == 0) return false;
  size_t start = end;
  while (start > 0 && std::isdigit(static_cast<unsigned char>(name[start - 1]))) --start;
  prefix = name.substr(0, start);
  digits = name.substr(start, end - start);
  suffix = name.substr(end);
  return true;
}

std::string printf_pattern(const std::string& prefix, size_t digits, bool padded, const std::string& suffix) {
  return prefix + (padded ? "%0" + std::to_string(digits) + "d" : std::string("%d")) + suffix;
}

// Files in dir named prefix + number + suffix (exactly `digits` digits when padded).
std::map<int, std::string> scan(const fs::path& dir, const std::string& prefix, const std::string& suffix, size_t digits,
                                bool padded, bool masks) {
  std::map<int, std::string> out;
  std::error_code ec;
  for (auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::string name = entry.path().filename().string();
    if (name.size() <= prefix.size() + suffix.size()) continue;
    if (name.compare(0, prefix.size(), prefix) || name.compare(name.size() - suffix.size(), suffix.size(), suffix)) continue;
    const std::string mid = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (mid.empty() || mid.size() > 9 || !std::all_of(mid.begin(), mid.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) continue;
    // As printf: %04d writes at least 4 digits (0042, 1001, 86944).
    if (padded && (mid.size() < digits || (mid.size() > digits && mid[0] == '0'))) continue;
    if (!padded && mid.size() > 1 && mid[0] == '0') continue;
    if (!(masks ? mask_extension(entry.path()) : image_extension(entry.path()))) continue;
    out[std::stoi(mid)] = entry.path().string();
  }
  if (ec) input_error("cannot list " + dir.string() + ": " + ec.message());
  return out;
}

Sequence discover(const std::string& spec, bool single, bool masks) {
  Sequence s;
  s.spec = spec;
  fs::path p(spec);
  std::error_code ec;
  const std::string name = p.filename().string();
  const size_t pct = name.find('%'), hash = name.find('#');
  if (pct != std::string::npos || hash != std::string::npos) {
    // Pattern: name.%08d.dpx, name.%d.exr or name.####.dpx
    std::string prefix, suffix;
    size_t digits = 0;
    bool padded = false;
    if (pct != std::string::npos) {
      size_t k = pct + 1;
      std::string width;
      while (k < name.size() && std::isdigit(static_cast<unsigned char>(name[k]))) width += name[k++];
      if (k >= name.size() || name[k] != 'd') usage_error("pattern " + spec + ": use %d or %0Nd for the frame number");
      prefix = name.substr(0, pct);
      suffix = name.substr(k + 1);
      if (!width.empty()) {
        digits = size_t(std::stoi(width));
        padded = width[0] == '0' || digits > 1;
      }
    } else {
      size_t k = hash;
      while (k < name.size() && name[k] == '#') ++k;
      prefix = name.substr(0, hash);
      suffix = name.substr(k);
      digits = k - hash;
      padded = digits > 1;
    }
    const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
    if (!fs::is_directory(dir, ec)) input_error("folder not found: " + dir.string());
    s.files = scan(dir, prefix, suffix, digits, padded, masks);
    s.pattern = (dir / printf_pattern(prefix, digits, padded, suffix)).string();
    if (s.files.empty()) input_error("no frames match " + spec);
    return s;
  }
  if (fs::is_directory(p, ec)) {
    // A folder: the one image sequence in it.
    std::map<std::string, std::map<int, std::string>> groups;
    std::map<std::string, std::string> patterns;
    for (auto& entry : fs::directory_iterator(p, ec)) {
      if (!entry.is_regular_file(ec) || !(masks ? mask_extension(entry.path()) : image_extension(entry.path()))) continue;
      std::string prefix, digits, suffix;
      const std::string fname = entry.path().filename().string();
      if (!split_frame(fname, prefix, digits, suffix)) continue;
      const bool padded = digits.size() > 1 && digits[0] == '0';
      const std::string key = prefix + "\x01" + suffix + "\x01" + (padded ? std::to_string(digits.size()) : std::string("*"));
      groups[key][std::stoi(digits)] = entry.path().string();
      patterns[key] = (p / printf_pattern(prefix, digits.size(), padded || groups[key].size() == 1 ? digits.size() > 1 : false, suffix)).string();
    }
    // Same prefix/suffix with and without padding (frames 8, 9, 10...): merge the fixed-width group into the unpadded one.
    if (groups.empty()) input_error("no DPX or OpenEXR frames in " + spec);
    if (groups.size() > 1) {
      std::string list;
      for (auto& g : patterns) list += "\n  " + g.second + " (" + std::to_string(groups[g.first].size()) + " frames)";
      input_error("several image sequences in " + spec + "; give one as a pattern:" + list);
    }
    s.files = groups.begin()->second;
    s.pattern = patterns.begin()->second;
    return s;
  }
  if (!fs::is_regular_file(p, ec)) input_error("input not found: " + spec);
  std::string prefix, digits, suffix;
  if (single || !split_frame(name, prefix, digits, suffix)) {
    s.single = true;
    s.files[digits.empty() ? 0 : std::stoi(digits)] = p.string();
    s.pattern = p.string();
    return s;
  }
  const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  const bool padded = digits.size() > 1 && digits[0] == '0';
  s.files = scan(dir, prefix, suffix, digits.size(), padded || digits.size() > 1, masks);
  if (s.files.empty()) s.files[std::stoi(digits)] = p.string();
  s.from_file = true;
  s.file_frame = std::stoi(digits);
  s.pattern = (dir / printf_pattern(prefix, digits.size(), digits.size() > 1, suffix)).string();
  return s;
}

std::vector<int> parse_frames(const std::string& spec) {
  std::vector<int> out;
  std::stringstream ss(spec);
  std::string part;
  while (std::getline(ss, part, ',')) {
    if (part.empty()) continue;
    const size_t dash = part.find('-', 1);
    char* end = nullptr;
    const long a = std::strtol(part.c_str(), &end, 10);
    if (end == part.c_str()) usage_error("--frames: cannot read '" + part + "'");
    long b = a;
    if (dash != std::string::npos) {
      const char* s2 = part.c_str() + dash + 1;
      b = std::strtol(s2, &end, 10);
      if (end == s2) usage_error("--frames: cannot read '" + part + "'");
    }
    if (*end) usage_error("--frames: cannot read '" + part + "'");
    if (b < a) usage_error("--frames: range " + part + " runs backwards");
    if (b - a > 10000000) usage_error("--frames: range too long");
    for (long f = a; f <= b; ++f) out.push_back(int(f));
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  if (out.empty()) usage_error("--frames: no frames given");
  return out;
}

// ------------------------------------------------------------------ boxes and strokes
paint::Document boxes_document(const std::string& path, int w, int h) {
  std::ifstream in(path, std::ios::binary);
  if (!in) input_error("cannot open boxes file " + path);
  std::stringstream buffer;
  buffer << in.rdbuf();
  const std::string text = buffer.str();
  Json root;
  try {
    root = JsonParser(text).parse();
  } catch (const std::exception& e) {
    input_error(path + ": " + e.what());
  }
  paint::Document doc;
  doc.width = w;
  doc.height = h;
  auto number = [&](const Json& o, const char* key, double fallback, bool required) {
    const Json* v = o.find(key);
    if (!v) {
      if (required) input_error(path + ": a box needs \"" + key + "\"");
      return fallback;
    }
    if (!v->is_number()) input_error(path + ": \"" + key + "\" must be a number");
    return v->n;
  };
  auto add = [&](const Json& b, int first, int last) {
    if (b.type != Json::Object) input_error(path + ": each box is an object");
    paint::Stroke s;
    s.id = doc.nextId++;
    s.first = first;
    s.last = last;
    s.softness = number(b, "softness", 0, false);
    s.opacity = number(b, "opacity", 1, false);
    if (const Json* e = b.find("erase")) s.erase = e->type == Json::Bool && e->b;
    if (const Json* pts = b.find("points")) {
      // A brush stroke: points [[x,y],...] in pixels, round or square brush of the given diameter.
      if (pts->type != Json::Array || pts->a.empty()) input_error(path + ": \"points\" must be a list of [x, y]");
      s.diameter = number(b, "diameter", 20, false);
      const Json* shape = b.find("shape");
      s.shape = shape && shape->type == Json::String && lower(shape->s) == "square" ? paint::Shape::Square : paint::Shape::Round;
      for (auto& p : pts->a) {
        if (p.type != Json::Array || p.a.size() < 2 || !p.a[0].is_number() || !p.a[1].is_number())
          input_error(path + ": each point is [x, y] in pixels");
        s.points.push_back({p.a[0].n / w, 1.0 - p.a[1].n / h, p.a.size() > 2 && p.a[2].is_number() ? p.a[2].n : 1.0});
      }
    } else {
      // A box: x, y (top-left corner, pixels, y down), w, h.
      const double x = number(b, "x", 0, true), y = number(b, "y", 0, true);
      const double bw = number(b, "w", 0, true), bh = number(b, "h", 0, true);
      if (!(bw > 0 && bh > 0)) input_error(path + ": box width and height must be positive");
      s.shape = paint::Shape::Rectangle;
      s.diameter = 80;
      s.points = {{x / w, 1.0 - y / h, 1}, {(x + bw) / w, 1.0 - (y + bh) / h, 1}};
    }
    doc.strokes.push_back(std::move(s));
  };
  auto frames_of = [&](const Json& b, int& first, int& last) {
    if (const Json* f = b.find("frame")) {
      if (!f->is_number()) input_error(path + ": \"frame\" must be a number");
      first = last = int(f->n);
      return true;
    }
    const Json* a = b.find("first");
    const Json* z = b.find("last");
    if (a && z && a->is_number() && z->is_number()) {
      first = int(a->n);
      last = int(z->n);
      return true;
    }
    return false;
  };
  const Json* frames = root.type == Json::Object ? root.find("frames") : nullptr;
  if (frames && frames->type == Json::Object) {
    // {"frames": {"86945": [box, ...], ...}}
    for (auto& kv : frames->o) {
      char* end = nullptr;
      const long f = std::strtol(kv.first.c_str(), &end, 10);
      if (end == kv.first.c_str() || *end) input_error(path + ": frame key '" + kv.first + "' is not a number");
      if (kv.second.type != Json::Array) input_error(path + ": frame " + kv.first + " needs a list of boxes");
      for (auto& b : kv.second.a) add(b, int(f), int(f));
    }
  } else {
    // [{"frame": 86945, "x": ..}, {"first": 10, "last": 12, ...}] or {"boxes": [...]}
    const Json* list = root.type == Json::Array ? &root : root.find("boxes");
    if (!list || list->type != Json::Array) input_error(path + ": expected {\"frames\": {...}}, {\"boxes\": [...]} or a list of boxes");
    for (auto& b : list->a) {
      int first = 0, last = 0;
      if (!frames_of(b, first, last)) input_error(path + ": each box needs \"frame\" (or \"first\" and \"last\")");
      add(b, first, last);
    }
  }
  try {
    paint::validate(doc);
  } catch (const std::exception&) {
    input_error(path + ": invalid boxes (softness and opacity 0..1, diameter 1..32768, coordinates within the frame's range)");
  }
  return doc;
}

// ------------------------------------------------------------------ frames
struct Frame {
  ImageInfo info;
  std::vector<float> rgb;    // width*height*3
  std::vector<float> alpha;  // width*height when the file has alpha
  double read_ms = 0;
};
using FramePtr = std::shared_ptr<const Frame>;

FramePtr load_frame(const std::string& path) {
  const double t0 = now();
  Image im = read_image(path);
  auto f = std::make_shared<Frame>();
  f->info = im.info;
  const int w = im.info.width, h = im.info.height, ch = im.info.channels;
  const size_t n = size_t(w) * h;
  f->rgb.resize(n * 3);
  if (ch == 4) f->alpha.resize(n);
  for (size_t k = 0; k < n; ++k) {
    if (ch == 1) {
      f->rgb[k * 3] = f->rgb[k * 3 + 1] = f->rgb[k * 3 + 2] = im.pixels[k];
    } else {
      for (int c = 0; c < 3; ++c) f->rgb[k * 3 + c] = im.pixels[k * size_t(ch) + c];
      if (ch == 4) f->alpha[k] = im.pixels[k * 4 + 3];
    }
  }
  for (float v : f->rgb)
    if (!std::isfinite(v)) throw std::runtime_error(path + ": contains NaN or infinity; Advanced Dirt Removal requires finite RGB input");
  f->read_ms = ms_since(t0);
  return f;
}

// Decodes frames on worker threads ahead of the engine; bounded by explicit eviction.
class FrameCache {
 public:
  explicit FrameCache(const std::map<int, std::string>& files) : files_(files) {}
  FramePtr get(int f) {
    std::shared_future<FramePtr> fut;
    {
      std::lock_guard<std::mutex> g(m_);
      auto it = jobs_.find(f);
      if (it == jobs_.end()) it = jobs_.emplace(f, launch(f)).first;
      fut = it->second;
    }
    return fut.get();
  }
  void prefetch(int f) {
    if (!files_.count(f)) return;
    std::lock_guard<std::mutex> g(m_);
    if (!jobs_.count(f) && jobs_.size() < 12) jobs_.emplace(f, launch(f));
  }
  void evict_below(int f) {
    std::lock_guard<std::mutex> g(m_);
    for (auto it = jobs_.begin(); it != jobs_.end() && it->first < f;) {
      it->second.wait();
      it = jobs_.erase(it);
    }
  }
  void evict_outside(int lo, int hi) {
    std::lock_guard<std::mutex> g(m_);
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      if (it->first < lo || it->first > hi) {
        it->second.wait();
        it = jobs_.erase(it);
      } else {
        ++it;
      }
    }
  }
  ~FrameCache() {
    for (auto& j : jobs_) j.second.wait();
  }

 private:
  std::shared_future<FramePtr> launch(int f) {
    auto it = files_.find(f);
    if (it == files_.end()) {
      std::promise<FramePtr> p;
      p.set_exception(std::make_exception_ptr(Failure(kInput, "input", "frame " + std::to_string(f) + " is missing")));
      return p.get_future().share();
    }
    const std::string path = it->second;
    return std::async(std::launch::async, [path] { return load_frame(path); }).share();
  }
  const std::map<int, std::string>& files_;
  std::map<int, std::shared_future<FramePtr>> jobs_;
  std::mutex m_;
};

// ------------------------------------------------------------------ options
struct Options {
  std::string input, output, json_path, output_pattern, mask, paint_file, boxes_file, recovery_model, backend = "auto",
      format = "same", dpx_bits = "same", exr_type = "same", exr_compression = "same", spanish_route = "auto",
      reciprocal_table, frames, clip;
  int warmup = 8;  // -1: from the clip's first frame
  int mask_offset = 0, paint_offset = 0;
  bool single = false, dry_run = false, overwrite = false, quiet = false, hash = true, save_maps = false;
  std::string maps_dir, export_strokes;
  Values values;
  std::vector<std::string> argv;
};

const char* kHelp = R"(adr - Advanced Dirt Removal without an OFX host

USAGE
  adr clean -i INPUT -o OUTPUT_DIR [options]      clean frames (the default command)
  adr info  -i INPUT [--frames A-B]               describe an input sequence as JSON
  adr params                                      every control as JSON (name, type, default, range)
  adr version                                     versions and available backends as JSON
  adr help                                        this text

INPUT (-i, --input)
  A folder holding one DPX or OpenEXR sequence; a pattern such as
  /scans/reel1.%08d.dpx or /scans/reel1.########.exr; or one file. A file that
  is part of a numbered sequence cleans that frame with its neighbours as
  temporal context; add --single to treat it as a one-frame clip.
  DPX: 8, 10 (filled, method A or B), 12 or 16 bit, RGB, RGBA or one channel,
  either byte order. OpenEXR: scanline, half/float/uint, uncompressed, RLE,
  ZIPS, ZIP or PIZ. Values are read as code / (2^bits - 1); OpenEXR as stored.

FRAMES
  --frames SPEC        frames to clean and write: 1001-1100, 1005, or 1001-1010,1050
                       (default: every frame of the sequence, or only the given
                       file's frame; the frames must have no gaps)
  --clip A-B           the shot's frame range (temporal context never reaches
                       outside it). Default: the run of consecutive frames on disk
                       around the requested frames.
  --warmup N|all       frames before the first requested frame fed for motion
                       history (default 8, as the plugin; 'all' starts at the clip's
                       first frame). Requested frames more than N apart are cleaned
                       in separate passes, as the plugin does after a seek.
  Neighbour frames are read for context (up to 3 after each frame, more with
  auto recovery) but only the requested frames are written.

OUTPUT
  -o, --output DIR     output folder (created if missing). Must not be the input
                       folder; input files are never overwritten.
  --output-pattern P   file names inside DIR, e.g. clean.%08d.exr
                       (default: the input file names)
  --overwrite          replace existing files in the output folder
  --format same|dpx|exr          output format (default same as input)
  --dpx-bits same|8|10|12|16     DPX bit depth (default same as input, else 10)
  --exr-type same|half|float     OpenEXR sample type (default same as input, else half)
  --exr-compression same|none|rle|zips|zip   (default same; PIZ input is written as ZIP)
  Same-format output keeps the input header: DPX keeps every header byte
  (timecode, frame position, film fields); OpenEXR keeps its attributes.
  Values outside the file's range are clipped for DPX (counted per frame);
  alpha is passed through from the input.

CONTROLS (same names, defaults and ranges as the OFX plugin; 'adr params')
  --set NAME=VALUE     any control; repeatable
  --NAME VALUE         the same, e.g. --sensitivity 0.9 --shot-changes skip
  --params FILE.json   controls from a JSON object {"sensitivity": 0.9, ...}
  Booleans take on/off, true/false or 1/0. Choices take the label (any case,
  spaces or dashes as underscores) or the index.
%CONTROLS%
  Cineon log (--encoding cineon_log) cleans in linear and puts the repair back
  in log, so untouched pixels keep their exact code values.

AUTO RECOVERY (neural-network recovery)
  --auto-recovery on [--recovery-confidence 0.8]
  --recovery-model PATH  the recovery model (default: $ADR_RECOVERY_MODEL, then
                       recovery-model.bin next to this program, then the source tree)
  --recovery-maps DIR  also save each frame's probability map as an 8-bit PGM
                       (0 = not repaired, else 1 + p * 254)

MANUAL MASKS (Recovery and Spanish dirt removal)
  --mask-mode recovery|spanish   (default recovery)
  --mask SPEC          mask image sequence (folder, pattern or file; DPX, OpenEXR,
                       PGM or PPM). Coverage is the alpha (RGBA) or the first
                       channel; RGBA red/alpha is the stroke colour (white gives
                       the original back, black keeps the repair). Matched by frame
                       number (--mask-offset N: mask frame = frame + N); frames
                       without a mask file have no mask. Other sizes are mapped by
                       position.
  --boxes FILE.json    rectangles (or brush strokes) per frame, in pixels with the
                       origin top left:
                         {"frames": {"1005": [{"x": 812, "y": 400, "w": 40, "h": 24}]}}
                         [{"frame": 1005, "x": 812, "y": 400, "w": 40, "h": 24},
                          {"first": 1006, "last": 1008, "x": 10, "y": 10, "w": 8, "h": 8,
                           "softness": 0.2, "opacity": 1, "erase": false},
                          {"frame": 1009, "points": [[100, 50], [140, 60]],
                           "diameter": 12, "shape": "round"}]
                       Boxes are the plugin's painted Rectangle strokes.
  --paint FILE         the plugin's own stroke document (its saved paint data)
  --paint-offset N     stroke frame = frame + N (for documents painted on host times)
  --export-strokes F   write the boxes/strokes as the plugin's stroke document
  --spanish-route auto|window|sequence
                       how Spanish frames are cleaned. window: each painted frame
                       alone from 8 frames before to 3 after, as the plugin does
                       in DaVinci Resolve; frames without strokes are copied
                       unchanged. sequence: one continuous pass, as with a Mask
                       input in other hosts. auto: window for --boxes/--paint,
                       sequence for --mask.
  Spanish dirt removal and auto recovery cannot be combined (as in the plugin).
  --mask cannot be combined with --boxes/--paint.

ENGINE
  --backend auto|metal|cuda|opencl|cpu[:index]   (default auto: GPUs first, then CPU)
  --reciprocal-table host|amd|intel   CPU backend: pin the reciprocal table so
                       machines with different CPUs give identical frames

RESULTS
  A JSON summary goes to stdout (or --json PATH; progress to stderr unless
  --quiet): inputs, every control value, frames processed, timings, backend,
  per-frame statistics and errors. Per frame: changed_pixels (any value
  differs from the source; cleaning moves untouched pixels by less than one
  10-bit code), repaired_pixels (change above the difference_threshold, 0.1%
  by default: real repairs), max_change, mask_pixels, spots_scored and
  recovery_matte_pixels (auto recovery), clipped_samples (DPX range) and
  output_sha256 (SHA-256 of the float32 RGB frame before it is written, the
  same measure the parity checks compare with the plugin).
  --no-hash            skip the per-frame SHA-256 (faster: after the cleaning itself it
                       is the largest per-frame cost)
  --dry-run            resolve inputs, frames, controls and output names, check
                       every header and the output folder, then stop (JSON plan,
                       nothing written, no GPU used)

EXIT CODES
  0 success   1 a frame failed (clean, finish or write)   2 bad arguments
  3 input missing/unreadable/inconsistent   4 output refused or not writable
  5 no usable backend or recovery model

EXAMPLES
  adr clean -i /scans/reel1 -o /out/reel1 --frames 1001-1100
  adr clean -i '/scans/reel1/reel1.%08d.dpx' -o /out --encoding cineon_log \
      --sensitivity 0.85 --auto-recovery on --json run.json
  adr clean -i /scans/reel1/reel1.00001005.dpx -o /out --mask-mode spanish \
      --boxes boxes.json
  adr clean -i /scans/shot -o /out --view red_difference --frames 1001-1010
)";

std::string help_text() {
  std::string text = kHelp;
  std::ostringstream c;
  std::string group;
  for (auto& k : controls()) {
    if (group != k.group) {
      group = k.group;
      c << "  [" << group << "]\n";
    }
    std::ostringstream range;
    if (k.kind == Kind::Bool) range << "on/off, default " << (k.initial ? "on" : "off");
    else if (k.kind == Kind::Choice) {
      for (size_t n = 0; n < k.choices.size(); ++n) range << (n ? " | " : "") << slug(k.choices[n]);
      range << ", default " << slug(k.choices[size_t(k.initial)]);
    } else range << k.minimum << ".." << k.maximum << ", default " << k.initial;
    std::string name = k.name;
    c << "    " << name << std::string(name.size() < 22 ? 22 - name.size() : 1, ' ') << range.str() << "\n";
  }
  const size_t at = text.find("%CONTROLS%\n");
  text.replace(at, 11, c.str());
  return text;
}

Options parse_args(int argc, char** argv, std::string& command) {
  Options o;
  for (int k = 0; k < argc; ++k) o.argv.push_back(argv[k]);
  int i = 1;
  command = "clean";
  if (argc > 1 && argv[1][0] != '-') {
    command = argv[1];
    i = 2;
  }
  for (; i < argc; ++i) {
    std::string a = argv[i];
    std::string inline_value;
    bool has_inline = false;
    if (a.rfind("--", 0) == 0) {
      const size_t eq = a.find('=');
      if (eq != std::string::npos && a.rfind("--set", 0) != 0) {
        inline_value = a.substr(eq + 1);
        a = a.substr(0, eq);
        has_inline = true;
      }
    }
    auto next = [&]() -> std::string {
      if (has_inline) return inline_value;
      if (i + 1 >= argc) usage_error("missing value for " + a);
      return argv[++i];
    };
    auto integer = [&](const std::string& v) {
      char* end = nullptr;
      const long x = std::strtol(v.c_str(), &end, 10);
      if (end == v.c_str() || *end) usage_error(a + ": expected a whole number, got '" + v + "'");
      return int(x);
    };
    if (a == "-h" || a == "--help") command = "help";
    else if (a == "--version") command = "version";
    else if (a == "-i" || a == "--input") o.input = next();
    else if (a == "-o" || a == "--output") o.output = next();
    else if (a == "--json") o.json_path = next();
    else if (a == "--frames") o.frames = next();
    else if (a == "--clip") o.clip = next();
    else if (a == "--warmup") {
      const std::string v = next();
      o.warmup = lower(v) == "all" ? -1 : integer(v);
      if (o.warmup < -1) usage_error("--warmup must be 0 or more, or 'all'");
    } else if (a == "--single") o.single = true;
    else if (a == "--dry-run") o.dry_run = true;
    else if (a == "--overwrite") o.overwrite = true;
    else if (a == "--quiet" || a == "-q") o.quiet = true;
    else if (a == "--no-hash") o.hash = false;
    else if (a == "--output-pattern") o.output_pattern = next();
    else if (a == "--format") o.format = lower(next());
    else if (a == "--dpx-bits") o.dpx_bits = lower(next());
    else if (a == "--exr-type") o.exr_type = lower(next());
    else if (a == "--exr-compression") o.exr_compression = lower(next());
    else if (a == "--mask") o.mask = next();
    else if (a == "--mask-offset") o.mask_offset = integer(next());
    else if (a == "--boxes") o.boxes_file = next();
    else if (a == "--paint") o.paint_file = next();
    else if (a == "--paint-offset") o.paint_offset = integer(next());
    else if (a == "--export-strokes") o.export_strokes = next();
    else if (a == "--spanish-route") o.spanish_route = lower(next());
    else if (a == "--recovery-model") o.recovery_model = next();
    else if (a == "--recovery-maps") { o.maps_dir = next(); o.save_maps = true; }
    else if (a == "--backend") o.backend = next();
    else if (a == "--reciprocal-table") o.reciprocal_table = lower(next());
    else if (a == "--set") {
      const std::string v = next();
      const std::string assignment = a.size() > 5 && a[5] == '=' ? a.substr(6) : v;
      const size_t eq = assignment.find('=');
      if (eq == std::string::npos) usage_error("--set expects NAME=VALUE");
      set_control(o.values, assignment.substr(0, eq), assignment.substr(eq + 1));
    } else if (a == "--params") {
      const std::string path = next();
      std::ifstream in(path, std::ios::binary);
      if (!in) usage_error("cannot open " + path);
      std::stringstream buffer;
      buffer << in.rdbuf();
      Json j;
      try {
        j = JsonParser(buffer.str()).parse();
      } catch (const std::exception& e) {
        usage_error(path + ": " + e.what());
      }
      if (j.type != Json::Object) usage_error(path + ": expected a JSON object of controls");
      for (auto& kv : j.o) {
        std::string v;
        if (kv.second.type == Json::Bool) v = kv.second.b ? "1" : "0";
        else if (kv.second.type == Json::Number) { std::ostringstream s; s.precision(17); s << kv.second.n; v = s.str(); }
        else if (kv.second.type == Json::String) v = kv.second.s;
        else usage_error(path + ": control " + kv.first + " needs a number, boolean or string");
        set_control(o.values, kv.first, v);
      }
    } else if (a.rfind("--", 0) == 0 && find_control(slug(a.substr(2)))) {
      set_control(o.values, a.substr(2), next());
    } else {
      usage_error("unknown argument '" + a + "' (adr help)");
    }
  }
  return o;
}

// ------------------------------------------------------------------ output naming and safety
fs::path canonical_or_absolute(const fs::path& p) {
  std::error_code ec;
  auto c = fs::weakly_canonical(p, ec);
  return ec ? fs::absolute(p) : c;
}

std::string format_frame(const std::string& pattern, int frame) {
  const size_t pct = pattern.find('%');
  if (pct == std::string::npos) return pattern;
  size_t k = pct + 1;
  std::string width;
  while (k < pattern.size() && std::isdigit(static_cast<unsigned char>(pattern[k]))) width += pattern[k++];
  char buf[32];
  if (width.empty()) std::snprintf(buf, sizeof buf, "%d", frame);
  else std::snprintf(buf, sizeof buf, "%0*d", std::stoi(width), frame);
  return pattern.substr(0, pct) + buf + pattern.substr(k + 1);
}

std::string hash_to_printf(const std::string& p) {
  const size_t hash = p.find('#');
  if (hash == std::string::npos) return p;
  size_t k = hash;
  while (k < p.size() && p[k] == '#') ++k;
  return p.substr(0, hash) + "%0" + std::to_string(k - hash) + "d" + p.substr(k);
}

// ------------------------------------------------------------------ the run
// How much a delivered frame differs from its source, counted on several threads (the counts and
// the maximum do not depend on how the frame is split).
struct ChangeStats {
  uint64_t repaired = 0, changed = 0;
  double max_change = 0;
};
ChangeStats change_stats(const float* out, const float* src, size_t pixels, float threshold) {
  const int n = int(std::max<size_t>(1, std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), pixels / 65536 + 1)));
  std::vector<ChangeStats> part(static_cast<size_t>(n));
  auto work = [&](int i) {
    ChangeStats& c = part[size_t(i)];
    const size_t a = pixels * size_t(i) / size_t(n), b = pixels * size_t(i + 1) / size_t(n);
    for (size_t k = a; k < b; ++k) {
      float d = 0;
      for (int ch = 0; ch < 3; ++ch) d = std::max(d, std::fabs(out[k * 3 + size_t(ch)] - src[k * 3 + size_t(ch)]));
      c.changed += d != 0;
      c.repaired += d > threshold;
      if (d > c.max_change) c.max_change = d;
    }
  };
  std::vector<std::thread> pool;
  for (int i = 1; i < n; ++i) pool.emplace_back(work, i);
  work(0);
  for (auto& t : pool) t.join();
  ChangeStats total;
  for (auto& c : part) {
    total.repaired += c.repaired;
    total.changed += c.changed;
    total.max_change = std::max(total.max_change, c.max_change);
  }
  return total;
}

struct FrameStats {
  int frame = 0;
  std::string status = "pending", route, source, output, error;
  double read_ms = 0, engine_ms = 0, recovery_ms = 0, finish_ms = 0, write_ms = 0, total_ms = 0;
  uint64_t repaired_pixels = 0, changed_pixels = 0, clipped_samples = 0, mask_pixels = 0, matte_pixels = 0;
  int spots_scored = -1;
  double max_change = 0;
  std::string sha;
};

Json stats_json(const FrameStats& s, uint64_t pixels) {
  Json j = Json::object();
  j["frame"] = s.frame;
  j["status"] = s.status;
  if (!s.route.empty()) j["route"] = s.route;
  j["source"] = s.source;
  if (!s.output.empty()) j["output"] = s.output;
  if (!s.error.empty()) j["error"] = s.error;
  if (s.status == "written") {
    Json t = Json::object();
    auto r = [](double v) { return std::round(v * 100) / 100; };
    t["read"] = r(s.read_ms);
    t["engine"] = r(s.engine_ms);
    if (s.spots_scored >= 0) t["recovery"] = r(s.recovery_ms);
    t["finish"] = r(s.finish_ms);
    t["write"] = r(s.write_ms);
    t["total"] = r(s.total_ms);
    j["ms"] = t;
    j["repaired_pixels"] = s.repaired_pixels;
    j["changed_pixels"] = s.changed_pixels;
    j["changed_fraction"] = pixels ? double(s.changed_pixels) / double(pixels) : 0.0;
    j["max_change"] = s.max_change;
    if (s.mask_pixels) j["mask_pixels"] = s.mask_pixels;
    if (s.spots_scored >= 0) {
      j["spots_scored"] = s.spots_scored;
      j["recovery_matte_pixels"] = s.matte_pixels;
    }
    j["clipped_samples"] = s.clipped_samples;
    if (!s.sha.empty()) j["output_sha256"] = s.sha;
  }
  return j;
}

// The running program's real file, with symbolic links resolved. argv[0] is only
// the name it was called by ("adr" when found on the PATH), so ask the system.
fs::path program_file(const std::string& argv0) {
  std::error_code ec;
#if defined(_WIN32)
  std::wstring buf(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
  if (n > 0 && n < buf.size()) return canonical_or_absolute(fs::path(buf.substr(0, n)));
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) == 0) return canonical_or_absolute(fs::path(buf.c_str()));
#else
  const fs::path self = fs::read_symlink("/proc/self/exe", ec);
  if (!ec) return self;
#endif
  return canonical_or_absolute(fs::path(argv0));
}

std::string model_path(const Options& o, const std::string& exe) {
  if (!o.recovery_model.empty()) return o.recovery_model;
  if (const char* m = std::getenv("ADR_RECOVERY_MODEL"); m && *m) return m;
  std::error_code ec;
  const fs::path dir = program_file(exe).parent_path();
  for (auto p : {dir / "recovery-model.bin", dir / ".." / "share" / "advanced-dirt-removal" / "recovery-model.bin"})
    if (fs::is_regular_file(p, ec)) return p.string();
  return ADR_CLI_DEFAULT_MODEL;
}

std::string file_sha256(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return "";
  adr_tools::Sha256 h;
  std::vector<char> buf(1 << 16);
  while (in) {
    in.read(buf.data(), std::streamsize(buf.size()));
    h.update(buf.data(), size_t(in.gcount()));
  }
  return h.hex();
}

struct Runner {
  Options& o;
  Json summary = Json::object();
  Json warnings = Json::array();
  std::vector<FrameStats> stats;
  bool progress;

  explicit Runner(Options& opts) : o(opts), progress(!opts.quiet) {}
  void note(const std::string& m) {
    if (progress) std::cerr << "adr: " << m << "\n";
  }
  void warn(const std::string& m) {
    warnings.push(m);
    if (progress) std::cerr << "adr: warning: " << m << "\n";
  }
  int run(const std::string& exe, bool info_only);
};

int Runner::run(const std::string& exe, bool info_only) {
  const double t_start = now();
  summary["tool"] = "adr";
  summary["version"] = ADR_CLI_VERSION;
  summary["engine"] = adr_version();
  summary["kernel_source_sha256"] = adr_kernel_source_sha256();
  Json args = Json::array();
  for (auto& a : o.argv) args.push(a);
  summary["command"] = args;
  summary["dry_run"] = o.dry_run;

  if (o.input.empty()) usage_error("no input: use -i INPUT (adr help)");
  if (!info_only && !o.dry_run && o.output.empty()) usage_error("no output folder: use -o DIR (adr help)");

  // ---- input sequence, clip and requested frames
  Sequence seq = discover(o.input, o.single, false);
  std::vector<int> targets;
  if (!o.frames.empty() && lower(o.frames) != "all") targets = parse_frames(o.frames);
  else if (seq.from_file && o.frames.empty()) targets.push_back(seq.file_frame);  // one file: that frame only
  else for (auto& kv : seq.files) targets.push_back(kv.first);
  for (int f : targets)
    if (!seq.files.count(f)) input_error("frame " + std::to_string(f) + " is not in " + seq.pattern);
  int clip_first, clip_last;
  if (!o.clip.empty()) {
    auto r = parse_frames(o.clip);
    clip_first = r.front();
    clip_last = r.back();
    if (targets.front() < clip_first || targets.back() > clip_last) usage_error("--frames must lie inside --clip");
    for (int f = clip_first; f <= clip_last; ++f)
      if (!seq.files.count(f)) input_error("frame " + std::to_string(f) + " of --clip " + o.clip + " is missing");
  } else {
    for (int f = targets.front(); f <= targets.back(); ++f)
      if (!seq.files.count(f))
        input_error("frame " + std::to_string(f) + " is missing between the requested frames " + std::to_string(targets.front()) +
                    " and " + std::to_string(targets.back()) + " (use --frames/--clip around the gap)");
    clip_first = targets.front();
    clip_last = targets.back();
    while (seq.files.count(clip_first - 1)) --clip_first;
    while (seq.files.count(clip_last + 1)) ++clip_last;
  }
  // Only the clip's frames take part.
  for (auto it = seq.files.begin(); it != seq.files.end();) it = it->first < clip_first || it->first > clip_last ? seq.files.erase(it) : std::next(it);

  ImageInfo first_info;
  try {
    first_info = read_info(seq.files.at(targets.front()));
  } catch (const std::exception& e) {
    input_error(e.what());
  }
  const int w = first_info.width, h = first_info.height;
  const uint64_t pixels = uint64_t(w) * h;
  Json input = Json::object();
  input["spec"] = o.input;
  input["pattern"] = seq.pattern;
  input["format"] = format_name(first_info.format);
  input["width"] = w;
  input["height"] = h;
  input["channels"] = first_info.channels;
  if (first_info.format == Format::Dpx) {
    input["dpx_bits"] = first_info.bits;
    input["dpx_byte_order"] = first_info.big_endian ? "big" : "little";
    input["dpx_transfer"] = first_info.transfer;
  } else if (first_info.format == Format::Exr) {
    input["exr_type"] = first_info.bits == 16 ? "half" : first_info.floating ? "float" : "uint";
    input["exr_compression"] = exr_compression_name(first_info.compression);
  }
  Json clip = Json::array();
  clip.push(clip_first);
  clip.push(clip_last);
  input["clip"] = clip;
  input["frames_requested"] = int(targets.size());
  input["first_frame"] = targets.front();
  input["last_frame"] = targets.back();
  summary["input"] = input;
  if (info_only) {
    Json frames = Json::array();
    int run_start = seq.files.begin()->first, prev = run_start - 1;
    for (auto& kv : seq.files) {
      if (kv.first != prev + 1) {
        Json r = Json::array(); r.push(run_start); r.push(prev); frames.push(r);
        run_start = kv.first;
      }
      prev = kv.first;
    }
    Json r = Json::array(); r.push(run_start); r.push(prev); frames.push(r);
    summary["frame_runs"] = frames;
    summary["ok"] = true;
    return kOk;
  }
  if (w < 256 || h < 256 || w > 16384 || h > 16384)
    input_error("Advanced Dirt Removal needs full frames of 256 to 16384 pixels per side (this input is " + std::to_string(w) + "x" + std::to_string(h) + ")");

  // ---- controls and modes
  std::string identity;
  const adr_controls engine = engine_controls(o.values, identity);
  const bool cineon = o.values.i("encoding") == 1;
  const bool spanish = o.values.i("mask_mode") == 1;
  const bool auto_recovery = o.values.i("auto_recovery") == 1;
  if (spanish && auto_recovery)
    usage_error("Auto recovery cannot be used with Spanish dirt removal. Set Auto recovery to Off, or turn Spanish dirt removal off.");
  if (!o.mask.empty() && (!o.boxes_file.empty() || !o.paint_file.empty()))
    usage_error("--mask cannot be combined with --boxes/--paint (in the plugin the painted strokes replace the Mask input)");
  if (spanish && o.mask.empty() && o.boxes_file.empty() && o.paint_file.empty())
    warn("Spanish dirt removal without --mask, --boxes or --paint repairs nothing: every frame is written unchanged");
  if (o.spanish_route != "auto" && o.spanish_route != "window" && o.spanish_route != "sequence")
    usage_error("--spanish-route must be auto, window or sequence");
  const bool strokes_given = !o.boxes_file.empty() || !o.paint_file.empty();
  const bool windowed = spanish && (o.spanish_route == "window" || (o.spanish_route == "auto" && strokes_given));
  summary["controls"] = controls_json(&o.values);
  Json changed = Json::array();
  for (auto& n : o.values.changed) changed.push(n);
  summary["changed_controls"] = changed;

  // ---- strokes and masks
  paint::Document doc;
  bool have_doc = false;
  if (!o.paint_file.empty()) {
    std::ifstream in(o.paint_file, std::ios::binary);
    if (!in) input_error("cannot open paint document " + o.paint_file);
    std::stringstream b;
    b << in.rdbuf();
    try {
      doc = paint::decode(b.str());
    } catch (const std::exception& e) {
      input_error(o.paint_file + ": " + e.what());
    }
    if (!doc.strokes.empty() && (doc.width != w || doc.height != h))
      input_error(o.paint_file + ": strokes were painted on " + std::to_string(doc.width) + "x" + std::to_string(doc.height) + ", frames are " + std::to_string(w) + "x" + std::to_string(h));
    for (auto& s : doc.strokes) {
      s.first -= o.paint_offset;
      s.last -= o.paint_offset;
    }
    have_doc = true;
  }
  if (!o.boxes_file.empty()) {
    paint::Document boxes = boxes_document(o.boxes_file, w, h);
    if (!have_doc) {
      doc = boxes;
    } else {
      for (auto s : boxes.strokes) {
        s.id = doc.nextId++;
        doc.strokes.push_back(s);
      }
    }
    have_doc = true;
  }
  if (have_doc) {
    doc.width = w;
    doc.height = h;
  }
  if (!o.export_strokes.empty()) {
    if (!have_doc) usage_error("--export-strokes needs --boxes or --paint");
    std::ofstream out(o.export_strokes, std::ios::binary | std::ios::trunc);
    out << paint::encode(doc);
    if (!out) output_error("cannot write " + o.export_strokes);
  }
  Sequence mask_seq;
  if (!o.mask.empty()) mask_seq = discover(o.mask, false, true);
  Json masks = Json::object();
  masks["mode"] = spanish ? "spanish" : "recovery";
  if (spanish) masks["route"] = windowed ? "window" : "sequence";
  if (!o.mask.empty()) {
    masks["mask"] = mask_seq.pattern;
    masks["mask_frames"] = int(mask_seq.files.size());
    masks["mask_offset"] = o.mask_offset;
  }
  if (have_doc) {
    masks["strokes"] = int(doc.strokes.size());
    if (!o.boxes_file.empty()) masks["boxes_file"] = o.boxes_file;
    if (!o.paint_file.empty()) masks["paint_file"] = o.paint_file;
  }
  summary["masks"] = masks;

  // ---- output
  Format out_format = first_info.format;
  if (o.format == "dpx") out_format = Format::Dpx;
  else if (o.format == "exr") out_format = Format::Exr;
  else if (o.format != "same") usage_error("--format must be same, dpx or exr");
  WriteSpec spec;
  spec.format = out_format;
  spec.channels = first_info.channels == 4 ? 4 : 3;
  if (out_format == Format::Dpx) {
    if (o.dpx_bits == "same") spec.dpx_bits = first_info.format == Format::Dpx ? first_info.bits : 10;
    else {
      spec.dpx_bits = std::atoi(o.dpx_bits.c_str());
      if (spec.dpx_bits != 8 && spec.dpx_bits != 10 && spec.dpx_bits != 12 && spec.dpx_bits != 16) usage_error("--dpx-bits must be 8, 10, 12 or 16");
    }
    if (first_info.format == Format::Dpx && first_info.channels == 1) spec.channels = 1;
  } else {
    if (o.exr_type == "same") spec.exr_half = first_info.format == Format::Exr ? first_info.bits == 16 : true;
    else if (o.exr_type == "half" || o.exr_type == "float") spec.exr_half = o.exr_type == "half";
    else usage_error("--exr-type must be half or float");
    if (o.exr_compression == "same") {
      spec.exr_compression = first_info.format == Format::Exr ? first_info.compression : ExrZip;
      if (spec.exr_compression == ExrPiz) {
        spec.exr_compression = ExrZip;
        warn("PIZ input is written with ZIP compression (PIZ writing is not supported)");
      }
    } else if (!exr_compression_from_name(o.exr_compression, spec.exr_compression)) {
      usage_error("--exr-compression must be none, rle, zips or zip");
    }
    if (!zlib_available() && (spec.exr_compression == ExrZip || spec.exr_compression == ExrZips)) {
      spec.exr_compression = ExrNone;
      warn("this build has no zlib: OpenEXR is written uncompressed");
    }
  }
  const fs::path out_dir = o.output.empty() ? fs::path() : canonical_or_absolute(o.output);
  std::map<int, std::string> out_files;
  std::set<fs::path> input_dirs;
  std::set<fs::path> input_files;
  for (auto& kv : seq.files) {
    input_dirs.insert(canonical_or_absolute(kv.second).parent_path());
    input_files.insert(canonical_or_absolute(kv.second));
  }
  for (auto& kv : mask_seq.files) {
    input_dirs.insert(canonical_or_absolute(kv.second).parent_path());
    input_files.insert(canonical_or_absolute(kv.second));
  }
  for (auto* f : {&o.boxes_file, &o.paint_file})
    if (!f->empty()) input_files.insert(canonical_or_absolute(*f));
  if (!out_dir.empty()) {
    for (auto& d : input_dirs)
      if (d == out_dir) output_error("the output folder is the input folder (" + d.string() + "); choose another folder");
    const std::string pattern = o.output_pattern.empty() ? "" : hash_to_printf(o.output_pattern);
    if (!pattern.empty() && (pattern.find('/') != std::string::npos || pattern.find('\\') != std::string::npos))
      usage_error("--output-pattern is a file name inside the output folder (no folders)");
    if (!pattern.empty() && pattern.find('%') == std::string::npos && targets.size() > 1)
      usage_error("--output-pattern needs a frame number (%08d or ####) for several frames");
    for (int f : targets) {
      std::string name = pattern.empty() ? fs::path(seq.files.at(f)).filename().string() : format_frame(pattern, f);
      if (pattern.empty() && out_format != first_info.format) name = fs::path(name).replace_extension(out_format == Format::Dpx ? ".dpx" : ".exr").string();
      const fs::path target = out_dir / name;
      const fs::path canon = canonical_or_absolute(target);
      if (input_files.count(canon)) output_error("refusing to overwrite an input file: " + canon.string());
      if (input_dirs.count(canon.parent_path())) output_error("refusing to write into the input folder: " + canon.parent_path().string());
      std::error_code ec;
      if (fs::exists(target, ec) && !o.overwrite) output_error("output exists: " + target.string() + " (use --overwrite to replace files in the output folder)");
      out_files[f] = target.string();
    }
    if (o.save_maps) {
      const fs::path md = canonical_or_absolute(o.maps_dir);
      if (input_dirs.count(md)) output_error("--recovery-maps must not be an input folder");
    }
  }
  if (o.json_path.size() && o.json_path != "-") {
    const fs::path jp = canonical_or_absolute(o.json_path);
    if (input_files.count(jp)) output_error("--json would overwrite an input file");
  }
  Json output = Json::object();
  output["folder"] = out_dir.string();
  output["format"] = format_name(out_format);
  if (out_format == Format::Dpx) output["dpx_bits"] = spec.dpx_bits;
  else {
    output["exr_type"] = spec.exr_half ? "half" : "float";
    output["exr_compression"] = exr_compression_name(spec.exr_compression);
  }
  output["channels"] = spec.channels;
  output["keeps_input_header"] = out_format == first_info.format;
  summary["output"] = output;

  // ---- plan: which frames are cleaned in which pass
  struct Pass {
    int origin, count;           // engine sequence: first source frame and frame count
    std::vector<int> outputs;    // frames to finish and write
  };
  std::vector<Pass> passes;
  std::vector<int> untouched;  // Spanish frames without strokes: written unchanged, never cleaned
  auto doc_active = [&](int f) { return have_doc && paint::anyOn(doc, f); };
  auto mask_file = [&](int f) -> const std::string* {
    auto it = mask_seq.files.find(f + o.mask_offset);
    return it == mask_seq.files.end() ? nullptr : &it->second;
  };
  if (windowed) {
    for (int t : targets) {
      const bool active = have_doc ? doc_active(t) : mask_file(t) != nullptr;
      if (!active) {
        untouched.push_back(t);
        continue;
      }
      const int first = std::max(clip_first, t - 8), last = std::min(clip_last, t + 3);
      passes.push_back({first, last - first + 1, {t}});
    }
  } else {
    for (size_t k = 0; k < targets.size(); ++k) {
      const int t = targets[k];
      if (passes.empty() || (o.warmup >= 0 && t - (passes.back().outputs.back() + 1) > o.warmup)) {
        const int origin = o.warmup < 0 ? clip_first : std::max(clip_first, t - o.warmup);
        passes.push_back({origin, clip_last - origin + 1, {}});
      }
      passes.back().outputs.push_back(t);
    }
  }
  Json plan = Json::object();
  Json pj = Json::array();
  for (auto& p : passes) {
    Json j = Json::object();
    j["first_source"] = p.origin;
    j["last_output"] = p.outputs.back();
    j["sequence_frames"] = p.count;
    j["outputs"] = int(p.outputs.size());
    pj.push(j);
  }
  plan["route"] = windowed ? "spanish-window" : "sequence";
  plan["passes"] = pj;
  if (windowed) plan["unchanged_frames"] = int(untouched.size());
  summary["plan"] = plan;

  // ---- validate every frame header that will be read
  std::set<int> to_read;
  for (auto& p : passes) {
    const int stop = std::min(clip_last, p.outputs.back() + 3);
    for (int f = p.origin; f <= stop; ++f) to_read.insert(f);
    if (auto_recovery)
      for (int t : p.outputs) {
        int a, b;
        adr_recovery_neighbours(t, clip_first, clip_last, &a, &b);
        to_read.insert(a);
        to_read.insert(b);
      }
  }
  for (int t : untouched) to_read.insert(t);
  for (int f : to_read) {
    ImageInfo info;
    try {
      info = read_info(seq.files.at(f));
    } catch (const std::exception& e) {
      input_error(e.what());
    }
    if (info.width != w || info.height != h)
      input_error(seq.files.at(f) + " is " + std::to_string(info.width) + "x" + std::to_string(info.height) + ", the clip is " + std::to_string(w) + "x" + std::to_string(h));
  }
  summary["frames_read"] = int(to_read.size());
  std::string mpath;
  if (auto_recovery) {
    mpath = model_path(o, exe);
    std::error_code ec;
    if (mpath.empty() || !fs::is_regular_file(mpath, ec))
      throw Failure(kEngine, "engine", "auto recovery model not found (" + (mpath.empty() ? std::string("no path") : mpath) + "); use --recovery-model");
    Json m = Json::object();
    m["path"] = mpath;
    m["sha256"] = file_sha256(mpath);
    m["confidence"] = o.values.d("recovery_confidence");
    summary["recovery_model"] = m;
  }
  if (o.dry_run) {
    Json frames = Json::array();
    for (int t : targets) {
      Json j = Json::object();
      j["frame"] = t;
      j["source"] = seq.files.at(t);
      if (out_files.count(t)) j["output"] = out_files.at(t);
      frames.push(j);
    }
    summary["frames"] = frames;
    summary["warnings"] = warnings;
    summary["ok"] = true;
    return kOk;
  }

  // ---- engine
  if (!o.reciprocal_table.empty()) {
    if (o.reciprocal_table != "host" && o.reciprocal_table != "amd" && o.reciprocal_table != "intel")
      usage_error("--reciprocal-table must be host, amd or intel");
#ifdef _WIN32
    _putenv_s("ADR_RECIPROCAL_TABLE", o.reciprocal_table.c_str());
#else
    setenv("ADR_RECIPROCAL_TABLE", o.reciprocal_table.c_str(), 1);
#endif
  }
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (!fs::is_directory(out_dir, ec)) output_error("cannot create the output folder " + out_dir.string());
  if (o.save_maps) {
    fs::create_directories(o.maps_dir, ec);
    if (!fs::is_directory(o.maps_dir, ec)) output_error("cannot create --recovery-maps folder " + o.maps_dir);
  }
  char error[4096] = {};
  const double t_ctx = now();
  std::unique_ptr<adr_context, void (*)(adr_context*)> context(adr_context_create(o.backend.c_str(), error, sizeof error), adr_context_destroy);
  if (!context) throw Failure(kEngine, "engine", std::string("no usable backend (") + o.backend + "): " + error);
  Json backend = Json::object();
  backend["requested"] = o.backend;
  backend["backend"] = adr_context_backend(context.get());
  backend["device"] = adr_context_device_name(context.get());
  backend["reciprocal_table"] = adr_reciprocal_table() ? adr_reciprocal_table() : "";
  backend["init_ms"] = std::round(ms_since(t_ctx));
  summary["backend"] = backend;
  note(std::string("engine on ") + adr_context_backend(context.get()) + " / " + adr_context_device_name(context.get()));
  if (!std::strcmp(adr_context_backend(context.get()), "cpu")) note("running on the CPU, which is much slower than a GPU");
  std::unique_ptr<adr_recovery, void (*)(adr_recovery*)> recovery(nullptr, adr_recovery_destroy);
  if (auto_recovery) {
    recovery.reset(adr_recovery_create(context.get(), mpath.c_str(), error, sizeof error));
    if (!recovery) throw Failure(kEngine, "engine", std::string("auto recovery model unavailable (") + mpath + "): " + error);
  }

  // ---- render
  const double t_render = now();
  FrameCache cache(seq.files);
  adr_finish_settings fs_settings;
  adr_finish_settings_default(&fs_settings);
  fs_settings.mask_mode = spanish ? ADR_MASK_SPANISH : ADR_MASK_RECOVERY;
  fs_settings.view = o.values.i("view");
  fs_settings.difference_threshold = o.values.d("difference_threshold");
  fs_settings.red_intensity = o.values.d("red_intensity");
  fs_settings.red_opacity = o.values.d("red_opacity");
  fs_settings.gray_background = o.values.d("gray_background");
  fs_settings.difference_gain = o.values.d("difference_gain");
  const size_t samples = size_t(pixels) * 3;
  std::map<int, FrameStats> by_frame;
  for (int t : targets) {
    by_frame[t].frame = t;
    by_frame[t].source = seq.files.at(t);
    if (out_files.count(t)) by_frame[t].output = out_files.at(t);
  }
  std::atomic<int> written{0};
  const int total = int(targets.size());
  std::vector<float> lin;
  std::mutex progress_mutex;

  // One frame on its way out: the engine result plus what the main thread already computed.
  struct DeliverJob {
    int t = 0;
    FramePtr src;
    bool cleaned_frame = false;   // false: the source itself (untouched Spanish frame)
    std::vector<float> cleaned;   // engine output (linear for Cineon)
    std::vector<float> enc;       // Cineon: the repair back in log
    std::vector<uint8_t> matte;   // auto recovery matte
    bool have_matte = false;
  };

  // Finishing, statistics, hashing and writing. Runs on a worker thread: it only reads shared
  // settings and writes this frame's own FrameStats, so frames can finish in parallel.
  auto complete = [&](DeliverJob& job) {
    const int t = job.t;
    const Frame& src = *job.src;
    FrameStats& st = by_frame.at(t);
    const double t0 = now();
    char err[4096] = {};
    const float* rep = job.cleaned_frame ? job.cleaned.data() : src.rgb.data();
    if (cineon && job.cleaned_frame) {
      if (job.enc.empty()) {
        job.enc.resize(samples);
        adr_cineon_delta(src.rgb.data(), job.cleaned.data(), job.enc.data(), samples);
      }
      rep = job.enc.data();
    }
    adr_masks mk{};
    if (job.have_matte) mk.recovery_matte = job.matte.data();
    // Manual masks: the plugin's painted strokes replace a Mask input.
    std::unique_ptr<paint::Layers> layers;
    if (have_doc && paint::anyOn(doc, t)) {
      layers = std::make_unique<paint::Layers>(paint::layers(doc, t, w, h));
      mk.paint_value = layers->value.data();
      mk.paint_touched = layers->touched.data();
    }
    std::vector<float> coverage, colour;
    bool have_mask = false;
    if (!o.mask.empty()) {
      if (const std::string* mf = mask_file(t)) {
        Image m;
        try {
          m = read_image(*mf);
        } catch (const std::exception& e) {
          throw Failure(kInput, "input", e.what());
        }
        coverage.resize(size_t(pixels));
        colour.resize(size_t(pixels));
        if (adr_mask_planes(m.pixels.data(), m.info.width, m.info.height, m.info.channels, w, h, coverage.data(), colour.data(), err, sizeof err))
          throw Failure(kInput, "input", *mf + ": " + err);
        mk.coverage = coverage.data();
        mk.colour = colour.data();
        have_mask = true;
      }
    }
    if (have_mask || layers) {
      uint64_t n = 0;
      for (size_t k = 0; k < size_t(pixels); ++k) n += (have_mask && coverage[k] > 0) || (layers && layers->value[k] > 0);
      st.mask_pixels = n;
    }
    const bool active = cineon || auto_recovery || have_mask || layers || spanish || fs_settings.view != ADR_VIEW_RESTORED;
    const float* out = rep;
    std::vector<float> finished;
    if (active) {
      finished.resize(samples);
      if (adr_finish_frame(&fs_settings, src.rgb.data(), rep, w, h, &mk, finished.data(), err, sizeof err))
        throw Failure(kProcessing, "finish", std::string("frame ") + std::to_string(t) + ": " + err);
      out = finished.data();
    }
    // Statistics: changed = any sample differs from the source; repaired = the largest channel
    // change exceeds the Red difference threshold (default 0.1%), the plugin's measure of a repair.
    const ChangeStats cs = change_stats(out, src.rgb.data(), size_t(pixels), float(o.values.d("difference_threshold") / 100.0));
    st.repaired_pixels = cs.repaired;
    st.changed_pixels = cs.changed;
    st.max_change = cs.max_change;
    if (o.hash) {
      adr_tools::Sha256 sha;
      sha.update(out, samples * sizeof(float));
      st.sha = sha.hex();
    }
    st.finish_ms = ms_since(t0);
    // Write.
    const double tw = now();
    WriteSpec ws = spec;
    ws.like = &src.info;
    try {
      st.clipped_samples = write_image(st.output, ws, w, h, out, src.alpha.empty() ? nullptr : src.alpha.data());
    } catch (const std::exception& e) {
      throw Failure(kOutput, "output", e.what());
    }
    st.write_ms = ms_since(tw);
    st.total_ms = st.read_ms + st.engine_ms + st.recovery_ms + st.finish_ms + st.write_ms;
    st.status = "written";
    const int done = ++written;
    if (progress) {
      char line[256];
      std::snprintf(line, sizeof line, "frame %d (%d/%d) %s: %llu pixels changed, %.0f ms", t, done, total,
                    st.route.c_str(), static_cast<unsigned long long>(st.changed_pixels), st.total_ms);
      std::lock_guard<std::mutex> g(progress_mutex);
      note(line);
    }
  };

  // Frames finishing in the background, oldest first. A few run at once: each holds a few
  // frame-sized buffers, and the finishing code is itself multi-threaded.
  struct Pending {
    int frame;
    std::future<void> done;
  };
  std::deque<Pending> pending;
  const size_t max_pending = size_t(std::max(1, std::min(4, int(std::thread::hardware_concurrency()) / 3)));
  int failed_frame = std::numeric_limits<int>::min();
  auto drain = [&](size_t keep) {
    while (pending.size() > keep) {
      Pending p = std::move(pending.front());
      pending.pop_front();
      try {
        p.done.get();
      } catch (...) {
        failed_frame = p.frame;
        throw;
      }
    }
  };
  // After a failure: let the frames already finishing complete, recording their own errors.
  auto settle = [&]() {
    for (auto& p : pending) {
      try {
        p.done.get();
      } catch (const std::exception& e) {
        FrameStats& s = by_frame.at(p.frame);
        s.status = "failed";
        s.error = e.what();
      }
    }
    pending.clear();
  };

  // Hands one frame over for finishing. Auto recovery runs here, on the main thread, because the
  // model shares the engine's device context.
  auto deliver = [&](int t, const FramePtr& src, const float* cleaned, double engine_ms, bool cleaned_frame) {
    FrameStats& st = by_frame.at(t);
    st.engine_ms = engine_ms;
    st.read_ms = src->read_ms;
    auto job = std::make_shared<DeliverJob>();
    job->t = t;
    job->src = src;
    job->cleaned_frame = cleaned_frame;
    if (cleaned_frame) job->cleaned.assign(cleaned, cleaned + samples);
    if (auto_recovery && cleaned_frame) {
      const double tr = now();
      const float* rep = job->cleaned.data();
      if (cineon) {
        job->enc.resize(samples);
        adr_cineon_delta(src->rgb.data(), job->cleaned.data(), job->enc.data(), samples);
        rep = job->enc.data();
      }
      int a, b;
      adr_recovery_neighbours(t, clip_first, clip_last, &a, &b);
      const FramePtr prev = cache.get(a), next = cache.get(b);
      std::vector<uint8_t> probability(size_t(pixels), 0);
      const int spots = adr_recovery_frame(recovery.get(), prev->rgb.data(), src->rgb.data(), next->rgb.data(), rep, w, h,
                                           size_t(w) * 12, ADR_RECOVERY_INPUT_VIDEO, probability.data(), error, sizeof error);
      if (spots < 0) throw Failure(kProcessing, "recovery", std::string("auto recovery frame ") + std::to_string(t) + ": " + error);
      job->matte.resize(size_t(pixels));
      adr_recovery_matte(probability.data(), size_t(pixels), o.values.d("recovery_confidence"), job->matte.data());
      job->have_matte = true;
      st.spots_scored = spots;
      st.matte_pixels = uint64_t(std::count(job->matte.begin(), job->matte.end(), uint8_t(1)));
      st.recovery_ms = ms_since(tr);
      if (o.save_maps) {
        std::string name = "probability." + std::to_string(t) + ".pgm";
        std::ofstream pgm((fs::path(o.maps_dir) / name).string(), std::ios::binary);
        pgm << "P5\n" << w << " " << h << "\n255\n";
        pgm.write(reinterpret_cast<const char*>(probability.data()), std::streamsize(probability.size()));
        if (!pgm) throw Failure(kOutput, "output", "cannot write the probability map for frame " + std::to_string(t));
      }
    }
    drain(max_pending - 1);
    pending.push_back({t, std::async(std::launch::async, [&complete, job] { complete(*job); })});
  };

  int exit_code = kOk;
  try {
    // Untouched Spanish frames: no strokes, nothing to repair: the source unchanged.
    for (int t : untouched) {
      by_frame[t].route = "unchanged";
      failed_frame = t;
      const FramePtr src = cache.get(t);
      deliver(t, src, src->rgb.data(), 0, false);
      cache.evict_below(t + 1);
    }
    std::vector<float> out(samples);
    for (auto& pass : passes) {
      std::unique_ptr<adr_sequence, void (*)(adr_sequence*)> sequence(
          adr_sequence_create(context.get(), &engine, w, h, pass.count, error, sizeof error), adr_sequence_destroy);
      if (!sequence) throw Failure(kProcessing, "engine", std::string("sequence: ") + error);
      std::set<int> wanted(pass.outputs.begin(), pass.outputs.end());
      const int last_output = pass.outputs.back();
      double engine_ms = 0;
      for (;;) {
        const int next_out = adr_sequence_next_output(sequence.get());
        if (next_out < 0 || pass.origin + next_out > last_output) break;
        const int frame = pass.origin + next_out;
        const bool want = wanted.count(frame) != 0;
        const double te = now();
        const int produced = want ? adr_sequence_pull(sequence.get(), out.data(), size_t(w) * 12, error, sizeof error)
                                  : adr_sequence_skip(sequence.get(), error, sizeof error);
        engine_ms += ms_since(te);
        if (produced < -1) throw Failure(kProcessing, "engine", std::string("render: ") + error);
        if (produced == -1) {
          const int src_index = adr_sequence_next_source(sequence.get());
          if (src_index < 0) throw Failure(kProcessing, "engine", "the engine sequence stalled");
          const int src_frame = pass.origin + src_index;
          failed_frame = src_frame;
          const FramePtr src = cache.get(src_frame);
          for (int ahead = 1; ahead <= 3; ++ahead)
            if (src_frame + ahead <= std::min(clip_last, last_output + 3)) cache.prefetch(src_frame + ahead);
          const float* pixels_in = src->rgb.data();
          if (cineon) {
            lin.resize(samples);
            adr_cineon_to_linear(src->rgb.data(), lin.data(), samples);
            pixels_in = lin.data();
          }
          const double tp = now();
          if (adr_sequence_push(sequence.get(), pixels_in, size_t(w) * 12, error, sizeof error))
            throw Failure(kProcessing, "engine", std::string("upload: ") + error);
          engine_ms += ms_since(tp);
          continue;
        }
        if (!want) continue;
        failed_frame = frame;
        by_frame[frame].route = windowed ? "window" : "sequence";
        deliver(frame, cache.get(frame), out.data(), engine_ms, true);
        engine_ms = 0;
        // Keep the frames the engine and auto recovery may still need.
        cache.evict_below(windowed ? frame - 8 : frame - 2);
      }
      sequence.reset();
      adr_context_trim(context.get());
      if (windowed) cache.evict_below(pass.outputs.back() - 8);
    }
    drain(0);
  } catch (const Failure& e) {
    settle();
    exit_code = e.code;
    if (by_frame.count(failed_frame)) {
      by_frame[failed_frame].status = "failed";
      by_frame[failed_frame].error = e.what();
    }
    Json err = Json::object();
    err["code"] = e.code;
    err["kind"] = e.kind;
    err["message"] = e.what();
    if (failed_frame != std::numeric_limits<int>::min()) err["frame"] = failed_frame;
    summary["error"] = err;
    if (progress) std::cerr << "adr: error: " << e.what() << "\n";
  } catch (const std::exception& e) {
    settle();
    exit_code = kProcessing;
    if (by_frame.count(failed_frame)) {
      by_frame[failed_frame].status = "failed";
      by_frame[failed_frame].error = e.what();
    }
    Json err = Json::object();
    err["code"] = kProcessing;
    err["kind"] = "processing";
    err["message"] = e.what();
    if (failed_frame != std::numeric_limits<int>::min()) err["frame"] = failed_frame;
    summary["error"] = err;
    if (progress) std::cerr << "adr: error: " << e.what() << "\n";
  }
  Json frames = Json::array();
  for (auto& kv : by_frame) frames.push(stats_json(kv.second, pixels));
  summary["frames"] = frames;
  uint64_t allocated = 0, peak = 0;
  adr_context_memory(context.get(), &allocated, &peak);
  Json totals = Json::object();
  totals["frames_requested"] = total;
  totals["frames_written"] = written.load();
  totals["frames_failed"] = total - written.load();
  totals["seconds"] = std::round((now() - t_start) * 1000) / 1000;
  {
    const double secs = now() - t_render;
    totals["render_seconds"] = std::round(secs * 1000) / 1000;
    totals["frames_per_second"] = secs > 0 ? std::round(written.load() / secs * 1000) / 1000 : 0.0;
  }
  totals["device_peak_mib"] = std::round(double(peak) / 1048576.0);
  summary["totals"] = totals;
  summary["warnings"] = warnings;
  summary["ok"] = exit_code == kOk;
  return exit_code;
}

int emit(const Options& o, Json& summary, int code) {
  summary["exit_code"] = code;
  const std::string text = summary.dump(2) + "\n";
  if (!o.json_path.empty() && o.json_path != "-") {
    std::ofstream out(o.json_path, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out) {
      std::cerr << "adr: cannot write " << o.json_path << "\n";
      std::cout << text;
      return code ? code : int(kOutput);
    }
    if (!o.quiet) std::cerr << "adr: summary written to " << o.json_path << "\n";
  } else {
    std::cout << text;
  }
  return code;
}

}  // namespace

int main(int argc, char** argv) {
  std::string command;
  Options options;
  try {
    options = parse_args(argc, argv, command);
  } catch (const Failure& e) {
    Json j = Json::object();
    j["tool"] = "adr";
    j["ok"] = false;
    Json err = Json::object();
    err["code"] = e.code;
    err["kind"] = e.kind;
    err["message"] = e.what();
    j["error"] = err;
    std::cerr << "adr: " << e.what() << "\n";
    return emit(options, j, e.code);
  }
  if (command == "help") {
    std::cout << help_text();
    return kOk;
  }
  if (command == "params") {
    Json j = Json::object();
    j["tool"] = "adr";
    j["controls"] = controls_json(nullptr);
    std::cout << j.dump(2) << "\n";
    return kOk;
  }
  if (command == "version") {
    Json j = Json::object();
    j["tool"] = "adr";
    j["version"] = ADR_CLI_VERSION;
    j["engine"] = adr_version();
    j["kernel_source_sha256"] = adr_kernel_source_sha256();
    j["reciprocal_table"] = adr_reciprocal_table() ? adr_reciprocal_table() : "";
    j["zlib"] = zlib_available();
    Json backends = Json::array();
    for (const char* b : {"metal", "cuda", "opencl", "cpu"}) {
      char error[1024] = {};
      Json e = Json::object();
      e["backend"] = b;
      if (adr_context* c = adr_context_create(b, error, sizeof error)) {
        e["available"] = true;
        e["device"] = adr_context_device_name(c);
        adr_context_destroy(c);
      } else {
        e["available"] = false;
        e["reason"] = error;
      }
      backends.push(e);
    }
    j["backends"] = backends;
    std::cout << j.dump(2) << "\n";
    return kOk;
  }
  if (command != "clean" && command != "info") {
    std::cerr << "adr: unknown command '" << command << "' (adr help)\n";
    Json j = Json::object();
    j["tool"] = "adr";
    j["ok"] = false;
    Json err = Json::object();
    err["code"] = kUsage;
    err["kind"] = "usage";
    err["message"] = "unknown command '" + command + "'";
    j["error"] = err;
    return emit(options, j, kUsage);
  }
  Runner runner(options);
  int code = kOk;
  try {
    code = runner.run(argv[0], command == "info");
  } catch (const Failure& e) {
    code = e.code;
    Json err = Json::object();
    err["code"] = e.code;
    err["kind"] = e.kind;
    err["message"] = e.what();
    runner.summary["error"] = err;
    runner.summary["warnings"] = runner.warnings;
    runner.summary["ok"] = false;
    if (!options.quiet) std::cerr << "adr: error: " << e.what() << "\n";
  } catch (const std::exception& e) {
    code = kProcessing;
    Json err = Json::object();
    err["code"] = kProcessing;
    err["kind"] = "processing";
    err["message"] = e.what();
    runner.summary["error"] = err;
    runner.summary["ok"] = false;
    if (!options.quiet) std::cerr << "adr: error: " << e.what() << "\n";
  }
  return emit(options, runner.summary, code);
}
