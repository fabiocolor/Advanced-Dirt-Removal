// Plugin parity host: loads the built OFX plugin binary (dlopen/LoadLibrary),
// renders frames through it exactly as an OFX host does, and prints the
// SHA-256 of every rendered float32 RGB frame as JSON. The command-line tool's
// per-frame output_sha256 must match (cli/tests/parity.py drives both).
//
//   adr_plugin_parity --plugin AdvancedDirtRemoval.ofx --input PATTERN --clip A-B --frames A-B
//       [--host nuke|resolve] [--set name=value ...] [--mask PATTERN] [--mask-offset N]
//       [--original PATTERN]  (the Additional source input)
//       [--paint FILE] [--recovery-folder DIR] [--dump DIR]
//
// --host resolve presents itself as DaVinci Resolve (viewer painting, windowed
// Spanish cleaning); --host nuke as a canvas host with a Mask input.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../../engine/tools/sha256.h"
#include "../src/image_io.h"
#include "ofxCore.h"
#include "ofxImageEffect.h"
#include "ofxInteract.h"
#include "ofxMessage.h"
#include "ofxParam.h"
#include "ofxProperty.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

struct Properties {
  std::map<std::string, std::vector<int>> ints;
  std::map<std::string, std::vector<double>> doubles;
  std::map<std::string, std::vector<std::string>> strings;
  std::map<std::string, std::vector<void*>> pointers;
};
Properties& P(OfxPropertySetHandle p) { return *reinterpret_cast<Properties*>(p); }
OfxPropertySetHandle H(Properties& p) { return reinterpret_cast<OfxPropertySetHandle>(&p); }

template <class T>
OfxStatus set_item(std::map<std::string, std::vector<T>>& m, const char* k, int i, T v) {
  auto& a = m[k];
  if (int(a.size()) <= i) a.resize(size_t(i) + 1);
  a[size_t(i)] = v;
  return kOfxStatOK;
}
template <class T>
OfxStatus get_item(std::map<std::string, std::vector<T>>& m, const char* k, int i, T* v) {
  auto it = m.find(k);
  if (it == m.end() || i < 0 || i >= int(it->second.size())) return kOfxStatErrUnknown;
  *v = it->second[size_t(i)];
  return kOfxStatOK;
}
OfxStatus setInt(OfxPropertySetHandle p, const char* k, int i, int v) { return set_item(P(p).ints, k, i, v); }
OfxStatus getInt(OfxPropertySetHandle p, const char* k, int i, int* v) { return get_item(P(p).ints, k, i, v); }
OfxStatus setDouble(OfxPropertySetHandle p, const char* k, int i, double v) { return set_item(P(p).doubles, k, i, v); }
OfxStatus getDouble(OfxPropertySetHandle p, const char* k, int i, double* v) { return get_item(P(p).doubles, k, i, v); }
OfxStatus setPointer(OfxPropertySetHandle p, const char* k, int i, void* v) { return set_item(P(p).pointers, k, i, v); }
OfxStatus getPointer(OfxPropertySetHandle p, const char* k, int i, void** v) { return get_item(P(p).pointers, k, i, v); }
OfxStatus setString(OfxPropertySetHandle p, const char* k, int i, const char* v) { return set_item(P(p).strings, k, i, std::string(v)); }
OfxStatus getString(OfxPropertySetHandle p, const char* k, int i, char** v) {
  auto it = P(p).strings.find(k);
  if (it == P(p).strings.end() || i < 0 || i >= int(it->second.size())) return kOfxStatErrUnknown;
  *v = const_cast<char*>(it->second[size_t(i)].data());
  return kOfxStatOK;
}
OfxStatus setIntN(OfxPropertySetHandle p, const char* k, int n, const int* v) { for (int i = 0; i < n; ++i) setInt(p, k, i, v[i]); return kOfxStatOK; }
OfxStatus getIntN(OfxPropertySetHandle p, const char* k, int n, int* v) { for (int i = 0; i < n; ++i) if (auto s = getInt(p, k, i, &v[i])) return s; return kOfxStatOK; }
OfxStatus setDoubleN(OfxPropertySetHandle p, const char* k, int n, const double* v) { for (int i = 0; i < n; ++i) setDouble(p, k, i, v[i]); return kOfxStatOK; }
OfxStatus getDoubleN(OfxPropertySetHandle p, const char* k, int n, double* v) { for (int i = 0; i < n; ++i) if (auto s = getDouble(p, k, i, &v[i])) return s; return kOfxStatOK; }
OfxStatus setStringN(OfxPropertySetHandle p, const char* k, int n, const char* const* v) { for (int i = 0; i < n; ++i) setString(p, k, i, v[i]); return kOfxStatOK; }
OfxStatus getStringN(OfxPropertySetHandle p, const char* k, int n, char** v) { for (int i = 0; i < n; ++i) if (auto s = getString(p, k, i, &v[i])) return s; return kOfxStatOK; }
OfxStatus setPointerN(OfxPropertySetHandle p, const char* k, int n, void* const* v) { for (int i = 0; i < n; ++i) setPointer(p, k, i, v[i]); return kOfxStatOK; }
OfxStatus getPointerN(OfxPropertySetHandle p, const char* k, int n, void** v) { for (int i = 0; i < n; ++i) if (auto s = getPointer(p, k, i, &v[i])) return s; return kOfxStatOK; }
OfxStatus propReset(OfxPropertySetHandle, const char*) { return kOfxStatOK; }
OfxStatus propGetDimension(OfxPropertySetHandle p, const char* k, int* n) {
  auto& s = P(p);
  if (s.ints.count(k)) *n = int(s.ints[k].size());
  else if (s.doubles.count(k)) *n = int(s.doubles[k].size());
  else if (s.strings.count(k)) *n = int(s.strings[k].size());
  else if (s.pointers.count(k)) *n = int(s.pointers[k].size());
  else return kOfxStatErrUnknown;
  return kOfxStatOK;
}

// ---- parameters: the value lives in the parameter's default property.
struct Parameter {
  Properties props;
  std::string type;
};
using ParamSet = std::map<std::string, Parameter>;
bool is_int_type(const std::string& t) {
  return t == kOfxParamTypeChoice || t == kOfxParamTypeBoolean || t == kOfxParamTypeInteger;
}
OfxStatus paramDefine(OfxParamSetHandle s, const char* t, const char* n, OfxPropertySetHandle* p) {
  auto& v = (*reinterpret_cast<ParamSet*>(s))[n];
  v.type = t;
  *p = H(v.props);
  return kOfxStatOK;
}
OfxStatus paramGetHandle(OfxParamSetHandle s, const char* n, OfxParamHandle* h, OfxPropertySetHandle* p) {
  auto& set = *reinterpret_cast<ParamSet*>(s);
  auto it = set.find(n);
  if (it == set.end()) return kOfxStatErrUnknown;
  *h = reinterpret_cast<OfxParamHandle>(&it->second);
  if (p) *p = H(it->second.props);
  return kOfxStatOK;
}
OfxStatus paramGetPropertySet(OfxParamHandle h, OfxPropertySetHandle* p) { *p = H(reinterpret_cast<Parameter*>(h)->props); return kOfxStatOK; }
void read_value(Parameter& p, va_list a) {
  if (p.type == kOfxParamTypeString) {
    auto& s = p.props.strings[kOfxParamPropDefault];
    if (s.empty()) s.push_back("");
    *va_arg(a, char**) = const_cast<char*>(s[0].data());
  } else if (is_int_type(p.type)) {
    auto& v = p.props.ints[kOfxParamPropDefault];
    if (v.empty()) v.push_back(0);
    *va_arg(a, int*) = v[0];
  } else {
    auto& v = p.props.doubles[kOfxParamPropDefault];
    if (v.empty()) v.push_back(0);
    *va_arg(a, double*) = v[0];
  }
}
OfxStatus paramGetValue(OfxParamHandle h, ...) {
  va_list a;
  va_start(a, h);
  read_value(*reinterpret_cast<Parameter*>(h), a);
  va_end(a);
  return kOfxStatOK;
}
OfxStatus paramGetValueAtTime(OfxParamHandle h, OfxTime t, ...) {
  va_list a;
  va_start(a, t);
  read_value(*reinterpret_cast<Parameter*>(h), a);
  va_end(a);
  return kOfxStatOK;
}
OfxStatus paramSetValue(OfxParamHandle h, ...) {
  auto& p = *reinterpret_cast<Parameter*>(h);
  va_list a;
  va_start(a, h);
  if (p.type == kOfxParamTypeString) p.props.strings[kOfxParamPropDefault] = {va_arg(a, const char*)};
  else if (is_int_type(p.type)) p.props.ints[kOfxParamPropDefault] = {va_arg(a, int)};
  else p.props.doubles[kOfxParamPropDefault] = {va_arg(a, double)};
  va_end(a);
  return kOfxStatOK;
}
OfxStatus paramEditBegin(OfxParamSetHandle, const char*) { return kOfxStatOK; }
OfxStatus paramEditEnd(OfxParamSetHandle) { return kOfxStatOK; }

// ---- clips and images
struct HostImage {
  Properties props;
  std::vector<float> data;
};
struct Clip {
  Properties props;
  std::string role;
  std::map<int, std::unique_ptr<HostImage>> images;
};
struct Effect {
  Properties props;
  ParamSet params;
  Clip source, output, mask, original;
};
Effect& E(OfxImageEffectHandle e) { return *reinterpret_cast<Effect*>(e); }
Clip& clip_named(Effect& e, const std::string& n) {
  return n == "Source" ? e.source : n == "Output" ? e.output : n == "Mask" ? e.mask : e.original;
}

std::map<int, std::string> source_files, mask_files, original_files;
int width = 0, height = 0;
std::map<std::string, std::shared_ptr<adrcli::Image>> decoded;
std::shared_ptr<adrcli::Image> decode(const std::string& path) {
  auto it = decoded.find(path);
  if (it != decoded.end()) return it->second;
  auto im = std::make_shared<adrcli::Image>(adrcli::read_image(path));
  if (decoded.size() > 24) decoded.clear();
  decoded[path] = im;
  return im;
}

// An OFX image: bottom-up rows, float, from top-down interleaved pixels.
std::unique_ptr<HostImage> make_image(const float* pixels, int w, int h, int channels, bool output) {
  auto im = std::make_unique<HostImage>();
  im->data.assign(size_t(w) * h * channels, output ? -999.f : 0.f);
  if (!output)
    for (int y = 0; y < h; ++y)
      std::memcpy(&im->data[size_t(h - 1 - y) * w * channels], &pixels[size_t(y) * w * channels], size_t(w) * channels * 4);
  auto p = H(im->props);
  setString(p, kOfxImageEffectPropPixelDepth, 0, kOfxBitDepthFloat);
  setString(p, kOfxImageEffectPropComponents, 0, channels == 1 ? kOfxImageComponentAlpha : channels == 3 ? kOfxImageComponentRGB : kOfxImageComponentRGBA);
  setString(p, kOfxImageEffectPropPreMultiplication, 0, kOfxImageUnPreMultiplied);
  setDouble(p, kOfxImagePropPixelAspectRatio, 0, 1.);
  setDouble(p, kOfxImageEffectPropRenderScale, 0, 1.);
  setDouble(p, kOfxImageEffectPropRenderScale, 1, 1.);
  setString(p, kOfxImagePropField, 0, kOfxImageFieldNone);
  int b[] = {0, 0, w, h};
  setIntN(p, kOfxImagePropBounds, 4, b);
  setIntN(p, kOfxImagePropRegionOfDefinition, 4, b);
  setInt(p, kOfxImagePropRowBytes, 0, w * channels * 4);
  setPointer(p, kOfxImagePropData, 0, im->data.data());
  return im;
}

std::string failure;
int maskOffset = 0;
OfxStatus clipGetImage(OfxImageClipHandle c, OfxTime t, const OfxRectD*, OfxPropertySetHandle* p) {
  auto& clip = *reinterpret_cast<Clip*>(c);
  const int f = int(t);
  try {
    if (!clip.images.count(f)) {
      if (clip.role == "Output") {
        clip.images[f] = make_image(nullptr, width, height, 3, true);
      } else if (clip.role == "Source" || clip.role == "Original") {
        auto& files = clip.role == "Source" ? source_files : original_files;
        auto it = files.find(f);
        if (it == files.end()) return kOfxStatFailed;
        auto im = decode(it->second);
        std::vector<float> rgb(size_t(width) * height * 3);
        const int ch = im->info.channels;
        for (size_t k = 0; k < size_t(width) * height; ++k)
          for (int c3 = 0; c3 < 3; ++c3) rgb[k * 3 + size_t(c3)] = im->pixels[k * size_t(ch) + size_t(ch == 1 ? 0 : c3)];
        clip.images[f] = make_image(rgb.data(), width, height, 3, false);
      } else if (clip.role == "Mask") {
        auto it = mask_files.find(f + maskOffset);
        if (it == mask_files.end()) return kOfxStatFailed;
        auto im = decode(it->second);
        clip.images[f] = make_image(im->pixels.data(), im->info.width, im->info.height, im->info.channels, false);
      } else {
        return kOfxStatFailed;
      }
    }
  } catch (const std::exception& e) {
    failure = e.what();
    return kOfxStatFailed;
  }
  *p = H(clip.images[f]->props);
  return kOfxStatOK;
}
OfxStatus clipReleaseImage(OfxPropertySetHandle) { return kOfxStatOK; }
OfxStatus clipGetRegionOfDefinition(OfxImageClipHandle, OfxTime, OfxRectD* r) {
  *r = {0, 0, double(width), double(height)};
  return kOfxStatOK;
}
OfxStatus getPropertySet(OfxImageEffectHandle e, OfxPropertySetHandle* p) { *p = H(E(e).props); return kOfxStatOK; }
OfxStatus getParamSet(OfxImageEffectHandle e, OfxParamSetHandle* p) { *p = reinterpret_cast<OfxParamSetHandle>(&E(e).params); return kOfxStatOK; }
OfxStatus clipDefine(OfxImageEffectHandle e, const char* n, OfxPropertySetHandle* p) {
  auto& c = clip_named(E(e), n);
  c.role = n;
  *p = H(c.props);
  return kOfxStatOK;
}
OfxStatus clipGetHandle(OfxImageEffectHandle e, const char* n, OfxImageClipHandle* c, OfxPropertySetHandle* p) {
  auto& clip = clip_named(E(e), n);
  clip.role = n;
  *c = reinterpret_cast<OfxImageClipHandle>(&clip);
  if (p) *p = H(clip.props);
  return kOfxStatOK;
}
OfxStatus clipGetPropertySet(OfxImageClipHandle c, OfxPropertySetHandle* p) { *p = H(reinterpret_cast<Clip*>(c)->props); return kOfxStatOK; }
int abortFn(OfxImageEffectHandle) { return 0; }
std::string lastMessage;
OfxStatus message(void*, const char*, const char*, const char* format, ...) {
  char buffer[4096];
  va_list a;
  va_start(a, format);
  std::vsnprintf(buffer, sizeof buffer, format, a);
  va_end(a);
  lastMessage = buffer;
  return kOfxStatOK;
}

OfxPropertySuiteV1 propertySuite{};
OfxParameterSuiteV1 parameterSuite{};
OfxImageEffectSuiteV1 effectSuite{};
OfxMessageSuiteV1 messageSuite{};
OfxInteractSuiteV1 interactSuite{};
bool resolveHost = false;
const void* fetchSuite(OfxPropertySetHandle, const char* s, int v) {
  if (v != 1) return nullptr;
  if (!std::strcmp(s, kOfxPropertySuite)) return &propertySuite;
  if (!std::strcmp(s, kOfxParameterSuite)) return &parameterSuite;
  if (!std::strcmp(s, kOfxImageEffectSuite)) return &effectSuite;
  if (!std::strcmp(s, kOfxMessageSuite)) return &messageSuite;
  if (!std::strcmp(s, kOfxInteractSuite) && resolveHost) return &interactSuite;
  return nullptr;
}

std::vector<int> parse_range(const std::string& s) {
  std::vector<int> out;
  std::stringstream ss(s);
  std::string part;
  while (std::getline(ss, part, ',')) {
    const size_t dash = part.find('-', 1);
    const int a = std::stoi(part), b = dash == std::string::npos ? a : std::stoi(part.substr(dash + 1));
    for (int f = a; f <= b; ++f) out.push_back(f);
  }
  return out;
}

std::map<int, std::string> list_pattern(const std::string& pattern, int first, int last, bool required) {
  std::map<int, std::string> out;
  for (int f = first; f <= last; ++f) {
    char name[4096];
    std::snprintf(name, sizeof name, pattern.c_str(), f);
    if (std::ifstream(name).good()) out[f] = name;
    else if (required) throw std::runtime_error(std::string("missing ") + name);
  }
  return out;
}

void env(const char* k, const std::string& v) {
#ifdef _WIN32
  _putenv_s(k, v.c_str());
#else
  setenv(k, v.c_str(), 1);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  std::string plugin_path, input, clip, frames, mask, original, paint_file, recovery_folder, dump;
  std::vector<std::pair<std::string, std::string>> sets;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) { std::cerr << "missing value for " << a << "\n"; std::exit(2); }
      return argv[++i];
    };
    if (a == "--plugin") plugin_path = next();
    else if (a == "--input") input = next();
    else if (a == "--clip") clip = next();
    else if (a == "--frames") frames = next();
    else if (a == "--host") resolveHost = next() == "resolve";
    else if (a == "--mask") mask = next();
    else if (a == "--original") original = next();
    else if (a == "--mask-offset") maskOffset = std::stoi(next());
    else if (a == "--paint") paint_file = next();
    else if (a == "--recovery-folder") recovery_folder = next();
    else if (a == "--dump") dump = next();
    else if (a == "--set") {
      const std::string v = next();
      const size_t eq = v.find('=');
      sets.emplace_back(v.substr(0, eq), v.substr(eq + 1));
    } else {
      std::cerr << "unknown argument " << a << "\n";
      return 2;
    }
  }
  if (plugin_path.empty() || input.empty() || clip.empty() || frames.empty()) {
    std::cerr << "usage: adr_plugin_parity --plugin P.ofx --input PATTERN --clip A-B --frames A-B [...]\n";
    return 2;
  }
  try {
    const auto range = parse_range(clip);
    source_files = list_pattern(input, range.front(), range.back(), true);
    if (!mask.empty()) mask_files = list_pattern(mask, range.front() + maskOffset, range.back() + maskOffset, false);
    if (!original.empty()) original_files = list_pattern(original, range.front(), range.back(), true);
    const auto info = adrcli::read_info(source_files.begin()->second);
    width = info.width;
    height = info.height;

#ifdef _WIN32
    HMODULE lib = LoadLibraryA(plugin_path.c_str());
    if (!lib) throw std::runtime_error("cannot load " + plugin_path);
    auto getPlugin = reinterpret_cast<OfxPlugin* (*)(int)>(GetProcAddress(lib, "OfxGetPlugin"));
#else
    void* lib = dlopen(plugin_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) throw std::runtime_error(std::string("cannot load plugin: ") + dlerror());
    auto getPlugin = reinterpret_cast<OfxPlugin* (*)(int)>(dlsym(lib, "OfxGetPlugin"));
#endif
    if (!getPlugin) throw std::runtime_error("plugin has no OfxGetPlugin");
    propertySuite = {setPointer, setString, setDouble, setInt, setPointerN, setStringN, setDoubleN, setIntN,
                     getPointer, getString, getDouble, getInt, getPointerN, getStringN, getDoubleN, getIntN,
                     propReset, propGetDimension};
    parameterSuite.paramDefine = paramDefine;
    parameterSuite.paramGetHandle = paramGetHandle;
    parameterSuite.paramGetPropertySet = paramGetPropertySet;
    parameterSuite.paramGetValue = paramGetValue;
    parameterSuite.paramGetValueAtTime = paramGetValueAtTime;
    parameterSuite.paramSetValue = paramSetValue;
    parameterSuite.paramEditBegin = paramEditBegin;
    parameterSuite.paramEditEnd = paramEditEnd;
    effectSuite.getPropertySet = getPropertySet;
    effectSuite.getParamSet = getParamSet;
    effectSuite.clipDefine = clipDefine;
    effectSuite.clipGetHandle = clipGetHandle;
    effectSuite.clipGetPropertySet = clipGetPropertySet;
    effectSuite.clipGetImage = clipGetImage;
    effectSuite.clipReleaseImage = clipReleaseImage;
    effectSuite.clipGetRegionOfDefinition = clipGetRegionOfDefinition;
    effectSuite.abort = abortFn;
    messageSuite.message = message;

    Properties hostProps;
    setString(H(hostProps), kOfxPropName, 0, resolveHost ? "DaVinciResolve" : "uk.co.thefoundry.nuke");
    setString(H(hostProps), kOfxPropLabel, 0, resolveHost ? "DaVinci Resolve" : "Nuke");
    OfxHost host{H(hostProps), fetchSuite};
    OfxPlugin* plugin = getPlugin(0);
    plugin->setHost(&host);
    auto call = [&](const char* action, OfxImageEffectHandle h, OfxPropertySetHandle in, const char* what) {
      const OfxStatus s = plugin->mainEntry(action, h, in, nullptr);
      if (s != kOfxStatOK && s != kOfxStatReplyDefault)
        throw std::runtime_error(std::string(what) + " failed (status " + std::to_string(s) + "): " + lastMessage + (failure.empty() ? "" : " / " + failure));
    };
    call(kOfxActionLoad, nullptr, nullptr, "load");
    Effect effect;
    auto handle = reinterpret_cast<OfxImageEffectHandle>(&effect);
    Properties ctx;
    setString(H(ctx), kOfxImageEffectPropContext, 0, kOfxImageEffectContextFilter);
    call(kOfxActionDescribe, handle, nullptr, "describe");
    call(kOfxImageEffectActionDescribeInContext, handle, H(ctx), "describe in context");

    // Parameter values: the requested controls, the paint document and the matte folder.
    auto apply = [&]() {
      for (auto& kv : sets) {
        auto it = effect.params.find(kv.first);
        if (it == effect.params.end()) throw std::runtime_error("plugin has no parameter " + kv.first);
        auto& p = it->second;
        if (p.type == kOfxParamTypeString) p.props.strings[kOfxParamPropDefault] = {kv.second};
        else if (is_int_type(p.type)) p.props.ints[kOfxParamPropDefault] = {std::stoi(kv.second)};
        else p.props.doubles[kOfxParamPropDefault] = {std::stod(kv.second)};
      }
    };
    if (!paint_file.empty()) {
      std::ifstream in(paint_file, std::ios::binary);
      std::stringstream b;
      b << in.rdbuf();
      sets.emplace_back("paint_data", b.str());
    }
    if (!recovery_folder.empty()) sets.emplace_back("recovery_folder", recovery_folder);
    apply();
    const double fr[] = {double(range.front()), double(range.back())};
    setDoubleN(H(effect.source.props), kOfxImageEffectPropFrameRange, 2, fr);
    for (Clip* c : {&effect.source, &effect.output, &effect.mask, &effect.original}) {
      setString(H(c->props), kOfxImageClipPropFieldOrder, 0, kOfxImageFieldNone);
      setInt(H(c->props), kOfxImageClipPropConnected, 0, c == &effect.mask ? !mask.empty() : c == &effect.original ? !original.empty() : true);
    }
    setDouble(H(effect.props), kOfxImageEffectPropFrameRate, 0, 24);
    call(kOfxActionCreateInstance, handle, nullptr, "create instance");
    apply();  // creation may restore saved settings; the requested values win

    std::cout << "{\n  \"plugin\": \"" << plugin_path << "\",\n  \"host\": \"" << (resolveHost ? "resolve" : "nuke") << "\",\n  \"frames\": [";
    bool first = true;
    for (int f : parse_range(frames)) {
      Properties args;
      setDouble(H(args), kOfxPropTime, 0, f);
      const double scale[] = {1, 1};
      setDoubleN(H(args), kOfxImageEffectPropRenderScale, 2, scale);
      const int window[] = {0, 0, width, height};
      setIntN(H(args), kOfxImageEffectPropRenderWindow, 4, window);
      setString(H(args), kOfxImageEffectPropFieldToRender, 0, kOfxImageFieldNone);
      call(kOfxImageEffectActionRender, handle, H(args), ("render frame " + std::to_string(f)).c_str());
      // Output: bottom-up OFX rows back to top-down RGB.
      auto& out = *effect.output.images.at(f);
      std::vector<float> rgb(size_t(width) * height * 3);
      for (int y = 0; y < height; ++y)
        std::memcpy(&rgb[size_t(y) * width * 3], &out.data[size_t(height - 1 - y) * width * 3], size_t(width) * 12);
      adr_tools::Sha256 sha;
      sha.update(rgb.data(), rgb.size() * sizeof(float));
      std::cout << (first ? "" : ",") << "\n    {\"frame\": " << f << ", \"output_sha256\": \"" << sha.hex() << "\"}";
      first = false;
      if (!dump.empty()) {
        std::ofstream d(dump + "/plugin-" + std::to_string(f) + ".f32", std::ios::binary);
        d.write(reinterpret_cast<const char*>(rgb.data()), std::streamsize(rgb.size() * 4));
      }
      effect.output.images.erase(f);
      for (auto it = effect.source.images.begin(); it != effect.source.images.end();)
        it = it->first < f - 12 ? effect.source.images.erase(it) : std::next(it);
      effect.mask.images.erase(f);
    }
    std::cout << "\n  ]\n}\n";
    call(kOfxActionDestroyInstance, handle, nullptr, "destroy instance");
    call(kOfxActionUnload, nullptr, nullptr, "unload");
  } catch (const std::exception& e) {
    std::cerr << "adr_plugin_parity: " << e.what() << "\n";
    return 1;
  }
  return 0;
}
