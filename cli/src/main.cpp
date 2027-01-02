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
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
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
#include "../../ofx/src/cadence.h"
#include "../../ofx/src/paint.h"
#include "adr/adr.h"
#include "agent.h"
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
  std::set<std::string> given;  // set on the command line or in --params (these win over presets)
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
  values.v[c->name] = v;
  values.given.insert(c->name);
  if (v != c->initial) values.changed.insert(c->name);
  else values.changed.erase(c->name);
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
  c.detail_guard = values.i("detail_guard");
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

// The stage a control belongs to (adrcli::stage_order).
const char* stage_of(const Control& c) {
  const std::string g = c.group;
  if (g == "input") return "input";
  if (g == "repeat") return "repeated_frames";
  if (g == "recovery") return "recovery";
  if (g == "view") return "view";
  return "cleaning";
}

// When a control has an effect, in words; empty when it always has one.
const char* active_when(const std::string& name) {
  static const std::map<std::string, const char*> table = {
      {"largest_spot", "limit_spot_size is on"},
      {"blend_amount", "blend_repairs is on"},
      {"shot_guard", "shot_changes is guard or skip"},
      {"extended_range", "encoding is video (Cineon log always cleans with extended range)"},
      {"figue_check", "auto_recovery is on"},
      {"recovery_confidence", "auto_recovery is on"},
      {"repeat_count", "repeat_mode is every_n_frames"},
      {"repeat_phase", "repeat_mode is every_n_frames"},
      {"repeat_tolerance", "repeat_mode is detect"},
      {"red_intensity", "view is red_difference"},
      {"red_opacity", "view is red_difference"},
      {"gray_background", "view is red_difference"},
      {"difference_gain", "view is true_difference"},
      {"hf_sigma", "view is high_frequency"},
      {"hf_gain", "view is high_frequency"},
  };
  auto it = table.find(name);
  return it == table.end() ? "" : it->second;
}

// ------------------------------------------------------------------ cleaning settings of a method
// The cleaning settings the plugin keeps per method (Recovery, Spanish dirt removal): every
// engine control except Enabled, in the plugin's order (ofx/src/cleaning_profiles.h).
std::vector<const Control*> profile_controls() {
  std::vector<const Control*> list;
  for (auto& c : controls())
    if (c.cleaning && std::string(c.name) != "enabled" && std::string(c.name) != "encoding") list.push_back(&c);
  return list;
}

// The plugin's factory settings: the defaults, and stronger cleaning for Spanish dirt removal.
double factory_value(const Control& c, int method) {
  if (method == 1) {
    const std::string n = c.name;
    if (n == "sensitivity" || n == "extra_sensitivity" || n == "analysis_detail") return 1;
    if (n == "repair_amount") return 1.5;
    if (n == "motion_guard") return 0;
  }
  return c.initial;
}

const char* method_name(int method) { return method ? "Spanish dirt removal" : "Recovery"; }

// This user's saved cleaning defaults: the files the plugin's Save as my default writes
// (ofx/src/user_defaults.h), one per method.
fs::path user_defaults_file(int method) {
  auto env = [](const char* n) -> std::string {
    const char* p = std::getenv(n);
    return p && *p ? p : "";
  };
  fs::path folder;
  std::string p = env("ADR_USER_DEFAULTS_DIR");
  if (!p.empty()) {
    folder = fs::u8path(p);
  } else {
#ifdef _WIN32
    p = env("LOCALAPPDATA");
    if (!p.empty()) folder = fs::path(p) / "FabioColor" / "AdvancedDirtRemoval" / "Defaults";
#elif defined(__APPLE__)
    p = env("HOME");
    if (!p.empty()) folder = fs::u8path(p) / "Library" / "Application Support" / "FabioColor" / "AdvancedDirtRemoval" / "Defaults";
#else
    p = env("XDG_CONFIG_HOME");
    if (!p.empty()) folder = fs::u8path(p) / "fabiocolor" / "advanced-dirt-removal" / "defaults";
    else if (!(p = env("HOME")).empty()) folder = fs::u8path(p) / ".config" / "fabiocolor" / "advanced-dirt-removal" / "defaults";
#endif
  }
  if (folder.empty()) input_error("cannot locate this user's cleaning defaults folder (set ADR_USER_DEFAULTS_DIR)");
  return folder / (method ? "spanish.adrcfg" : "automatic.adrcfg");
}

// "ADRCP1 <method> <count> <values of Recovery> <values of Spanish>", as the plugin writes it.
std::vector<double> load_user_defaults(int method, const fs::path& path) {
  const std::string where = path.string();
  std::error_code ec;
  if (!fs::is_regular_file(path, ec))
    input_error("--load-defaults: no saved " + std::string(method_name(method)) + " cleaning defaults (" + where +
                "); save them with --save-defaults or the plugin's Save as my default");
  const auto bytes = fs::file_size(path, ec);
  if (ec || bytes > 4096) input_error(where + ": saved cleaning defaults are unreadable or too large");
  std::ifstream file(path, std::ios::binary);
  std::stringstream in;
  in << file.rdbuf();
  in.imbue(std::locale::classic());
  const auto list = profile_controls();
  const size_t count = list.size();
  std::string version, extra;
  int active = -1;
  size_t fields = 0;
  // The current field count, or one fewer: files saved before detail_guard existed.
  if (!file || !(in >> version >> active >> fields) || version != "ADRCP1" || (fields != count && fields + 1 != count) ||
      (active != 0 && active != 1))
    input_error(where + ": cannot read saved cleaning defaults");
  std::vector<double> values[2];
  for (int m = 0; m < 2; ++m) {
    for (auto* c : list) values[m].push_back(factory_value(*c, m));
    for (size_t n = 0; n < fields; ++n) {
      double v = 0;
      if (!(in >> v)) input_error(where + ": incomplete saved cleaning defaults");
      const Control& c = *list[n];
      if (!std::isfinite(v) || v < c.minimum || v > c.maximum || (c.kind != Kind::Double && v != std::round(v)))
        input_error(where + ": saved cleaning defaults have an invalid value for " + c.name);
      values[m][n] = v;
    }
  }
  if (in >> extra) input_error(where + ": unexpected data after the saved cleaning defaults");
  if (active != method) input_error(where + ": saved cleaning defaults belong to a different method");
  return values[method];
}

void save_user_defaults(int method, const Values& values, const fs::path& path) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  const auto list = profile_controls();
  out << "ADRCP1 " << method << ' ' << list.size() << std::setprecision(17);
  for (int m = 0; m < 2; ++m)
    for (auto* c : list) out << ' ' << (m == method ? values.d(c->name) : factory_value(*c, m));
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  fs::path temp = path;
  temp += ".tmp-adr";
  {
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    file << out.str() << '\n';
    file.close();
    if (!file) {
      fs::remove(temp, ec);
      output_error("--save-defaults: cannot write " + path.string());
    }
  }
  fs::rename(temp, path, ec);
  if (ec) {
    fs::remove(temp, ec);
    output_error("--save-defaults: cannot replace " + path.string());
  }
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
    if (const Json* e = b.find("erase")) {
      if (e->type != Json::Bool) input_error(path + ": \"erase\" must be true or false");
      s.erase = e->b;
    }
    if (const Json* pts = b.find("points")) {
      // A brush stroke: points [[x,y],...] in pixels, round or square brush of the given diameter.
      if (pts->type != Json::Array || pts->a.empty()) input_error(path + ": \"points\" must be a list of [x, y]");
      s.diameter = number(b, "diameter", 20, false);
      const Json* shape = b.find("shape");
      const std::string brush = !shape ? "round" : shape->type == Json::String ? lower(shape->s) : "";
      if (brush != "round" && brush != "square") input_error(path + ": \"shape\" must be \"round\" or \"square\"");
      s.shape = brush == "square" ? paint::Shape::Square : paint::Shape::Round;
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
  std::string input, output, json_path, output_pattern, mask, paint_file, boxes_file, recovery_model, figue_model,
      backend = "auto", format = "same", dpx_bits = "same", exr_type = "same", exr_compression = "same",
      spanish_route = "auto", reciprocal_table, frames, clip;
  int warmup = 8;  // -1: from the clip's first frame
  int mask_offset = 0, paint_offset = 0;
  bool single = false, dry_run = false, overwrite = false, quiet = false, hash = true, save_maps = false,
       figue_brushes = false;
  std::string maps_dir, export_strokes;
  std::string reuse_maps_dir, picture_area, additional_source;
  int additional_offset = 0;
  bool factory_settings = false, load_defaults = false, save_defaults = false;
  std::string defaults_file;  // the saved defaults file read by --load-defaults
  Values values;
  std::vector<std::string> argv;
};

const char* kHelp = R"(adr - Advanced Dirt Removal without an OFX host

USAGE
  adr clean -i INPUT -o OUTPUT_DIR [options]      clean frames (the default command)
  adr info  -i INPUT [--frames A-B]               describe an input sequence as JSON
  adr high-frequency -i INPUT -o OUTPUT_DIR [--frames A-B] [--hf-sigma S] [--hf-gain G]
                                                  the High frequency view of existing frames,
                                                  without cleaning
  adr params                                      every control as JSON (name, type, default, range)
  adr controls                                    for agents: every control and option as JSON, with the
                                                  plugin parameter each mirrors, its stage, and the guide
  adr guide                                       for agents: how to work with this tool, as plain text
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
  --params FILE.json   controls from a JSON object {"sensitivity": 0.9, ...}, or from
                       the JSON summary of an earlier run (its "controls" list)
  Booleans take on/off, true/false or 1/0. Choices take the label (any case,
  spaces or dashes as underscores) or the index. A value outside a control's
  range is refused (exit code 2). A control that has no effect with the other
  settings is reported in the summary's "warnings".
%CONTROLS%
  Cineon log (--encoding cineon_log) cleans in linear and puts the repair back
  in log, so untouched pixels keep their exact code values.

CLEANING SETTINGS OF A METHOD (the plugin's Cleaning defaults buttons)
  In the plugin, Recovery and Spanish dirt removal each keep their own cleaning
  settings. These start a run from one of those sets; controls given on the
  command line or in --params still win.
  --factory-settings   the factory settings of the chosen --mask-mode (Use factory
                       settings). Recovery: the defaults above. Spanish: sensitivity 1,
                       extra_sensitivity on, analysis_detail 1, repair_amount 1.5,
                       motion_guard 0.
  --load-defaults      this user's saved settings for the chosen --mask-mode (Load my
                       default): the file the plugin's Save as my default writes
  --save-defaults      save this run's cleaning settings as this user's default for the
                       chosen --mask-mode (Save as my default); not with --dry-run
  The files are automatic.adrcfg and spanish.adrcfg in $ADR_USER_DEFAULTS_DIR, or
  in the plugin's own folder for this user.

AUTO RECOVERY (neural-network recovery)
  --auto-recovery on [--recovery-confidence 0.5] [--dirt-check on]
  --recovery-model PATH  the recovery model (default: $ADR_RECOVERY_MODEL, then
                       recovery-model.bin next to this program, then the source tree)
  --dirt-model PATH    the dirt detection model (default: $ADR_FIGUE_MODEL,
                       then figue-model.bin next to this program or in models/)
  --find-dirt          in Spanish dirt removal, find dirt on the requested frames
                       and add each spot found as editable soft rectangle strokes
  --recovery-maps DIR  also save each frame's probability map as an 8-bit PGM
                       (probability.FRAME.pgm: 0 = not repaired, else 1 + p * 254)
                       and maps.json, which records what the maps belong to
  --reuse-recovery-maps DIR
                       use the maps saved by --recovery-maps instead of running
                       the model again: another --recovery-confidence then costs
                       no scoring, as in the plugin. A map is used only when the
                       frame's cleaned picture is exactly the one it was calculated
                       from; otherwise the run stops. Not with --dirt-check on,
                       whose maps depend on the confidence.

HIGH FREQUENCY VIEW (checking repairs; the same view as the plugin)
  out = 0.5 + (picture - Gaussian(picture, sigma)) * gain per channel, on the
  frame's code values; flat areas are mid grey, dirt, scratches and soft repairs
  stand out. Display only: it never changes cleaning.
  --view high_frequency  on adr clean: the view of the restored frames
  --hf-sigma S         blur size in full-resolution pixels (0.5..50, default 6);
                       smaller shows only grain and dust, larger also stains and smears
  --hf-gain G          detail gain around mid grey (0..20, default 4)
  adr high-frequency -i INPUT -o DIR renders the view of frames as they are on
  disk (for frames cleaned with DustBuster+, Phoenix or by hand). It takes
  --frames, --single, the OUTPUT options, --json, --dry-run, --quiet and
  --no-hash; no cleaning control applies. Output is unclamped (OpenEXR) or
  clipped to the file's range (DPX); alpha is written opaque. For review stills
  use --format dpx --dpx-bits 8 (PNG output is not available).

REPEATED FRAMES (cadence)
  --repeat-mode off|every_n_frames|detect
  --repeat-count N     copies per film frame in every_n_frames mode (2..8)
  --repeat-phase P     0-based shot frame where the first full group starts (0..7)
  --repeat-tolerance T copy tolerance (%) in detect mode (0 = automatic, 0..5)
  Each distinct film frame is cleaned once from distinct neighbours and copied
  byte-identically onto every repeat in its group.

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

PICTURE AREA (overscanned scans)
  --picture-area X,Y,W,H   Recovery mode: the picture inside the frame, in pixels
                       from the top left. Everything outside it is delivered exactly
                       as the source. It adds four Recovery rectangles for the whole
                       clip, which is how the same is done in the plugin; cleaning
                       still reads the whole frame. Not with --mask.

ADDITIONAL SOURCE (a picture cleaned elsewhere, and its original)
  --additional-source SPEC   the plugin's Paint source: Additional source. INPUT is
                       a picture already cleaned by another tool and SPEC is its
                       aligned original, the same size (folder, pattern or file).
                       Nothing is cleaned: Recovery strokes (--boxes, --paint,
                       --picture-area) or a --mask give the original back, and the
                       views show what the other tool changed. As in the plugin it
                       needs --encoding video, auto recovery off and repeated frames
                       off; Recovery mode only. Statistics compare with the original.
  --additional-source-offset N   original frame = frame + N

ENGINE
  --backend auto|metal|cuda|opencl|cpu[:index]   (default auto: GPUs first, then CPU)
  --reciprocal-table host|amd|intel   CPU backend: pin the reciprocal table so
                       machines with different CPUs give identical frames

RESULTS
  A JSON summary goes to stdout (or --json PATH; progress to stderr unless
  --quiet): inputs, every option ("options") and control ("controls") as used,
  frames processed, timings, backend, per-frame statistics and errors.
  "delivery" is false when the run wrote a view instead of the restored
  picture: views are for review, never a delivery. Per frame: changed_pixels (any value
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
  adr clean -i /scans/shot -o /out/hf --view high_frequency --hf-sigma 3 --frames 1005
  adr high-frequency -i /restored/shot -o /review/hf --frames 1001-1010 \
      --format dpx --dpx-bits 8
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
    std::string name = k.name == std::string("figue_check") ? "dirt_check" : k.name;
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
      const bool all = lower(v) == "all";
      o.warmup = all ? -1 : integer(v);
      if (!all && o.warmup < 0) usage_error("--warmup must be 0 or more, or 'all'");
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
    else if (a == "--dirt-model" || a == "--figue-model") o.figue_model = next();
    else if (a == "--find-dirt" || a == "--figue-brushes") o.figue_brushes = true;
    else if (a == "--recovery-maps") { o.maps_dir = next(); o.save_maps = true; }
    else if (a == "--reuse-recovery-maps") o.reuse_maps_dir = next();
    else if (a == "--picture-area") o.picture_area = next();
    else if (a == "--additional-source") o.additional_source = next();
    else if (a == "--additional-source-offset") o.additional_offset = integer(next());
    else if (a == "--factory-settings") o.factory_settings = true;
    else if (a == "--load-defaults") o.load_defaults = true;
    else if (a == "--save-defaults") o.save_defaults = true;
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
      auto text_of = [&](const std::string& name, const Json& value) {
        std::string v;
        if (value.type == Json::Bool) v = value.b ? "1" : "0";
        else if (value.type == Json::Number) { std::ostringstream s; s.precision(17); s << value.n; v = s.str(); }
        else if (value.type == Json::String) v = value.s;
        else usage_error(path + ": control " + name + " needs a number, boolean or string");
        return v;
      };
      const Json* list = j.find("controls");
      if (list && list->type == Json::Array) {
        // The summary of an earlier run: its "controls" list holds every control as used.
        for (auto& e : list->a) {
          const Json* name = e.type == Json::Object ? e.find("name") : nullptr;
          const Json* value = e.type == Json::Object ? e.find("value") : nullptr;
          if (!name || name->type != Json::String || !value)
            usage_error(path + ": a run summary's \"controls\" entries need \"name\" and \"value\"");
          set_control(o.values, name->s, text_of(name->s, *value));
        }
      } else {
        for (auto& kv : j.o) set_control(o.values, kv.first, text_of(kv.first, kv.second));
      }
    } else if (a.rfind("--", 0) == 0 && find_control(slug(a.substr(2)))) {
      set_control(o.values, a.substr(2), next());
    } else {
      usage_error("unknown argument '" + a + "' (adr help)");
    }
  }
  // Cleaning settings of the chosen method, under the controls given explicitly.
  if (o.factory_settings && o.load_defaults)
    usage_error("--factory-settings and --load-defaults both set the starting cleaning settings: give one");
  if (o.factory_settings || o.load_defaults) {
    const int method = o.values.i("mask_mode");
    const auto list = profile_controls();
    std::vector<double> start;
    if (o.load_defaults) {
      const fs::path file = user_defaults_file(method);
      o.defaults_file = file.string();
      start = load_user_defaults(method, file);
    } else {
      for (auto* c : list) start.push_back(factory_value(*c, method));
    }
    for (size_t n = 0; n < list.size(); ++n) {
      const Control& c = *list[n];
      if (o.values.given.count(c.name)) continue;
      o.values.v[c.name] = start[n];
      if (start[n] != c.initial) o.values.changed.insert(c.name);
      else o.values.changed.erase(c.name);
    }
  }
  return o;
}

// Every option as used, for the summary (the controls are echoed separately).
Json options_json(const Options& o) {
  Json j = Json::object();
  auto text = [](const std::string& s) { return s.empty() ? Json(nullptr) : Json(s); };
  j["input"] = text(o.input);
  j["single"] = o.single;
  j["frames"] = text(o.frames);
  j["clip"] = text(o.clip);
  j["warmup"] = o.warmup < 0 ? Json("all") : Json(o.warmup);
  j["factory_settings"] = o.factory_settings;
  j["load_defaults"] = o.load_defaults;
  j["save_defaults"] = o.save_defaults;
  j["recovery_model"] = text(o.recovery_model);
  j["dirt_model"] = text(o.figue_model);
  j["recovery_maps"] = text(o.maps_dir);
  j["reuse_recovery_maps"] = text(o.reuse_maps_dir);
  j["mask"] = text(o.mask);
  j["mask_offset"] = o.mask_offset;
  j["boxes"] = text(o.boxes_file);
  j["paint"] = text(o.paint_file);
  j["paint_offset"] = o.paint_offset;
  j["export_strokes"] = text(o.export_strokes);
  j["find_dirt"] = o.figue_brushes;
  j["spanish_route"] = o.spanish_route;
  j["picture_area"] = text(o.picture_area);
  j["additional_source"] = text(o.additional_source);
  j["additional_source_offset"] = o.additional_offset;
  j["output"] = text(o.output);
  j["output_pattern"] = text(o.output_pattern);
  j["overwrite"] = o.overwrite;
  j["format"] = o.format;
  j["dpx_bits"] = o.dpx_bits;
  j["exr_type"] = o.exr_type;
  j["exr_compression"] = o.exr_compression;
  j["backend"] = o.backend;
  j["reciprocal_table"] = o.reciprocal_table.empty() ? Json("host") : Json(o.reciprocal_table);
  j["json"] = text(o.json_path);
  j["no_hash"] = !o.hash;
  j["dry_run"] = o.dry_run;
  j["quiet"] = o.quiet;
  return j;
}

// Controls that were changed but have no effect with the other settings.
std::vector<std::string> inactive_controls(const Options& o, bool additional) {
  const Values& v = o.values;
  std::vector<std::string> out;
  auto changed = [&](const char* n) { return v.changed.count(n) != 0; };
  auto note = [&](const char* n, const std::string& why) {
    std::string name = n == std::string("figue_check") ? "dirt_check" : n;
    out.push_back(name + " has no effect: " + why);
  };
  const bool cleaning_off = v.i("enabled") == 0;
  for (auto& c : controls()) {
    const std::string n = c.name;
    const bool engine = c.cleaning && n != "enabled";
    if (engine && additional) {
      if (changed(c.name)) note(c.name, "nothing is cleaned with --additional-source");
      continue;
    }
    if (engine && cleaning_off && n != "encoding") {
      if (changed(c.name)) note(c.name, "cleaning is switched off (enabled off)");
      continue;
    }
    bool active = true;
    if (n == "largest_spot") active = v.i("limit_spot_size") != 0;
    else if (n == "blend_amount") active = v.i("blend_repairs") != 0;
    else if (n == "shot_guard") active = v.i("shot_changes") != 0;
    else if (n == "recovery_confidence") active = v.i("auto_recovery") != 0;
    else if (n == "repeat_count" || n == "repeat_phase") active = v.i("repeat_mode") == 1;
    else if (n == "repeat_tolerance") active = v.i("repeat_mode") == 2;
    else if (n == "red_intensity" || n == "red_opacity" || n == "gray_background") active = v.i("view") == 1;
    else if (n == "difference_gain") active = v.i("view") == 2;
    else if (n == "hf_sigma" || n == "hf_gain") active = v.i("view") == ADR_VIEW_HIGH_FREQUENCY;
    if (!active && changed(c.name)) note(c.name, std::string("it applies when ") + active_when(n));
  }
  if (v.given.count("extended_range") && v.i("extended_range") == 0 && v.i("encoding") == 1 && !additional)
    out.push_back("extended_range off has no effect: Cineon log always cleans with extended range");
  if (!additional && !cleaning_off && v.i("remove_dark") == 0 && v.i("remove_light") == 0)
    out.push_back("remove_dark and remove_light are both off: no spot is repaired");
  return out;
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
  uint64_t repaired_pixels = 0, changed_pixels = 0, clipped_samples = 0, mask_pixels = 0, matte_pixels = 0,
           figue_vetoed = 0;
  int spots_scored = -1, figue_boxes = -1, unmatched_spots = -1;
  uint64_t unmatched_pixels = 0;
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
    if (s.figue_boxes >= 0) {
      j["figue_boxes"] = s.figue_boxes;
      j["figue_vetoed_pixels"] = s.figue_vetoed;
    }
    if (s.unmatched_spots >= 0) {
      j["dirt_unmatched_spots"] = s.unmatched_spots;
      j["dirt_unmatched_pixels"] = s.unmatched_pixels;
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

std::string figue_model_path(const Options& o, const std::string& exe) {
  if (!o.figue_model.empty()) return o.figue_model;
  if (const char* m = std::getenv("ADR_FIGUE_MODEL"); m && *m) return m;
  std::error_code ec;
  const fs::path dir = program_file(exe).parent_path();
  for (auto p : {dir / "figue-model.bin", dir / ".." / "models" / "figue-model.bin",
                 dir / ".." / "share" / "advanced-dirt-removal" / "figue-model.bin",
                 fs::path(ADR_CLI_DEFAULT_MODEL).parent_path() / "figue-model.bin"})
    if (fs::is_regular_file(p, ec)) return p.string();
  return "";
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

// ------------------------------------------------------------------ shared by clean and high-frequency
Json input_json(const Options& o, const Sequence& seq, const ImageInfo& first_info) {
  Json input = Json::object();
  input["spec"] = o.input;
  input["pattern"] = seq.pattern;
  input["format"] = format_name(first_info.format);
  input["width"] = first_info.width;
  input["height"] = first_info.height;
  input["channels"] = first_info.channels;
  if (first_info.format == Format::Dpx) {
    input["dpx_bits"] = first_info.bits;
    input["dpx_byte_order"] = first_info.big_endian ? "big" : "little";
    input["dpx_transfer"] = first_info.transfer;
  } else if (first_info.format == Format::Exr) {
    input["exr_type"] = first_info.bits == 16 ? "half" : first_info.floating ? "float" : "uint";
    input["exr_compression"] = exr_compression_name(first_info.compression);
  }
  return input;
}

// --format, --dpx-bits, --exr-type and --exr-compression against the first input frame.
WriteSpec output_spec(const Options& o, const ImageInfo& first_info, const std::function<void(const std::string&)>& warn) {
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
  return spec;
}

// Output file per requested frame. Never the input folder or an input file; existing
// files only with --overwrite.
std::map<int, std::string> output_files(const Options& o, const fs::path& out_dir, const std::map<int, std::string>& files,
                                        const std::vector<int>& targets, Format out_format, Format in_format,
                                        const std::set<fs::path>& input_dirs, const std::set<fs::path>& input_files) {
  std::map<int, std::string> out_files;
  for (auto& d : input_dirs)
    if (d == out_dir) output_error("the output folder is the input folder (" + d.string() + "); choose another folder");
  const std::string pattern = o.output_pattern.empty() ? "" : hash_to_printf(o.output_pattern);
  if (!pattern.empty() && (pattern.find('/') != std::string::npos || pattern.find('\\') != std::string::npos))
    usage_error("--output-pattern is a file name inside the output folder (no folders)");
  if (!pattern.empty() && pattern.find('%') == std::string::npos && targets.size() > 1)
    usage_error("--output-pattern needs a frame number (%08d or ####) for several frames");
  for (int f : targets) {
    std::string name = pattern.empty() ? fs::path(files.at(f)).filename().string() : format_frame(pattern, f);
    if (pattern.empty() && out_format != in_format) name = fs::path(name).replace_extension(out_format == Format::Dpx ? ".dpx" : ".exr").string();
    const fs::path target = out_dir / name;
    const fs::path canon = canonical_or_absolute(target);
    if (input_files.count(canon)) output_error("refusing to overwrite an input file: " + canon.string());
    if (input_dirs.count(canon.parent_path())) output_error("refusing to write into the input folder: " + canon.parent_path().string());
    std::error_code ec;
    if (fs::exists(target, ec) && !o.overwrite) output_error("output exists: " + target.string() + " (use --overwrite to replace files in the output folder)");
    out_files[f] = target.string();
  }
  return out_files;
}

void check_json_path(const Options& o, const std::set<fs::path>& input_files) {
  if (o.json_path.size() && o.json_path != "-") {
    const fs::path jp = canonical_or_absolute(o.json_path);
    if (input_files.count(jp)) output_error("--json would overwrite an input file");
  }
}

Json output_json(const fs::path& out_dir, const WriteSpec& spec, Format in_format) {
  Json output = Json::object();
  output["folder"] = out_dir.string();
  output["format"] = format_name(spec.format);
  if (spec.format == Format::Dpx) output["dpx_bits"] = spec.dpx_bits;
  else {
    output["exr_type"] = spec.exr_half ? "half" : "float";
    output["exr_compression"] = exr_compression_name(spec.exr_compression);
  }
  output["channels"] = spec.channels;
  output["keeps_input_header"] = spec.format == in_format;
  return output;
}

// ------------------------------------------------------------------ saved auto recovery maps
// maps.json sits next to the probability.FRAME.pgm files of --recovery-maps and records, per frame,
// the SHA-256 of the cleaned picture the map belongs to. That picture depends on the frames, the
// encoding and every cleaning control, so an equal hash means the map still applies.
struct MapEntry {
  std::string sha;
  int spots = 0;
};
struct MapStore {
  int width = 0, height = 0;
  std::string model_sha;
  bool dirt_check = false;
  std::map<int, MapEntry> frames;
  bool same_kind(const MapStore& other) const {
    return width == other.width && height == other.height && model_sha == other.model_sha && dirt_check == other.dirt_check;
  }
};
constexpr const char* kMapsFormat = "adr-recovery-maps-1";

fs::path map_path(const std::string& dir, int frame) { return fs::path(dir) / ("probability." + std::to_string(frame) + ".pgm"); }

bool load_maps(const std::string& dir, MapStore& store) {
  std::ifstream in((fs::path(dir) / "maps.json").string(), std::ios::binary);
  if (!in) return false;
  std::stringstream buffer;
  buffer << in.rdbuf();
  Json j;
  try {
    j = JsonParser(buffer.str()).parse();
  } catch (const std::exception&) {
    return false;
  }
  const Json *format = j.find("format"), *w = j.find("width"), *h = j.find("height"), *model = j.find("model_sha256"),
             *dirt = j.find("dirt_check"), *frames = j.find("frames");
  if (!format || format->s != kMapsFormat || !w || !h || !model || !dirt || !frames) return false;
  store.width = int(w->n);
  store.height = int(h->n);
  store.model_sha = model->s;
  store.dirt_check = dirt->b;
  for (auto& kv : frames->o) {
    const Json *sha = kv.second.find("cleaned_sha256"), *spots = kv.second.find("spots_scored");
    if (!sha || !spots) return false;
    store.frames[std::atoi(kv.first.c_str())] = {sha->s, int(spots->n)};
  }
  return true;
}

void save_maps_json(const std::string& dir, MapStore store) {
  MapStore before;
  if (load_maps(dir, before) && before.same_kind(store)) store.frames.insert(before.frames.begin(), before.frames.end());
  Json j = Json::object();
  j["format"] = kMapsFormat;
  j["width"] = store.width;
  j["height"] = store.height;
  j["model_sha256"] = store.model_sha;
  j["dirt_check"] = store.dirt_check;
  Json frames = Json::object();
  for (auto& kv : store.frames) {
    Json f = Json::object();
    f["cleaned_sha256"] = kv.second.sha;
    f["spots_scored"] = kv.second.spots;
    frames[std::to_string(kv.first)] = f;
  }
  j["frames"] = frames;
  const fs::path path = fs::path(dir) / "maps.json";
  std::ofstream out(path.string(), std::ios::binary | std::ios::trunc);
  out << j.dump(2) << "\n";
  out.close();
  if (!out) output_error("cannot write " + path.string());
}

std::vector<uint8_t> read_map(const std::string& dir, int frame, int w, int h) {
  const std::string path = map_path(dir, frame).string();
  std::ifstream in(path, std::ios::binary);
  const std::string head = "P5\n" + std::to_string(w) + " " + std::to_string(h) + "\n255\n";
  std::string got(head.size(), '\0');
  std::vector<uint8_t> data(size_t(w) * size_t(h));
  if (!in || !in.read(&got[0], std::streamsize(got.size())) || got != head ||
      !in.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size())))
    input_error("--reuse-recovery-maps: cannot read " + path);
  return data;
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
  int run_high_frequency();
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
  if (!info_only) summary["options"] = options_json(o);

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
  Json input = input_json(o, seq, first_info);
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
  const bool figue_check = o.values.i("figue_check") == 1;
  const int repeat_mode = o.values.i("repeat_mode");
  if (spanish && auto_recovery)
    usage_error("Auto recovery cannot be used with Spanish dirt removal. Set Auto recovery to Off, or turn Spanish dirt removal off.");
  if (figue_check && !auto_recovery)
    usage_error("--dirt-check requires --auto-recovery on");
  if (o.figue_brushes && !spanish)
    usage_error("--find-dirt requires --mask-mode spanish");
  if (o.figue_brushes && !o.mask.empty())
    usage_error("--find-dirt cannot be combined with --mask");
  if (!o.mask.empty() && (!o.boxes_file.empty() || !o.paint_file.empty()))
    usage_error("--mask cannot be combined with --boxes/--paint (in the plugin the painted strokes replace the Mask input)");
  if (spanish && o.mask.empty() && o.boxes_file.empty() && o.paint_file.empty() && !o.figue_brushes)
    warn("Spanish dirt removal without --mask, --boxes, --paint or --find-dirt repairs nothing: every frame is written unchanged");
  if (o.spanish_route != "auto" && o.spanish_route != "window" && o.spanish_route != "sequence")
    usage_error("--spanish-route must be auto, window or sequence");
  if (o.spanish_route != "auto" && !spanish)
    usage_error("--spanish-route applies to Spanish dirt removal: add --mask-mode spanish, or leave it out");
  if (!o.reciprocal_table.empty() && o.reciprocal_table != "host" && o.reciprocal_table != "amd" && o.reciprocal_table != "intel")
    usage_error("--reciprocal-table must be host, amd or intel");
  if (o.save_defaults && o.dry_run) usage_error("--save-defaults writes a file and --dry-run writes nothing: give one of them");
  if (o.mask_offset && o.mask.empty()) usage_error("--mask-offset needs --mask");
  if (o.paint_offset && o.paint_file.empty()) usage_error("--paint-offset needs --paint");
  if (o.save_maps && !auto_recovery)
    usage_error("--recovery-maps saves auto recovery maps: add --auto-recovery on, or leave it out");
  if (o.values.i("view") == 3 && !auto_recovery)
    usage_error("--view auto_recovery_matte needs --auto-recovery on: without it there is no matte to show");
  // Saved auto recovery maps instead of the model.
  const bool reuse_maps = !o.reuse_maps_dir.empty();
  if (reuse_maps && !auto_recovery)
    usage_error("--reuse-recovery-maps gives auto recovery its saved maps: add --auto-recovery on, or leave it out");
  if (reuse_maps && figue_check)
    usage_error("--reuse-recovery-maps cannot be used with --dirt-check on: the dirt check looks at the picture restored at "
                "the chosen confidence, so its maps are calculated again");
  if (reuse_maps && o.save_maps)
    usage_error("--reuse-recovery-maps runs no model, so there are no new maps for --recovery-maps: give one of them");
  // A picture cleaned elsewhere and its original (the plugin's Paint source: Additional source).
  const bool additional = !o.additional_source.empty();
  if (o.additional_offset && !additional) usage_error("--additional-source-offset needs --additional-source");
  if (additional) {
    if (cineon) usage_error("Additional source: use Video input encoding with matching original/processed values");
    if (auto_recovery) usage_error("Additional source: set Auto recovery to Off");
    if (repeat_mode != 0)
      usage_error("Repeated frames work with Clean this clip only. Set Repeated frames to Off to use an additional or prepared source.");
    if (spanish)
      usage_error("--additional-source works in Recovery mode, where strokes or a mask give the original back; nothing is "
                  "cleaned, so Spanish dirt removal has nothing to repair");
    if (o.mask.empty() && o.boxes_file.empty() && o.paint_file.empty() && o.picture_area.empty() && o.values.i("view") == 0)
      warn("--additional-source without --mask, --boxes, --paint or --picture-area gives nothing back: every frame is written as the input");
  }
  const bool strokes_given = !o.boxes_file.empty() || !o.paint_file.empty() || o.figue_brushes;
  const bool windowed = spanish && (o.spanish_route == "window" || (o.spanish_route == "auto" && strokes_given));
  summary["controls"] = controls_json(&o.values);
  Json changed = Json::array();
  for (auto& n : o.values.changed) changed.push(n);
  summary["changed_controls"] = changed;
  for (auto& m : inactive_controls(o, additional)) warn(m);
  // Views are for review: only the restored picture is a delivery.
  const bool delivery = o.values.i("view") == 0;
  summary["delivery"] = delivery;
  if (!delivery)
    warn(std::string("this run writes the ") + slug(find_control("view")->choices[size_t(o.values.i("view"))]) +
         " view, not the restored picture: for review only, never a delivery");
  if (o.load_defaults) {
    Json d = Json::object();
    d["loaded"] = o.defaults_file;
    d["method"] = method_name(spanish ? 1 : 0);
    summary["cleaning_defaults"] = d;
  }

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
  // Picture area: four Recovery rectangles, for the whole clip, give everything outside it back.
  std::array<int, 4> area{};
  const bool have_area = !o.picture_area.empty();
  if (have_area) {
    char tail = 0;
    if (std::sscanf(o.picture_area.c_str(), "%d,%d,%d,%d%c", &area[0], &area[1], &area[2], &area[3], &tail) != 4)
      usage_error("--picture-area expects X,Y,W,H in pixels from the top left, e.g. 100,60,1900,1440");
    const int ax = area[0], ay = area[1], aw = area[2], ah = area[3];
    if (spanish)
      usage_error("--picture-area works in Recovery mode; Spanish dirt removal already changes nothing outside its strokes");
    if (!o.mask.empty())
      usage_error("--picture-area cannot be combined with --mask (strokes replace the Mask input): leave the outside of the "
                  "picture white in the mask instead");
    if (ax < 0 || ay < 0 || aw <= 0 || ah <= 0 || ax > w - aw || ay > h - ah)
      usage_error("--picture-area " + o.picture_area + " does not lie inside the " + std::to_string(w) + "x" + std::to_string(h) + " frame");
    if (!have_doc) {
      doc = paint::Document();
      have_doc = true;
    }
    auto outside = [&](int x, int y, int bw, int bh) {
      if (bw <= 0 || bh <= 0) return;
      paint::Stroke s;
      s.id = doc.nextId++;
      s.first = clip_first;
      s.last = clip_last;
      s.softness = 0;
      s.opacity = 1;
      s.shape = paint::Shape::Rectangle;
      s.diameter = 80;
      s.points = {{double(x) / w, 1.0 - double(y) / h, 1}, {double(x + bw) / w, 1.0 - double(y + bh) / h, 1}};
      doc.strokes.push_back(std::move(s));
    };
    outside(0, 0, w, ay);                      // above
    outside(0, ay + ah, w, h - (ay + ah));     // below
    outside(0, ay, ax, ah);                    // left
    outside(ax + aw, ay, w - (ax + aw), ah);   // right
  }
  if (have_doc) {
    doc.width = w;
    doc.height = h;
  }
  if (have_area) {
    try {
      paint::validate(doc);
    } catch (const std::exception& e) {
      usage_error(std::string("--picture-area: ") + e.what());
    }
  }
  if (!o.export_strokes.empty() && !o.figue_brushes) {
    if (!have_doc) usage_error("--export-strokes needs --boxes, --paint or --find-dirt");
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
  if (have_area) {
    Json a = Json::array();
    for (int v : area) a.push(v);
    masks["picture_area"] = a;
  }
  Sequence original_seq;
  if (additional) {
    original_seq = discover(o.additional_source, false, false);
    for (int t : targets)
      if (!original_seq.files.count(t + o.additional_offset))
        input_error("--additional-source: frame " + std::to_string(t + o.additional_offset) + " (the original of frame " +
                    std::to_string(t) + ") is not in " + original_seq.pattern);
    Json a = Json::object();
    a["pattern"] = original_seq.pattern;
    a["offset"] = o.additional_offset;
    a["note"] = "nothing is cleaned; statistics compare the output with the original";
    summary["additional_source"] = a;
  }
  summary["masks"] = masks;

  // ---- output
  const WriteSpec spec = output_spec(o, first_info, [&](const std::string& m) { warn(m); });
  const Format out_format = spec.format;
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
  for (auto& kv : original_seq.files) {
    input_dirs.insert(canonical_or_absolute(kv.second).parent_path());
    input_files.insert(canonical_or_absolute(kv.second));
  }
  for (auto* f : {&o.boxes_file, &o.paint_file})
    if (!f->empty()) input_files.insert(canonical_or_absolute(*f));
  if (!out_dir.empty()) {
    out_files = output_files(o, out_dir, seq.files, targets, out_format, first_info.format, input_dirs, input_files);
    if (o.save_maps) {
      const fs::path md = canonical_or_absolute(o.maps_dir);
      if (input_dirs.count(md)) output_error("--recovery-maps must not be an input folder");
    }
  }
  check_json_path(o, input_files);
  summary["output"] = output_json(out_dir, spec, first_info.format);

  // ---- repeated-frame cadence
  cadence::Map cad = cadence::identity(clip_first, clip_last);
  if (repeat_mode == 1) {
    cad = cadence::fixed(clip_first, clip_last, o.values.i("repeat_count"), o.values.i("repeat_phase"));
    note("repeated frames: " + cad.summary());
  } else if (repeat_mode == 2 && !o.dry_run) {
    // Validate headers of the whole clip before reading for cadence detection.
    for (int f = clip_first; f <= clip_last; ++f) {
      ImageInfo info;
      try {
        info = read_info(seq.files.at(f));
      } catch (const std::exception& e) {
        input_error(e.what());
      }
      if (info.width != w || info.height != h)
        input_error(seq.files.at(f) + " is " + std::to_string(info.width) + "x" + std::to_string(info.height) + ", the clip is " + std::to_string(w) + "x" + std::to_string(h));
    }
    std::vector<double> diffs(size_t(clip_last - clip_first + 1), 0.0);
    std::vector<float> prev_rgb;
    for (int f = clip_first; f <= clip_last; ++f) {
      Image im;
      try {
        im = read_image(seq.files.at(f));
      } catch (const std::exception& e) {
        input_error(e.what());
      }
      std::vector<float> cur_rgb(size_t(w) * h * 3);
      if (im.info.channels == 3) {
        cur_rgb = std::move(im.pixels);
      } else if (im.info.channels == 4) {
        for (size_t k = 0; k < size_t(w) * h; ++k) {
          cur_rgb[k * 3] = im.pixels[k * 4];
          cur_rgb[k * 3 + 1] = im.pixels[k * 4 + 1];
          cur_rgb[k * 3 + 2] = im.pixels[k * 4 + 2];
        }
      } else {
        for (size_t k = 0; k < size_t(w) * h; ++k) cur_rgb[k * 3] = cur_rgb[k * 3 + 1] = cur_rgb[k * 3 + 2] = im.pixels[k];
      }
      if (f > clip_first) diffs[size_t(f - clip_first)] = cadence::difference(prev_rgb.data(), cur_rgb.data(), w, h);
      prev_rgb = std::move(cur_rgb);
    }
    cad = cadence::detect(clip_first, clip_last, diffs, o.values.d("repeat_tolerance"));
    note("repeated frames (detected): " + cad.summary());
  }
  if (repeat_mode != 0) {
    Json rj = Json::object();
    rj["mode"] = repeat_mode == 1 ? "every_n_frames" : "detect";
    if (repeat_mode == 2 && o.dry_run) {
      rj["note"] = "cadence detected at render time";
    } else {
      rj["distinct_frames"] = cad.count();
      rj["shot_frames"] = cad.frames();
      rj["signature"] = cad.signature();
      rj["summary"] = cad.summary();
    }
    summary["repeat"] = rj;
  }

  const auto vrange = cad.virtualRange();
  const int v_first = vrange[0], v_last = vrange[1];
  std::map<int, std::vector<int>> v_to_targets;
  for (int t : targets) v_to_targets[cad.toVirtual(t)].push_back(t);
  std::vector<int> v_targets;
  v_targets.reserve(v_to_targets.size());
  for (auto& kv : v_to_targets) v_targets.push_back(kv.first);

  // ---- plan: which virtual frames are cleaned in which pass
  struct Pass {
    int origin, count;           // engine sequence in virtual frame space: first virtual frame and frame count
    std::vector<int> outputs;    // virtual frames to finish and write
    std::set<int> context_out;   // virtual frames to clean & score for Figue check neighbours (subset or superset of outputs)
  };
  std::vector<Pass> passes;
  std::vector<int> untouched;  // Spanish virtual frames without strokes: written unchanged, never cleaned
  auto doc_active = [&](int f) { return have_doc && paint::anyOn(doc, f); };
  auto mask_file = [&](int f) -> const std::string* {
    auto it = mask_seq.files.find(f + o.mask_offset);
    return it == mask_seq.files.end() ? nullptr : &it->second;
  };
  auto build_passes = [&]() {
    passes.clear();
    untouched.clear();
    if (additional) return;  // nothing is cleaned
    if (windowed) {
      for (int vf : v_targets) {
        bool active = false;
        for (int t : v_to_targets.at(vf)) {
          if (have_doc ? doc_active(t) : mask_file(t) != nullptr) { active = true; break; }
        }
        if (!active) {
          untouched.push_back(vf);
          continue;
        }
        const int first = std::max(v_first, vf - 8), last = std::min(v_last, vf + 3);
        passes.push_back({first, last - first + 1, {vf}, {vf}});
      }
    } else {
      std::set<int> needed_set;
      for (int vf : v_targets) {
        needed_set.insert(vf);
        if (figue_check) {
          int va = vf, vb = vf;
          adr_recovery_neighbours(vf, v_first, v_last, &va, &vb);
          needed_set.insert(va);
          needed_set.insert(vb);
        }
      }
      std::vector<int> needed(needed_set.begin(), needed_set.end());
      std::set<int> target_set(v_targets.begin(), v_targets.end());
      for (size_t k = 0; k < needed.size(); ++k) {
        const int vf = needed[k];
        if (passes.empty() || (o.warmup >= 0 && vf - (passes.back().context_out.empty() ? vf : *passes.back().context_out.rbegin() + 1) > o.warmup)) {
          const int origin = o.warmup < 0 ? v_first : std::max(v_first, vf - o.warmup);
          passes.push_back({origin, v_last - origin + 1, {}, {}});
        }
        passes.back().context_out.insert(vf);
        if (target_set.count(vf)) passes.back().outputs.push_back(vf);
      }
    }
  };
  build_passes();
  auto record_plan = [&]() {
    Json plan = Json::object();
    Json pj = Json::array();
    for (auto& p : passes) {
      Json j = Json::object();
      j["first_source"] = cad.toHost(p.origin);
      j["last_output"] = cad.toHost(p.outputs.back());
      j["sequence_frames"] = p.count;
      j["outputs"] = int(p.outputs.size());
      pj.push(j);
    }
    plan["route"] = additional ? "additional-source" : windowed ? "spanish-window" : "sequence";
    plan["passes"] = pj;
    if (windowed) plan["unchanged_frames"] = int(untouched.size());
    summary["plan"] = plan;
  };
  record_plan();

  // ---- validate every frame header that will be read
  std::set<int> to_read;
  for (auto& p : passes) {
    const int last_ctx = p.context_out.empty() ? p.outputs.back() : *p.context_out.rbegin();
    const int stop = std::min(v_last, last_ctx + 3);
    for (int vf = p.origin; vf <= stop; ++vf) to_read.insert(cad.toHost(vf));
    if (auto_recovery)
      for (int vf : p.context_out) {
        int a, b;
        adr_recovery_neighbours(vf, v_first, v_last, &a, &b);
        to_read.insert(cad.toHost(a));
        to_read.insert(cad.toHost(b));
      }
  }
  if (o.figue_brushes) {
    for (int vf : v_targets) {
      int a, b;
      adr_recovery_neighbours(vf, v_first, v_last, &a, &b);
      to_read.insert(cad.toHost(vf));
      to_read.insert(cad.toHost(a));
      to_read.insert(cad.toHost(b));
      const int first = std::max(v_first, vf - 8), last = std::min(v_last, vf + 3);
      for (int f = first; f <= last; ++f) to_read.insert(cad.toHost(f));
    }
  }
  for (int vf : untouched) to_read.insert(cad.toHost(vf));
  for (int t : targets) to_read.insert(t);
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
  if (additional)
    for (int t : targets) {
      const std::string& file = original_seq.files.at(t + o.additional_offset);
      ImageInfo info;
      try {
        info = read_info(file);
      } catch (const std::exception& e) {
        input_error(e.what());
      }
      if (info.width != w || info.height != h)
        input_error("The additional source is " + std::to_string(info.width) + "x" + std::to_string(info.height) +
                    "; it must match the processed picture (" + std::to_string(w) + "x" + std::to_string(h) + "): " + file);
    }
  if (have_doc && !have_area && !doc.strokes.empty() && !o.figue_brushes &&
      std::none_of(targets.begin(), targets.end(), [&](int t) { return paint::anyOn(doc, t); }))
    warn("none of the strokes is on a requested frame: check their frame numbers (and --paint-offset)");
  std::string mpath, fpath;
  MapStore saved_maps, new_maps;
  if (reuse_maps) {
    if (!load_maps(o.reuse_maps_dir, saved_maps))
      input_error("--reuse-recovery-maps: no usable maps.json in " + o.reuse_maps_dir + " (save the maps with --recovery-maps)");
    if (saved_maps.dirt_check)
      input_error("--reuse-recovery-maps: the maps in " + o.reuse_maps_dir + " were saved with --dirt-check on; save them without it");
    if (saved_maps.width != w || saved_maps.height != h)
      input_error("--reuse-recovery-maps: the maps in " + o.reuse_maps_dir + " are for another frame size");
    std::error_code ec;
    for (int t : targets)
      if (!saved_maps.frames.count(t) || !fs::is_regular_file(map_path(o.reuse_maps_dir, t), ec))
        input_error("--reuse-recovery-maps: no saved map for frame " + std::to_string(t) + " in " + o.reuse_maps_dir);
    const std::string model = model_path(o, exe);
    if (!model.empty() && fs::is_regular_file(model, ec) && file_sha256(model) != saved_maps.model_sha)
      input_error("--reuse-recovery-maps: the maps in " + o.reuse_maps_dir + " were calculated with another recovery model");
    Json m = Json::object();
    m["reused_maps"] = o.reuse_maps_dir;
    m["sha256"] = saved_maps.model_sha;
    m["confidence"] = o.values.d("recovery_confidence");
    summary["recovery_model"] = m;
  } else if (auto_recovery) {
    mpath = model_path(o, exe);
    std::error_code ec;
    if (mpath.empty() || !fs::is_regular_file(mpath, ec))
      throw Failure(kEngine, "engine", "auto recovery model not found (" + (mpath.empty() ? std::string("no path") : mpath) + "); use --recovery-model");
    Json m = Json::object();
    m["path"] = mpath;
    new_maps.width = w;
    new_maps.height = h;
    new_maps.dirt_check = figue_check;
    new_maps.model_sha = file_sha256(mpath);
    m["sha256"] = new_maps.model_sha;
    m["confidence"] = o.values.d("recovery_confidence");
    summary["recovery_model"] = m;
  }
  if (figue_check || o.figue_brushes) {
    fpath = figue_model_path(o, exe);
    std::error_code ec;
    if (fpath.empty() || !fs::is_regular_file(fpath, ec))
      throw Failure(kEngine, "engine", "dirt detection model not found (" + (fpath.empty() ? std::string("no path") : fpath) + "); use --dirt-model");
    Json fm = Json::object();
    fm["path"] = fpath;
    fm["sha256"] = file_sha256(fpath);
    summary["figue_model"] = fm;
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
  std::unique_ptr<adr_context, void (*)(adr_context*)> context(
      additional ? nullptr : adr_context_create(o.backend.c_str(), error, sizeof error), adr_context_destroy);
  if (!additional && !context) throw Failure(kEngine, "engine", std::string("no usable backend (") + o.backend + "): " + error);
  Json backend = Json::object();
  backend["requested"] = o.backend;
  if (context) {
    backend["backend"] = adr_context_backend(context.get());
    backend["device"] = adr_context_device_name(context.get());
    backend["reciprocal_table"] = adr_reciprocal_table() ? adr_reciprocal_table() : "";
    backend["init_ms"] = std::round(ms_since(t_ctx));
    summary["backend"] = backend;
    note(std::string("engine on ") + adr_context_backend(context.get()) + " / " + adr_context_device_name(context.get()));
    if (!std::strcmp(adr_context_backend(context.get()), "cpu")) note("running on the CPU, which is much slower than a GPU");
  } else {
    backend["backend"] = "none";  // additional source: nothing is cleaned
    summary["backend"] = backend;
  }
  std::unique_ptr<adr_recovery, void (*)(adr_recovery*)> recovery(nullptr, adr_recovery_destroy);
  if (auto_recovery && !reuse_maps) {
    recovery.reset(adr_recovery_create(context.get(), mpath.c_str(), error, sizeof error));
    if (!recovery) throw Failure(kEngine, "engine", std::string("auto recovery model unavailable (") + mpath + "): " + error);
  }
  std::unique_ptr<adr_figue, void (*)(adr_figue*)> figue(nullptr, adr_figue_destroy);
  if (figue_check || o.figue_brushes) {
    figue.reset(adr_figue_create(context.get(), fpath.c_str(), error, sizeof error));
    if (!figue) throw Failure(kEngine, "engine", std::string("dirt detection model unavailable (") + fpath + "): " + error);
  }

  // ---- render
  const double t_render = now();
  FrameCache cache(seq.files);
  if (o.figue_brushes) {
    if (!have_doc) {
      doc.width = w;
      doc.height = h;
      have_doc = true;
    }
    int added = 0;
    for (int vf : v_targets) {
      int va = vf, vb = vf;
      adr_recovery_neighbours(vf, v_first, v_last, &va, &vb);
      const FramePtr cur = cache.get(cad.toHost(vf));
      const FramePtr prev = cache.get(cad.toHost(va));
      const FramePtr next = cache.get(cad.toHost(vb));
      std::array<adr_figue_box, ADR_FIND_DIRT_MAX_BOXES> boxes{};
      const int nboxes = adr_find_dirt(figue.get(), prev->rgb.data(), cur->rgb.data(), next->rgb.data(), w, h,
                                       boxes.data(), int(boxes.size()), error, sizeof error);
      if (nboxes < 0) throw Failure(kProcessing, "dirt_detection", std::string("finding dirt, frame ") + std::to_string(cad.toHost(vf)) + ": " + error);
      const auto span = cad.hostSpan(vf, vf);
      for (int n = 0; n < nboxes; ++n) {
        if (doc.strokes.size() >= 4096) break;
        const auto& b = boxes[size_t(n)];
        paint::Stroke s;
        s.id = doc.nextId++;
        s.first = span[0];
        s.last = span[1];
        s.shape = paint::Shape::Rectangle;
        s.softness = .25;
        s.diameter = std::max(double(b.x1 - b.x0), double(b.y1 - b.y0));
        s.points = {{double(b.x0) / w, 1.0 - double(b.y0) / h, 1.0}, {double(b.x1) / w, 1.0 - double(b.y1) / h, 1.0}};
        doc.strokes.push_back(std::move(s));
        ++added;
      }
      if (doc.strokes.size() >= 4096) break;
    }
    note("find dirt: added " + std::to_string(added) + " strokes across " + std::to_string(v_targets.size()) + " frames");
    if (!o.export_strokes.empty()) {
      std::ofstream out(o.export_strokes, std::ios::binary | std::ios::trunc);
      out << paint::encode(doc);
      if (!out) output_error("cannot write " + o.export_strokes);
    }
    masks["strokes"] = int(doc.strokes.size());
    masks["figue_brushes"] = added;
    summary["masks"] = masks;
    build_passes();
    record_plan();
  }
  adr_finish_settings fs_settings;
  adr_finish_settings_default(&fs_settings);
  fs_settings.mask_mode = spanish ? ADR_MASK_SPANISH : ADR_MASK_RECOVERY;
  fs_settings.view = o.values.i("view");
  fs_settings.difference_threshold = o.values.d("difference_threshold");
  fs_settings.red_intensity = o.values.d("red_intensity");
  fs_settings.red_opacity = o.values.d("red_opacity");
  fs_settings.gray_background = o.values.d("gray_background");
  fs_settings.difference_gain = o.values.d("difference_gain");
  fs_settings.hf_sigma = o.values.d("hf_sigma");
  fs_settings.hf_gain = o.values.d("hf_gain");
  // High frequency is display only, with opaque alpha (High frequency view spec v1).
  const bool opaque_alpha = fs_settings.view == ADR_VIEW_HIGH_FREQUENCY;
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
    FramePtr src;                 // representative film frame (for byte-identical repeats)
    FramePtr header_src;          // target host frame (keeps its own header/alpha)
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
    const Frame& hdr = job.header_src ? *job.header_src : src;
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
    ws.like = &hdr.info;
    try {
      st.clipped_samples = write_image(st.output, ws, w, h, out, hdr.alpha.empty() || opaque_alpha ? nullptr : hdr.alpha.data());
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

  auto dispatch_group = [&](int vf, const FramePtr& rep_src, const std::vector<float>& cleaned,
                            const std::vector<float>& enc, const std::vector<uint8_t>& probability,
                            const std::vector<uint8_t>& matte, bool have_matte, bool cleaned_frame,
                            double engine_ms, double recovery_ms, int spots, int fboxes, uint64_t fvetoed,
                            const std::string& route, int unmatched = -1, uint64_t unmatched_px = 0) {
    const auto& group_targets = v_to_targets.at(vf);
    for (size_t gi = 0; gi < group_targets.size(); ++gi) {
      const int t = group_targets[gi];
      FrameStats& st = by_frame.at(t);
      st.route = gi == 0 ? route : (route + "-copy");
      st.engine_ms = gi == 0 ? engine_ms : 0.0;
      st.recovery_ms = gi == 0 ? recovery_ms : 0.0;
      st.read_ms = rep_src->read_ms;
      if (have_matte) {
        st.spots_scored = spots;
        st.matte_pixels = uint64_t(std::count(matte.begin(), matte.end(), uint8_t(1)));
      }
      if (fboxes >= 0) {
        st.figue_boxes = fboxes;
        st.figue_vetoed = fvetoed;
      }
      if (unmatched >= 0) {
        st.unmatched_spots = unmatched;
        st.unmatched_pixels = unmatched_px;
      }
      if (o.save_maps && have_matte) {
        std::ofstream pgm(map_path(o.maps_dir, t).string(), std::ios::binary);
        pgm << "P5\n" << w << " " << h << "\n255\n";
        pgm.write(reinterpret_cast<const char*>(probability.data()), std::streamsize(probability.size()));
        if (!pgm) throw Failure(kOutput, "output", "cannot write the probability map for frame " + std::to_string(t));
      }
      auto job = std::make_shared<DeliverJob>();
      job->t = t;
      job->src = rep_src;
      job->header_src = t == cad.toHost(vf) ? rep_src : cache.get(t);
      job->cleaned_frame = cleaned_frame;
      if (cleaned_frame) job->cleaned = cleaned;
      if (!enc.empty()) job->enc = enc;
      if (have_matte) {
        job->matte = matte;
        job->have_matte = true;
      }
      drain(max_pending - 1);
      pending.push_back({t, std::async(std::launch::async, [&complete, job] { complete(*job); })});
    }
  };

  // The cleaned picture a probability map belongs to (code values, as auto recovery sees it).
  auto cleaned_sha = [&](const float* rep) {
    adr_tools::Sha256 sha;
    sha.update(rep, samples * sizeof(float));
    return sha.hex();
  };
  auto remember_map = [&](int vf, const float* rep, int spots) {
    if (!o.save_maps) return;
    const std::string sha = cleaned_sha(rep);
    for (int t : v_to_targets.at(vf)) new_maps.frames[t] = {sha, spots};
  };

  // Hands one virtual frame over for finishing (when figue_check is off).
  auto deliver = [&](int vf, const FramePtr& src, const float* cleaned_ptr, double engine_ms, bool cleaned_frame,
                     const std::string& route) {
    std::vector<float> cleaned, enc;
    if (cleaned_frame) cleaned.assign(cleaned_ptr, cleaned_ptr + samples);
    std::vector<uint8_t> probability, matte;
    bool have_matte = false;
    int spots = -1;
    double recovery_ms = 0;
    if (auto_recovery && cleaned_frame) {
      const double tr = now();
      const float* rep = cleaned.data();
      if (cineon) {
        enc.resize(samples);
        adr_cineon_delta(src->rgb.data(), cleaned.data(), enc.data(), samples);
        rep = enc.data();
      }
      if (reuse_maps) {
        const int t = v_to_targets.at(vf).front();
        const MapEntry& entry = saved_maps.frames.at(t);
        if (cleaned_sha(rep) != entry.sha)
          input_error("--reuse-recovery-maps: the saved map of frame " + std::to_string(t) +
                      " belongs to another cleaned picture (the frames or the cleaning settings changed); run again with --recovery-maps");
        probability = read_map(o.reuse_maps_dir, t, w, h);
        spots = entry.spots;
      } else {
        int va = vf, vb = vf;
        adr_recovery_neighbours(vf, v_first, v_last, &va, &vb);
        const FramePtr prev = cache.get(cad.toHost(va)), next = cache.get(cad.toHost(vb));
        probability.assign(size_t(pixels), 0);
        spots = adr_recovery_frame(recovery.get(), prev->rgb.data(), src->rgb.data(), next->rgb.data(), rep, w, h,
                                   size_t(w) * 12, ADR_RECOVERY_INPUT_VIDEO, probability.data(), error, sizeof error);
        if (spots < 0) throw Failure(kProcessing, "recovery", std::string("auto recovery frame ") + std::to_string(cad.toHost(vf)) + ": " + error);
        remember_map(vf, rep, spots);
      }
      matte.resize(size_t(pixels));
      adr_recovery_matte(probability.data(), size_t(pixels), o.values.d("recovery_confidence"), matte.data());
      have_matte = true;
      recovery_ms = ms_since(tr);
    }
    dispatch_group(vf, src, cleaned, enc, probability, matte, have_matte, cleaned_frame, engine_ms, recovery_ms, spots, -1, 0, route);
  };

  int exit_code = kOk;
  try {
    // Additional source: the input is the repaired picture and the additional source its original.
    for (size_t k = 0; additional && k < targets.size(); ++k) {
      const int t = targets[k];
      failed_frame = t;
      for (size_t ahead = k + 1; ahead < std::min(targets.size(), k + 4); ++ahead) cache.prefetch(targets[ahead]);
      const FramePtr processed = cache.get(t);
      FramePtr original;
      try {
        original = load_frame(original_seq.files.at(t + o.additional_offset));
      } catch (const std::exception& e) {
        input_error(e.what());
      }
      FrameStats& st = by_frame.at(t);
      st.route = "additional-source";
      st.read_ms = processed->read_ms + original->read_ms;
      auto job = std::make_shared<DeliverJob>();
      job->t = t;
      job->src = original;
      job->header_src = processed;
      job->cleaned_frame = true;
      job->cleaned = processed->rgb;
      drain(max_pending - 1);
      pending.push_back({t, std::async(std::launch::async, [&complete, job] { complete(*job); })});
      cache.evict_below(t + 1);
    }
    // Untouched Spanish frames: no strokes, nothing to repair: the source unchanged.
    for (int vf : untouched) {
      const int rep_t = cad.toHost(vf);
      failed_frame = rep_t;
      const FramePtr src = cache.get(rep_t);
      deliver(vf, src, src->rgb.data(), 0, false, "unchanged");
      cache.evict_below(rep_t + 1);
    }
    std::vector<float> out(samples);
    for (auto& pass : passes) {
      std::unique_ptr<adr_sequence, void (*)(adr_sequence*)> sequence(
          adr_sequence_create(context.get(), &engine, w, h, pass.count, error, sizeof error), adr_sequence_destroy);
      if (!sequence) throw Failure(kProcessing, "engine", std::string("sequence: ") + error);
      std::set<int> wanted_out(pass.outputs.begin(), pass.outputs.end());
      const int last_ctx = pass.context_out.empty() ? pass.outputs.back() : *pass.context_out.rbegin();
      double engine_ms = 0;

      // Figue check holds restored frames briefly until both neighbours are ready.
      struct RestoredEntry {
        int vf = 0;
        FramePtr src;
        std::vector<float> cleaned, enc, picture;
        std::vector<uint8_t> prob;
        int spots = -1, unmatched = 0, unmatched_px = 0;
        double engine_ms = 0, recovery_ms = 0;
        bool dispatched = false;
      };
      std::map<int, RestoredEntry> figue_buf;
      const double conf = o.values.d("recovery_confidence");
      const uint8_t cut = uint8_t(1 + std::nearbyint(conf * 254.0));
      auto flush_figue = [&]() {
        for (auto& kv : figue_buf) {
          auto& cur = kv.second;
          if (cur.dispatched || !wanted_out.count(cur.vf)) continue;
          int va = cur.vf, vb = cur.vf;
          adr_recovery_neighbours(cur.vf, v_first, v_last, &va, &vb);
          auto ia = figue_buf.find(va), ib = figue_buf.find(vb);
          if (ia == figue_buf.end() || ib == figue_buf.end()) continue;
          const double tf = now();
          std::array<adr_figue_box, ADR_FIGUE_MAX_BOXES> boxes{};
          const int nboxes = adr_figue_frame(figue.get(), ia->second.picture.data(), cur.picture.data(),
                                             ib->second.picture.data(), w, h, boxes.data(), error, sizeof error);
          if (nboxes < 0)
            throw Failure(kProcessing, "dirt_detection", std::string("dirt check, frame ") + std::to_string(cad.toHost(cur.vf)) + ": " + error);
          uint64_t vetoed = 0;
          for (int n = 0; n < nboxes; ++n) {
            const auto& b = boxes[size_t(n)];
            for (int y = std::max(0, b.y0); y < std::min(h, b.y1); ++y)
              for (int x = std::max(0, b.x0); x < std::min(w, b.x1); ++x) {
                auto& v = cur.prob[size_t(y) * w + x];
                if (v > 1) { v = 1; ++vetoed; }
              }
          }
          std::vector<uint8_t> matte(static_cast<size_t>(pixels));
          adr_recovery_matte(cur.prob.data(), size_t(pixels), conf, matte.data());
          cur.recovery_ms += ms_since(tf);
          cur.dispatched = true;
          dispatch_group(cur.vf, cur.src, cur.cleaned, cur.enc, cur.prob, matte, true, true, cur.engine_ms,
                         cur.recovery_ms, cur.spots, nboxes, vetoed, "sequence", cur.unmatched, uint64_t(cur.unmatched_px));
        }
        // Evict frames no longer needed by any undispatched target in this pass.
        std::set<int> needed;
        for (int wf : wanted_out) {
          auto it = figue_buf.find(wf);
          if (it != figue_buf.end() && it->second.dispatched) continue;
          int va = wf, vb = wf;
          adr_recovery_neighbours(wf, v_first, v_last, &va, &vb);
          needed.insert(wf);
          needed.insert(va);
          needed.insert(vb);
        }
        for (auto it = figue_buf.begin(); it != figue_buf.end();) {
          if (!needed.count(it->first)) it = figue_buf.erase(it);
          else ++it;
        }
      };

      for (;;) {
        const int next_out = adr_sequence_next_output(sequence.get());
        if (next_out < 0 || pass.origin + next_out > last_ctx) break;
        const int vframe = pass.origin + next_out;
        const bool want = pass.context_out.count(vframe) != 0;
        const double te = now();
        const int produced = want ? adr_sequence_pull(sequence.get(), out.data(), size_t(w) * 12, error, sizeof error)
                                  : adr_sequence_skip(sequence.get(), error, sizeof error);
        engine_ms += ms_since(te);
        if (produced < -1) throw Failure(kProcessing, "engine", std::string("render: ") + error);
        if (produced == -1) {
          const int src_index = adr_sequence_next_source(sequence.get());
          if (src_index < 0) throw Failure(kProcessing, "engine", "the engine sequence stalled");
          const int src_vf = pass.origin + src_index;
          const int src_frame = cad.toHost(src_vf);
          failed_frame = src_frame;
          const FramePtr src = cache.get(src_frame);
          for (int ahead = 1; ahead <= 3; ++ahead)
            if (src_vf + ahead <= std::min(v_last, last_ctx + 3)) cache.prefetch(cad.toHost(src_vf + ahead));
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
        const int rep_frame = cad.toHost(vframe);
        failed_frame = rep_frame;
        if (figue_check) {
          const double tr = now();
          RestoredEntry entry;
          entry.vf = vframe;
          entry.src = cache.get(rep_frame);
          entry.cleaned.assign(out.data(), out.data() + samples);
          const float* rep = entry.cleaned.data();
          if (cineon) {
            entry.enc.resize(samples);
            adr_cineon_delta(entry.src->rgb.data(), entry.cleaned.data(), entry.enc.data(), samples);
            rep = entry.enc.data();
          }
          int va = vframe, vb = vframe;
          adr_recovery_neighbours(vframe, v_first, v_last, &va, &vb);
          const FramePtr prev = cache.get(cad.toHost(va)), next = cache.get(cad.toHost(vb));
          entry.prob.assign(size_t(pixels), 0);
          entry.spots = adr_recovery_frame(recovery.get(), prev->rgb.data(), entry.src->rgb.data(), next->rgb.data(), rep, w, h,
                                           size_t(w) * 12, ADR_RECOVERY_INPUT_VIDEO, entry.prob.data(), error, sizeof error);
          if (entry.spots < 0)
            throw Failure(kProcessing, "recovery", std::string("auto recovery frame ") + std::to_string(rep_frame) + ": " + error);
          // Dirt check, neighbour test: spots found in neither neighbouring frame keep their repair.
          entry.unmatched = adr_dirt_unmatched(prev->rgb.data(), entry.src->rgb.data(), next->rgb.data(), rep, w, h,
                                               entry.prob.data(), &entry.unmatched_px, error, sizeof error);
          if (entry.unmatched < 0)
            throw Failure(kProcessing, "dirt_check", std::string("dirt check, frame ") + std::to_string(rep_frame) + ": " + error);
          if (wanted_out.count(vframe)) remember_map(vframe, rep, entry.spots);
          entry.picture.resize(samples);
          for (size_t k = 0; k < size_t(pixels); ++k)
            for (int c = 0; c < 3; ++c)
              entry.picture[k * 3 + c] = entry.prob[k] >= cut ? entry.src->rgb[k * 3 + c] : rep[k * 3 + c];
          entry.engine_ms = engine_ms;
          entry.recovery_ms = ms_since(tr);
          engine_ms = 0;
          figue_buf.emplace(vframe, std::move(entry));
          flush_figue();
        } else {
          deliver(vframe, cache.get(rep_frame), out.data(), engine_ms, true, windowed ? "window" : "sequence");
          engine_ms = 0;
        }
        // Keep the frames the engine and auto recovery may still need.
        const int keep_vf = windowed ? std::max(v_first, vframe - 8) : std::max(v_first, vframe - 2);
        cache.evict_below(cad.toHost(keep_vf));
      }
      if (figue_check) flush_figue();
      sequence.reset();
      adr_context_trim(context.get());
      if (windowed) cache.evict_below(cad.toHost(std::max(v_first, pass.outputs.back() - 8)));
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
  if (context) adr_context_memory(context.get(), &allocated, &peak);
  if (o.save_maps && !new_maps.frames.empty()) save_maps_json(o.maps_dir, new_maps);
  if (o.save_defaults && exit_code == kOk) {
    const fs::path file = user_defaults_file(spanish ? 1 : 0);
    save_user_defaults(spanish ? 1 : 0, o.values, file);
    Json d = summary.find("cleaning_defaults") ? summary["cleaning_defaults"] : Json::object();
    d["saved"] = file.string();
    d["method"] = method_name(spanish ? 1 : 0);
    summary["cleaning_defaults"] = d;
  }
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

// adr high-frequency: the High frequency view of existing frames, without cleaning (to check
// frames cleaned elsewhere: DustBuster+, Phoenix, by hand). Each frame is filtered on its own
// from its file values; no neighbouring frames are read and no GPU is used.
int Runner::run_high_frequency() {
  const double t_start = now();
  summary["tool"] = "adr";
  summary["version"] = ADR_CLI_VERSION;
  summary["engine"] = adr_version();
  Json args = Json::array();
  for (auto& a : o.argv) args.push(a);
  summary["command"] = args;
  summary["dry_run"] = o.dry_run;
  summary["options"] = options_json(o);
  summary["delivery"] = false;  // a view is for review, never a delivery

  // Options that belong to cleaning.
  std::vector<std::string> wrong;
  if (!o.clip.empty()) wrong.push_back("--clip");
  if (o.warmup != 8) wrong.push_back("--warmup");
  if (!o.mask.empty()) wrong.push_back("--mask");
  if (o.mask_offset) wrong.push_back("--mask-offset");
  if (!o.boxes_file.empty()) wrong.push_back("--boxes");
  if (!o.paint_file.empty()) wrong.push_back("--paint");
  if (o.paint_offset) wrong.push_back("--paint-offset");
  if (!o.export_strokes.empty()) wrong.push_back("--export-strokes");
  if (o.spanish_route != "auto") wrong.push_back("--spanish-route");
  if (!o.recovery_model.empty()) wrong.push_back("--recovery-model");
  if (!o.figue_model.empty()) wrong.push_back("--figue-model");
  if (o.figue_brushes) wrong.push_back("--figue-brushes");
  if (o.save_maps) wrong.push_back("--recovery-maps");
  if (!o.reuse_maps_dir.empty()) wrong.push_back("--reuse-recovery-maps");
  if (!o.picture_area.empty()) wrong.push_back("--picture-area");
  if (!o.additional_source.empty()) wrong.push_back("--additional-source");
  if (o.additional_offset) wrong.push_back("--additional-source-offset");
  if (o.factory_settings) wrong.push_back("--factory-settings");
  if (o.load_defaults) wrong.push_back("--load-defaults");
  if (o.save_defaults) wrong.push_back("--save-defaults");
  if (o.backend != "auto") wrong.push_back("--backend");
  if (!o.reciprocal_table.empty()) wrong.push_back("--reciprocal-table");
  for (auto& n : o.values.changed)
    if (n != "hf_sigma" && n != "hf_gain" && !(n == "view" && o.values.i("view") == ADR_VIEW_HIGH_FREQUENCY))
      wrong.push_back(n);
  if (!wrong.empty()) {
    std::string list;
    for (auto& w : wrong) list += (list.empty() ? "" : ", ") + w;
    usage_error("adr high-frequency only renders the view (no cleaning); these do not apply: " + list);
  }
  if (o.input.empty()) usage_error("no input: use -i INPUT (adr help)");
  if (!o.dry_run && o.output.empty()) usage_error("no output folder: use -o DIR (adr help)");

  Sequence seq = discover(o.input, o.single, false);
  std::vector<int> targets;
  if (!o.frames.empty() && lower(o.frames) != "all") targets = parse_frames(o.frames);
  else if (seq.from_file && o.frames.empty()) targets.push_back(seq.file_frame);
  else for (auto& kv : seq.files) targets.push_back(kv.first);
  for (int f : targets)
    if (!seq.files.count(f)) input_error("frame " + std::to_string(f) + " is not in " + seq.pattern);
  ImageInfo first_info;
  try {
    first_info = read_info(seq.files.at(targets.front()));
  } catch (const std::exception& e) {
    input_error(e.what());
  }
  const int w = first_info.width, h = first_info.height;
  Json input = input_json(o, seq, first_info);
  input["frames_requested"] = int(targets.size());
  input["first_frame"] = targets.front();
  input["last_frame"] = targets.back();
  summary["input"] = input;
  const double sigma = o.values.d("hf_sigma"), gain = o.values.d("hf_gain");
  Json view = Json::object();
  view["name"] = "high_frequency";
  view["spec"] = "fabiocolor-high-frequency-view.v1";
  view["hf_sigma"] = sigma;
  view["hf_gain"] = gain;
  summary["view"] = view;

  const WriteSpec spec = output_spec(o, first_info, [&](const std::string& m) { warn(m); });
  const fs::path out_dir = o.output.empty() ? fs::path() : canonical_or_absolute(o.output);
  std::set<fs::path> input_dirs, input_files;
  for (auto& kv : seq.files) {
    input_dirs.insert(canonical_or_absolute(kv.second).parent_path());
    input_files.insert(canonical_or_absolute(kv.second));
  }
  std::map<int, std::string> out_files;
  if (!out_dir.empty()) out_files = output_files(o, out_dir, seq.files, targets, spec.format, first_info.format, input_dirs, input_files);
  check_json_path(o, input_files);
  Json output = output_json(out_dir, spec, first_info.format);
  if (spec.channels == 4) output["alpha"] = "opaque";
  summary["output"] = output;

  for (int f : targets) {
    ImageInfo info;
    try {
      info = read_info(seq.files.at(f));
    } catch (const std::exception& e) {
      input_error(e.what());
    }
    if (info.width != w || info.height != h)
      input_error(seq.files.at(f) + " is " + std::to_string(info.width) + "x" + std::to_string(info.height) + ", the sequence is " + std::to_string(w) + "x" + std::to_string(h));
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
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (!fs::is_directory(out_dir, ec)) output_error("cannot create the output folder " + out_dir.string());

  struct HfStats {
    std::string status = "pending", output, error;
    double read_ms = 0, filter_ms = 0, write_ms = 0;
    uint64_t clipped = 0;
    std::string sha;
  };
  std::map<int, HfStats> by_frame;
  for (int t : targets) by_frame[t].output = out_files.at(t);
  const double t_render = now();
  int written = 0, exit_code = kOk;
  int failed_frame = std::numeric_limits<int>::min();
  auto record_error = [&](int code, const std::string& kind, const std::string& message) {
    exit_code = code;
    if (by_frame.count(failed_frame)) {
      by_frame[failed_frame].status = "failed";
      by_frame[failed_frame].error = message;
    }
    Json err = Json::object();
    err["code"] = code;
    err["kind"] = kind;
    err["message"] = message;
    if (failed_frame != std::numeric_limits<int>::min()) err["frame"] = failed_frame;
    summary["error"] = err;
    if (progress) std::cerr << "adr: error: " << message << "\n";
  };
  try {
    FrameCache cache(seq.files);
    for (size_t i = 0; i < targets.size(); ++i) {
      const int t = targets[i];
      failed_frame = t;
      for (size_t ahead = 1; ahead <= 2 && i + ahead < targets.size(); ++ahead) cache.prefetch(targets[i + ahead]);
      const FramePtr src = cache.get(t);
      HfStats& st = by_frame.at(t);
      st.read_ms = src->read_ms;
      const double tf = now();
      std::vector<float> picture(src->rgb);
      if (adr_high_frequency(picture.data(), w, h, sigma, gain))
        throw Failure(kProcessing, "processing", "high frequency view of frame " + std::to_string(t) + " failed (out of memory?)");
      st.filter_ms = ms_since(tf);
      if (o.hash) {
        adr_tools::Sha256 sha;
        sha.update(picture.data(), picture.size() * sizeof(float));
        st.sha = sha.hex();
      }
      const double tw = now();
      WriteSpec ws = spec;
      ws.like = &src->info;
      try {
        st.clipped = write_image(st.output, ws, w, h, picture.data(), nullptr);  // alpha opaque
      } catch (const std::exception& e) {
        throw Failure(kOutput, "output", e.what());
      }
      st.write_ms = ms_since(tw);
      st.status = "written";
      ++written;
      cache.evict_below(t + 1);
      if (progress) {
        char line[256];
        std::snprintf(line, sizeof line, "frame %d (%d/%d) high frequency: %.0f ms", t, written, int(targets.size()),
                      st.read_ms + st.filter_ms + st.write_ms);
        note(line);
      }
    }
  } catch (const Failure& e) {
    record_error(e.code, e.kind, e.what());
  } catch (const std::exception& e) {
    record_error(kProcessing, "processing", e.what());
  }
  Json frames = Json::array();
  auto r2 = [](double v) { return std::round(v * 100) / 100; };
  for (auto& kv : by_frame) {
    const HfStats& s = kv.second;
    Json j = Json::object();
    j["frame"] = kv.first;
    j["status"] = s.status;
    j["source"] = seq.files.at(kv.first);
    j["output"] = s.output;
    if (!s.error.empty()) j["error"] = s.error;
    if (s.status == "written") {
      Json t = Json::object();
      t["read"] = r2(s.read_ms);
      t["filter"] = r2(s.filter_ms);
      t["write"] = r2(s.write_ms);
      t["total"] = r2(s.read_ms + s.filter_ms + s.write_ms);
      j["ms"] = t;
      j["clipped_samples"] = s.clipped;
      if (!s.sha.empty()) j["output_sha256"] = s.sha;
    }
    frames.push(j);
  }
  summary["frames"] = frames;
  Json totals = Json::object();
  totals["frames_requested"] = int(targets.size());
  totals["frames_written"] = written;
  totals["frames_failed"] = int(targets.size()) - written;
  totals["seconds"] = std::round((now() - t_start) * 1000) / 1000;
  const double secs = now() - t_render;
  totals["render_seconds"] = std::round(secs * 1000) / 1000;
  totals["frames_per_second"] = secs > 0 ? std::round(written / secs * 1000) / 1000 : 0.0;
  summary["totals"] = totals;
  summary["warnings"] = warnings;
  summary["ok"] = exit_code == kOk;
  return exit_code;
}

// adr controls: everything an agent can set, from the same tables that parse the command line.
Json describe_controls() {
  auto strings = [](const std::vector<const char*>& v) {
    Json a = Json::array();
    for (auto* x : v) a.push(x);
    return a;
  };
  Json j = Json::object();
  j["tool"] = "adr";
  j["version"] = ADR_CLI_VERSION;
  j["engine"] = adr_version();
  j["stage_order"] = strings(stage_order());
  j["ofx_id_note"] = "ofx_id is the plugin's parameter identifier; clip:NAME is an input of the plugin; an empty list is command line only";
  j["out_of_range"] = "refused with exit code 2, never clamped";
  Json list = controls_json(nullptr);
  for (size_t k = 0; k < list.a.size(); ++k) {
    const Control& c = controls()[k];
    Json& e = list.a[k];
    e["option"] = "--" + std::string(c.name == std::string("figue_check") ? "dirt_check" : c.name);
    for (char& ch : e["option"].s) if (ch == '_') ch = '-';
    e["ofx_id"] = c.name;  // names are the plugin's own parameter identifiers
    e["stage"] = stage_of(c);
    for (auto& kv : e.o)
      if (kv.first == "hint") kv.first = "description";
    if (*active_when(c.name)) e["active_when"] = active_when(c.name);
    if (c.name == std::string("repeat_phase")) e["note"] = "Taken modulo repeat_count, as in the plugin.";
    if (c.cleaning && std::string(c.name) != "enabled" && std::string(c.name) != "encoding" && factory_value(c, 1) != c.initial)
      e["spanish_factory_value"] = control_value_json(c, factory_value(c, 1));
  }
  j["controls"] = list;
  Json opts = Json::array();
  for (auto& x : options()) {
    Json e = Json::object();
    e["option"] = x.name;
    e["value"] = *x.value ? Json(x.value) : Json(nullptr);
    e["default"] = *x.fallback ? Json(x.fallback) : Json(nullptr);
    e["stage"] = x.stage;
    e["ofx_id"] = strings(x.ofx_ids);
    e["description"] = x.description;
    opts.push(e);
  }
  j["options"] = opts;
  Json only = Json::array();
  for (auto& x : plugin_only()) {
    Json e = Json::object();
    e["ofx_id"] = x.ofx_id;
    e["reason"] = x.reason;
    only.push(e);
  }
  j["plugin_only"] = only;
  Json guide = Json::array();
  for (auto& line : guide_lines()) guide.push(line);
  j["guide"] = guide;
  return j;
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
  if (command == "controls") {
    std::cout << describe_controls().dump(2) << "\n";
    return kOk;
  }
  if (command == "guide") {
    for (auto& line : guide_lines()) std::cout << line << "\n";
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
  if (command != "clean" && command != "info" && command != "high-frequency") {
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
    code = command == "high-frequency" ? runner.run_high_frequency() : runner.run(argv[0], command == "info");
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
