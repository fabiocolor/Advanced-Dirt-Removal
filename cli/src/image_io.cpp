// DPX, OpenEXR (scanline) and PGM/PPM reading and writing.
#include "image_io.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>

#if ADR_CLI_HAVE_ZLIB
#include <zlib.h>
#endif

namespace adrcli {
void exr_piz_decode(const uint8_t* src, size_t n, std::vector<uint8_t>& out, const std::vector<int>& channel_types,
                    int width, int lines);
namespace {

[[noreturn]] void fail(const std::string& path, const std::string& what) { throw std::runtime_error(path + ": " + what); }

std::vector<uint8_t> read_file(const std::string& path, size_t limit = 0) {
  std::ifstream in(path, std::ios::binary);
  if (!in) fail(path, "cannot open");
  std::vector<uint8_t> data;
  if (limit) {
    data.resize(limit);
    in.read(reinterpret_cast<char*>(data.data()), std::streamsize(limit));
    data.resize(size_t(in.gcount()));
  } else {
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0) fail(path, "cannot read");
    in.seekg(0);
    data.resize(size_t(size));
    in.read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size()));
    if (!in) fail(path, "read failed");
  }
  return data;
}

void write_file(const std::string& path, const std::vector<uint8_t>& data) {
  // Written beside the target and renamed, so a failed write never leaves a partial frame.
  const std::string tmp = path + ".adr-partial";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) fail(path, "cannot create");
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    out.close();
    if (!out) {
      std::remove(tmp.c_str());
      fail(path, "write failed (disk full?)");
    }
  }
#ifdef _WIN32
  std::remove(path.c_str());
#endif
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    fail(path, "cannot rename the written frame into place");
  }
}

uint32_t rd32(const uint8_t* p, bool be) {
  return be ? (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]
            : (uint32_t(p[3]) << 24) | (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | p[0];
}
uint16_t rd16(const uint8_t* p, bool be) { return be ? uint16_t((p[0] << 8) | p[1]) : uint16_t((p[1] << 8) | p[0]); }
void wr32(uint8_t* p, uint32_t v, bool be) {
  if (be) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
  } else {
    p[3] = uint8_t(v >> 24); p[2] = uint8_t(v >> 16); p[1] = uint8_t(v >> 8); p[0] = uint8_t(v);
  }
}
void wr16(uint8_t* p, uint16_t v, bool be) {
  if (be) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); } else { p[1] = uint8_t(v >> 8); p[0] = uint8_t(v); }
}

// Integer code with round-half-to-even of clamp(v, 0, 1) * max. Counts the samples whose code
// the clamp changes (further than half a code outside the range, or NaN).
inline uint32_t quantize(float v, uint32_t max, uint64_t& clipped) {
  if (!(v >= 0.f)) { if (std::isnan(v) || double(v) * max < -.5) ++clipped; return 0; }
  if (v > 1.f) { if (double(v) * max > max + .5) ++clipped; return max; }
  const double scaled = double(v) * max;
  const double lower = std::floor(scaled), fraction = scaled - lower;
  uint32_t r = uint32_t(lower);
  if (fraction > .5 || (fraction == .5 && (r & 1))) ++r;
  return std::min(r, max);
}

// ---------------------------------------------------------------- DPX
constexpr uint32_t kDpxMagic = 0x53445058;  // "SDPX"

ImageInfo dpx_info(const std::string& path, const std::vector<uint8_t>& h) {
  if (h.size() < 2048) fail(path, "not a DPX file (header too short)");
  ImageInfo info;
  info.format = Format::Dpx;
  const uint32_t magic = rd32(h.data(), true);
  if (magic == kDpxMagic) info.big_endian = true;
  else if (rd32(h.data(), false) == kDpxMagic) info.big_endian = false;
  else fail(path, "not a DPX file");
  const bool be = info.big_endian;
  info.data_offset = rd32(&h[4], be);
  const int orientation = rd16(&h[768], be), elements = rd16(&h[770], be);
  info.width = int(rd32(&h[772], be));
  info.height = int(rd32(&h[776], be));
  if (elements < 1) fail(path, "DPX has no image element");
  if (elements > 1) fail(path, "DPX with several image elements is not supported");
  if (orientation != 0) fail(path, "DPX orientation " + std::to_string(orientation) + " is not supported (left-to-right, top-to-bottom only)");
  info.descriptor = h[800];
  info.transfer = h[801];
  info.colorimetric = h[802];
  info.bits = h[803];
  info.packing = rd16(&h[804], be);
  const int encoding = rd16(&h[806], be);
  const uint32_t element_offset = rd32(&h[808], be);
  if (element_offset && element_offset != 0xffffffffu) info.data_offset = element_offset;
  info.eol_padding = rd32(&h[812], be);
  if (info.eol_padding == 0xffffffffu) info.eol_padding = 0;
  if (encoding != 0) fail(path, "run-length encoded DPX is not supported");
  switch (info.descriptor) {
    case 50: info.channels = 3; break;
    case 51: info.channels = 4; break;
    case 6: case 4: case 1: case 2: case 3: info.channels = 1; break;
    default: fail(path, "DPX descriptor " + std::to_string(info.descriptor) + " is not supported (RGB, RGBA or one channel)");
  }
  if (info.width <= 0 || info.height <= 0 || info.width > 65535 || info.height > 65535) fail(path, "invalid DPX size");
  if (!(info.bits == 8 || info.bits == 10 || info.bits == 12 || info.bits == 16))
    fail(path, "DPX bit depth " + std::to_string(info.bits) + " is not supported (8, 10, 12 or 16)");
  if (info.bits == 10 && !(info.packing == 1 || info.packing == 2))
    fail(path, "10-bit DPX packing " + std::to_string(info.packing) + " is not supported (filled, method A or B)");
  if (info.bits == 12 && !(info.packing == 1 || info.packing == 2)) fail(path, "12-bit DPX must be filled (packing 1 or 2)");
  if (info.data_offset < 1664) fail(path, "invalid DPX image data offset");
  return info;
}

size_t dpx_row_bytes(const ImageInfo& i) {
  const size_t samples = size_t(i.width) * i.channels;
  switch (i.bits) {
    case 8: return samples + i.eol_padding;
    case 10: return (samples + 2) / 3 * 4 + i.eol_padding;
    case 12: case 16: return samples * 2 + i.eol_padding;
  }
  return 0;
}

void dpx_decode(const std::string& path, const std::vector<uint8_t>& file, Image& im) {
  const auto& i = im.info;
  const bool be = i.big_endian;
  const size_t rb = dpx_row_bytes(i), samples = size_t(i.width) * i.channels;
  if (file.size() < i.data_offset + rb * size_t(i.height) - i.eol_padding) fail(path, "DPX file is truncated");
  im.pixels.resize(samples * size_t(i.height));
  const float max = float((1u << i.bits) - 1);
  for (int y = 0; y < i.height; ++y) {
    const uint8_t* row = file.data() + i.data_offset + rb * size_t(y);
    float* out = im.pixels.data() + samples * size_t(y);
    if (i.bits == 8) {
      for (size_t k = 0; k < samples; ++k) out[k] = float(row[k]) / max;
    } else if (i.bits == 16) {
      for (size_t k = 0; k < samples; ++k) out[k] = float(rd16(row + 2 * k, be)) / max;
    } else if (i.bits == 12) {
      for (size_t k = 0; k < samples; ++k) {
        const uint16_t v = rd16(row + 2 * k, be);
        out[k] = float(i.packing == 1 ? v >> 4 : v & 0xfff) / max;
      }
    } else {  // 10-bit: three samples per 32-bit word
      const int shift = i.packing == 2 ? 0 : 2;
      for (size_t k = 0; k < samples; ++k) {
        const uint32_t word = rd32(row + 4 * (k / 3), be);
        const int slot = int(k % 3);
        out[k] = float((word >> (shift + 10 * (2 - slot))) & 0x3ff) / max;
      }
    }
  }
}

std::vector<uint8_t> dpx_fresh_header(int width, int height, int channels, int bits, bool be, int transfer, int colorimetric) {
  std::vector<uint8_t> h(2048, 0);
  wr32(&h[0], kDpxMagic, be);
  wr32(&h[4], 2048, be);
  std::memcpy(&h[8], "V2.0", 4);
  wr32(&h[20], 1, be);      // ditto key: new frame
  wr32(&h[24], 1664, be);   // generic section size
  wr32(&h[28], 384, be);    // industry section size
  wr32(&h[32], 0, be);      // user data size
  std::snprintf(reinterpret_cast<char*>(&h[160]), 100, "%s", "Advanced Dirt Removal");
  wr32(&h[660], 0xffffffffu, be);  // encryption key: none
  wr16(&h[768], 0, be);
  wr16(&h[770], 1, be);
  wr32(&h[772], uint32_t(width), be);
  wr32(&h[776], uint32_t(height), be);
  wr32(&h[780], 0, be);
  wr32(&h[784], 0, be);
  wr32(&h[792], (1u << bits) - 1, be);
  h[800] = uint8_t(channels == 4 ? 51 : channels == 1 ? 6 : 50);
  h[801] = uint8_t(transfer);
  h[802] = uint8_t(colorimetric);
  h[803] = uint8_t(bits);
  wr16(&h[804], bits == 10 || bits == 12 ? 1 : 0, be);
  wr16(&h[806], 0, be);
  wr32(&h[808], 2048, be);
  wr32(&h[812], 0, be);
  wr32(&h[816], 0, be);
  for (int e = 1; e < 8; ++e) std::memset(&h[780 + 72 * e], 0xff, 72);
  return h;
}

uint64_t dpx_encode(const std::string& path, const WriteSpec& spec, int w, int h, const float* rgb, const float* alpha) {
  ImageInfo i;
  std::vector<uint8_t> header;
  const bool keep = spec.like && spec.like->format == Format::Dpx && spec.like->bits == spec.dpx_bits &&
                    spec.like->channels == spec.channels && spec.like->width == w && spec.like->height == h &&
                    !spec.like->header.empty();
  if (keep) {
    i = *spec.like;
    header = spec.like->header;
  } else {
    const bool be = spec.like && spec.like->format == Format::Dpx ? spec.like->big_endian : true;
    const int transfer = spec.like && spec.like->format == Format::Dpx ? spec.like->transfer : 0;
    const int colorimetric = spec.like && spec.like->format == Format::Dpx ? spec.like->colorimetric : 0;
    header = dpx_fresh_header(w, h, spec.channels, spec.dpx_bits, be, transfer, colorimetric);
    i.format = Format::Dpx;
    i.width = w; i.height = h; i.channels = spec.channels; i.bits = spec.dpx_bits; i.big_endian = be;
    i.packing = spec.dpx_bits == 10 || spec.dpx_bits == 12 ? 1 : 0;
    i.data_offset = 2048;
    i.eol_padding = 0;
  }
  const bool be = i.big_endian;
  const size_t rb = dpx_row_bytes(i), samples = size_t(w) * i.channels;
  std::vector<uint8_t> file(header);
  file.resize(i.data_offset, 0);
  const size_t data_start = file.size();
  file.resize(data_start + rb * size_t(h), 0);
  if (!keep) wr32(&file[16], uint32_t(file.size()), be);
  const uint32_t max = (1u << i.bits) - 1;
  uint64_t clipped = 0;
  std::vector<uint32_t> codes(samples);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x)
      for (int c = 0; c < i.channels; ++c) {
        const float v = i.channels == 1 ? rgb[(size_t(y) * w + x) * 3] : c < 3 ? rgb[(size_t(y) * w + x) * 3 + c]
                                                                     : alpha ? alpha[size_t(y) * w + x] : 1.f;
        codes[size_t(x) * i.channels + c] = quantize(v, max, clipped);
      }
    uint8_t* row = file.data() + data_start + rb * size_t(y);
    if (i.bits == 8) {
      for (size_t k = 0; k < samples; ++k) row[k] = uint8_t(codes[k]);
    } else if (i.bits == 16) {
      for (size_t k = 0; k < samples; ++k) wr16(row + 2 * k, uint16_t(codes[k]), be);
    } else if (i.bits == 12) {
      for (size_t k = 0; k < samples; ++k) wr16(row + 2 * k, uint16_t(i.packing == 1 ? codes[k] << 4 : codes[k]), be);
    } else {
      const int shift = i.packing == 2 ? 0 : 2;
      for (size_t k = 0; k < samples; k += 3) {
        uint32_t word = 0;
        for (size_t s = 0; s < 3 && k + s < samples; ++s) word |= codes[k + s] << (shift + 10 * (2 - int(s)));
        wr32(row + 4 * (k / 3), word, be);
      }
    }
  }
  if (keep) file.insert(file.end(), i.trailer.begin(), i.trailer.end());
  write_file(path, file);
  return clipped;
}

// ---------------------------------------------------------------- PNM (masks)
Image pnm_read(const std::string& path) {
  const auto data = read_file(path);
  size_t p = 0;
  auto token = [&]() -> std::string {
    while (p < data.size()) {
      if (data[p] == '#') { while (p < data.size() && data[p] != '\n') ++p; }
      else if (std::isspace(data[p])) ++p;
      else break;
    }
    std::string t;
    while (p < data.size() && !std::isspace(data[p]) && data[p] != '#') t += char(data[p++]);
    return t;
  };
  const std::string magic = token();
  if (magic != "P5" && magic != "P6") fail(path, "only binary PGM (P5) and PPM (P6) are supported");
  Image im;
  im.info.format = Format::Pnm;
  im.info.channels = magic == "P5" ? 1 : 3;
  im.info.width = std::atoi(token().c_str());
  im.info.height = std::atoi(token().c_str());
  const int maxval = std::atoi(token().c_str());
  ++p;
  if (im.info.width <= 0 || im.info.height <= 0 || maxval <= 0 || maxval > 65535) fail(path, "invalid PNM header");
  im.info.bits = maxval > 255 ? 16 : 8;
  const size_t n = size_t(im.info.width) * im.info.height * im.info.channels;
  const size_t bytes = n * (maxval > 255 ? 2 : 1);
  if (data.size() < p + bytes) fail(path, "PNM file is truncated");
  im.pixels.resize(n);
  for (size_t k = 0; k < n; ++k)
    im.pixels[k] = float(maxval > 255 ? (data[p + 2 * k] << 8) | data[p + 2 * k + 1] : data[p + k]) / float(maxval);
  return im;
}

// ---------------------------------------------------------------- EXR
struct ExrHeader {
  ImageInfo info;
  struct Channel { std::string name; int type; int xs, ys; };
  std::vector<Channel> channels;
  size_t header_end = 0;
  int line_order = 0;
};

int32_t le32(const uint8_t* p) { return int32_t(rd32(p, false)); }

int lines_per_block(int compression) {
  switch (compression) {
    case ExrNone: case ExrRle: case ExrZips: return 1;
    case ExrZip: return 16;
    case ExrPiz: return 32;
  }
  return 0;
}

ExrHeader exr_parse(const std::string& path, const std::vector<uint8_t>& d) {
  if (d.size() < 8 || rd32(d.data(), false) != 20000630u) fail(path, "not an OpenEXR file");
  const uint32_t version = rd32(&d[4], false);
  if (version & 0x200) fail(path, "tiled OpenEXR is not supported (scanline only)");
  if (version & 0x800 || version & 0x1000) fail(path, "deep or multi-part OpenEXR is not supported");
  ExrHeader h;
  h.info.format = Format::Exr;
  size_t p = 8;
  auto cstr = [&]() {
    std::string s;
    while (p < d.size() && d[p]) s += char(d[p++]);
    if (p >= d.size()) fail(path, "truncated OpenEXR header");
    ++p;
    return s;
  };
  bool have_window = false;
  for (;;) {
    if (p >= d.size()) fail(path, "truncated OpenEXR header");
    if (d[p] == 0) { ++p; break; }
    ExrAttribute a;
    a.name = cstr();
    a.type = cstr();
    if (p + 4 > d.size()) fail(path, "truncated OpenEXR header");
    const int32_t size = le32(&d[p]);
    p += 4;
    if (size < 0 || p + size_t(size) > d.size()) fail(path, "corrupt OpenEXR attribute " + a.name);
    a.value.assign(d.begin() + std::ptrdiff_t(p), d.begin() + std::ptrdiff_t(p + size_t(size)));
    p += size_t(size);
    if (a.name == "channels") {
      size_t q = 0;
      while (q < a.value.size() && a.value[q]) {
        ExrHeader::Channel c;
        while (q < a.value.size() && a.value[q]) c.name += char(a.value[q++]);
        ++q;
        if (q + 16 > a.value.size()) fail(path, "corrupt OpenEXR channel list");
        c.type = le32(&a.value[q]);
        c.xs = le32(&a.value[q + 8]);
        c.ys = le32(&a.value[q + 12]);
        q += 16;
        h.channels.push_back(c);
      }
    } else if (a.name == "compression") {
      h.info.compression = a.value.empty() ? 0 : a.value[0];
    } else if (a.name == "dataWindow") {
      if (a.value.size() < 16) fail(path, "corrupt dataWindow");
      for (int k = 0; k < 4; ++k) h.info.data_window[k] = le32(&a.value[4 * size_t(k)]);
      have_window = true;
    } else if (a.name == "lineOrder") {
      h.line_order = a.value.empty() ? 0 : a.value[0];
    }
    h.info.exr_attributes.push_back(std::move(a));
  }
  h.header_end = p;
  if (!have_window) fail(path, "OpenEXR file has no dataWindow");
  h.info.width = h.info.data_window[2] - h.info.data_window[0] + 1;
  h.info.height = h.info.data_window[3] - h.info.data_window[1] + 1;
  if (h.info.width <= 0 || h.info.height <= 0 || h.info.width > 65535 || h.info.height > 65535) fail(path, "invalid OpenEXR size");
  if (!lines_per_block(h.info.compression))
    fail(path, std::string("OpenEXR compression ") + exr_compression_name(h.info.compression) +
                   " is not supported (none, rle, zips, zip, piz)");
#if !ADR_CLI_HAVE_ZLIB
  if (h.info.compression == ExrZip || h.info.compression == ExrZips) fail(path, "this build has no zlib: ZIP-compressed OpenEXR cannot be read");
#endif
  int type = -1;
  bool r = false, g = false, b = false, a = false, y = false;
  for (auto& c : h.channels) {
    h.info.exr_channels.push_back(c.name);
    if (c.xs != 1 || c.ys != 1) fail(path, "subsampled OpenEXR channels are not supported");
    if (c.type < 0 || c.type > 2) fail(path, "unknown OpenEXR pixel type");
    if (c.name == "R") r = true;
    if (c.name == "G") g = true;
    if (c.name == "B") b = true;
    if (c.name == "A") a = true;
    if (c.name == "Y") y = true;
    if (c.name == "R" || c.name == "G" || c.name == "B" || c.name == "Y" || (c.name == "A" && type < 0)) type = c.type;
  }
  if (r && g && b) h.info.channels = a ? 4 : 3;
  else if (y || a || h.channels.size() == 1) h.info.channels = 1;
  else fail(path, "OpenEXR file has no R, G, B (or Y/A) channels in the default layer");
  h.info.floating = type != 0;
  h.info.bits = type == 1 ? 16 : 32;
  return h;
}

#if ADR_CLI_HAVE_ZLIB
void zlib_inflate(const std::string& path, const uint8_t* src, size_t n, std::vector<uint8_t>& out) {
  uLongf len = uLongf(out.size());
  if (uncompress(out.data(), &len, src, uLong(n)) != Z_OK || len != out.size()) fail(path, "corrupt ZIP-compressed OpenEXR data");
}
#endif

void rle_decode(const std::string& path, const uint8_t* src, size_t n, std::vector<uint8_t>& out) {
  size_t o = 0, i = 0;
  while (i < n) {
    const int8_t count = int8_t(src[i++]);
    if (count < 0) {
      const size_t len = size_t(-count);
      if (i + len > n || o + len > out.size()) fail(path, "corrupt RLE OpenEXR data");
      std::memcpy(&out[o], &src[i], len);
      i += len;
      o += len;
    } else {
      const size_t len = size_t(count) + 1;
      if (i >= n || o + len > out.size()) fail(path, "corrupt RLE OpenEXR data");
      std::memset(&out[o], src[i++], len);
      o += len;
    }
  }
  if (o != out.size()) fail(path, "corrupt RLE OpenEXR data");
}

// ZIP/RLE: undo the byte predictor and split.
void unpredict(std::vector<uint8_t>& t) {
  for (size_t k = 1; k < t.size(); ++k) t[k] = uint8_t(int(t[k - 1]) + int(t[k]) - 128);
  std::vector<uint8_t> out(t.size());
  const size_t half = (t.size() + 1) / 2;
  for (size_t k = 0, a = 0, b = half; k < t.size(); ++k) out[k] = (k & 1) ? t[b++] : t[a++];
  t.swap(out);
}
void predict(std::vector<uint8_t>& t) {
  std::vector<uint8_t> out(t.size());
  const size_t half = (t.size() + 1) / 2;
  for (size_t k = 0, a = 0, b = half; k < t.size(); ++k) ((k & 1) ? out[b++] : out[a++]) = t[k];
  for (size_t k = out.size(); k-- > 1;) out[k] = uint8_t(int(out[k]) - int(out[k - 1]) + 128 + 256);
  t.swap(out);
}

std::vector<uint8_t> rle_encode(const std::vector<uint8_t>& in) {
  std::vector<uint8_t> out;
  size_t i = 0;
  while (i < in.size()) {
    size_t run = 1;
    while (i + run < in.size() && in[i + run] == in[i] && run < 128) ++run;
    if (run >= 3) {
      out.push_back(uint8_t(run - 1));
      out.push_back(in[i]);
      i += run;
    } else {
      size_t j = i;
      while (j < in.size() && j - i < 127 && !(j + 2 < in.size() && in[j] == in[j + 1] && in[j] == in[j + 2])) ++j;
      out.push_back(uint8_t(int8_t(-int(j - i))));
      out.insert(out.end(), in.begin() + std::ptrdiff_t(i), in.begin() + std::ptrdiff_t(j));
      i = j;
    }
  }
  return out;
}


Image exr_read(const std::string& path) {
  const auto d = read_file(path);
  ExrHeader h = exr_parse(path, d);
  Image im;
  im.info = h.info;
  const int w = h.info.width, H = h.info.height, lpb = lines_per_block(h.info.compression);
  const size_t blocks = (size_t(H) + lpb - 1) / lpb;
  if (h.header_end + blocks * 8 > d.size()) fail(path, "truncated OpenEXR offset table");
  std::vector<size_t> sizes;
  size_t line_bytes = 0;
  for (auto& c : h.channels) {
    const size_t s = c.type == 1 ? 2 : 4;
    sizes.push_back(s);
    line_bytes += s * size_t(w);
  }
  // Where each wanted output channel comes from.
  const int oc = im.info.channels;
  int src_of[4] = {-1, -1, -1, -1};
  for (size_t k = 0; k < h.channels.size(); ++k) {
    const auto& n = h.channels[k].name;
    if (oc >= 3) {
      if (n == "R") src_of[0] = int(k);
      if (n == "G") src_of[1] = int(k);
      if (n == "B") src_of[2] = int(k);
      if (n == "A" && oc == 4) src_of[3] = int(k);
    } else if (n == "Y" || (src_of[0] < 0 && (n == "A" || h.channels.size() == 1))) {
      src_of[0] = int(k);
    }
  }
  im.pixels.assign(size_t(w) * H * oc, 0.f);
  std::vector<uint8_t> block;
  for (size_t b = 0; b < blocks; ++b) {
    const uint64_t offset = uint64_t(rd32(&d[h.header_end + 8 * b], false)) |
                            (uint64_t(rd32(&d[h.header_end + 8 * b + 4], false)) << 32);
    if (offset + 8 > d.size()) fail(path, "corrupt OpenEXR offset table");
    const int y0 = le32(&d[offset]) - h.info.data_window[1];
    const int32_t size = le32(&d[offset + 4]);
    if (y0 < 0 || y0 >= H || size < 0 || offset + 8 + uint64_t(size) > d.size()) fail(path, "corrupt OpenEXR chunk");
    const int lines = std::min(lpb, H - y0);
    block.assign(line_bytes * size_t(lines), 0);
    const uint8_t* src = &d[offset + 8];
    if (size_t(size) == block.size()) {
      std::memcpy(block.data(), src, block.size());
    } else {
      switch (h.info.compression) {
#if ADR_CLI_HAVE_ZLIB
        case ExrZip: case ExrZips: zlib_inflate(path, src, size_t(size), block); unpredict(block); break;
#endif
        case ExrRle: rle_decode(path, src, size_t(size), block); unpredict(block); break;
        case ExrPiz: {
          std::vector<int> types;
          for (auto& c : h.channels) types.push_back(c.type);
          try {
            exr_piz_decode(src, size_t(size), block, types, w, lines);
          } catch (const std::runtime_error& e) {
            fail(path, e.what());
          }
          break;
        }
        default: fail(path, "corrupt OpenEXR chunk size");
      }
    }
    size_t q = 0;
    for (int line = 0; line < lines; ++line) {
      const int y = y0 + line;
      for (size_t k = 0; k < h.channels.size(); ++k) {
        const uint8_t* s = &block[q];
        q += sizes[k] * size_t(w);
        for (int c = 0; c < oc; ++c) {
          if (src_of[c] != int(k)) continue;
          float* o = &im.pixels[size_t(y) * w * oc + size_t(c)];
          for (int x = 0; x < w; ++x, o += oc) {
            const int t = h.channels[k].type;
            if (t == 1) *o = half_to_float(uint16_t(s[2 * x] | (s[2 * x + 1] << 8)));
            else if (t == 2) { uint32_t v = rd32(s + 4 * x, false); std::memcpy(o, &v, 4); }
            else *o = float(rd32(s + 4 * x, false));
          }
        }
      }
    }
  }
  if (oc == 4 && src_of[3] < 0)
    for (size_t k = 3; k < im.pixels.size(); k += 4) im.pixels[k] = 1.f;
  return im;
}

void put32(std::vector<uint8_t>& v, uint32_t x) { for (int k = 0; k < 4; ++k) v.push_back(uint8_t(x >> (8 * k))); }
void attribute(std::vector<uint8_t>& out, const std::string& name, const std::string& type, const std::vector<uint8_t>& value) {
  out.insert(out.end(), name.begin(), name.end());
  out.push_back(0);
  out.insert(out.end(), type.begin(), type.end());
  out.push_back(0);
  put32(out, uint32_t(value.size()));
  out.insert(out.end(), value.begin(), value.end());
}

uint64_t exr_write(const std::string& path, const WriteSpec& spec, int w, int h, const float* rgb, const float* alpha) {
  int compression = spec.exr_compression;
#if !ADR_CLI_HAVE_ZLIB
  if (compression == ExrZip || compression == ExrZips) throw std::runtime_error("this build has no zlib: write OpenEXR with --exr-compression none or rle");
#endif
  if (compression == ExrPiz) throw std::runtime_error("PIZ is read-only here: write OpenEXR with --exr-compression zip, zips, rle or none");
  const bool half = spec.exr_half;
  const int type = half ? 1 : 2;
  const size_t sample = half ? 2 : 4;
  std::vector<std::string> names = spec.channels == 4 ? std::vector<std::string>{"A", "B", "G", "R"}
                                                      : std::vector<std::string>{"B", "G", "R"};
  std::vector<uint8_t> out;
  put32(out, 20000630u);
  put32(out, 2);
  std::vector<uint8_t> ch;
  for (auto& n : names) {
    ch.insert(ch.end(), n.begin(), n.end());
    ch.push_back(0);
    put32(ch, uint32_t(type));
    ch.push_back(0); ch.push_back(0); ch.push_back(0); ch.push_back(0);
    put32(ch, 1);
    put32(ch, 1);
  }
  ch.push_back(0);
  attribute(out, "channels", "chlist", ch);
  attribute(out, "compression", "compression", {uint8_t(compression)});
  std::vector<uint8_t> window;
  const int x0 = spec.like && spec.like->format == Format::Exr ? spec.like->data_window[0] : 0;
  const int y0 = spec.like && spec.like->format == Format::Exr ? spec.like->data_window[1] : 0;
  for (int v : {x0, y0, x0 + w - 1, y0 + h - 1}) put32(window, uint32_t(v));
  attribute(out, "dataWindow", "box2i", window);
  bool display = false, aspect = false, center = false, width_attr = false;
  if (spec.like && spec.like->format == Format::Exr) {
    for (auto& a : spec.like->exr_attributes) {
      if (a.name == "channels" || a.name == "compression" || a.name == "dataWindow" || a.name == "lineOrder" ||
          a.name == "chunkCount" || a.name == "type" || a.name == "name" || a.name == "version")
        continue;
      display |= a.name == "displayWindow";
      aspect |= a.name == "pixelAspectRatio";
      center |= a.name == "screenWindowCenter";
      width_attr |= a.name == "screenWindowWidth";
      attribute(out, a.name, a.type, a.value);
    }
  }
  if (!display) attribute(out, "displayWindow", "box2i", window);
  attribute(out, "lineOrder", "lineOrder", {0});
  if (!aspect) { std::vector<uint8_t> v; float one = 1; uint32_t b; std::memcpy(&b, &one, 4); put32(v, b); attribute(out, "pixelAspectRatio", "float", v); }
  if (!center) attribute(out, "screenWindowCenter", "v2f", std::vector<uint8_t>(8, 0));
  if (!width_attr) { std::vector<uint8_t> v; float one = 1; uint32_t b; std::memcpy(&b, &one, 4); put32(v, b); attribute(out, "screenWindowWidth", "float", v); }
  out.push_back(0);
  const int lpb = lines_per_block(compression);
  const size_t blocks = (size_t(h) + lpb - 1) / lpb;
  const size_t table = out.size();
  out.resize(out.size() + 8 * blocks, 0);
  const size_t line_bytes = sample * size_t(w) * names.size();
  std::vector<uint8_t> raw;
  for (size_t b = 0; b < blocks; ++b) {
    const int first = int(b) * lpb, lines = std::min(lpb, h - first);
    raw.assign(line_bytes * size_t(lines), 0);
    size_t q = 0;
    for (int line = 0; line < lines; ++line) {
      const int y = first + line;
      for (auto& n : names) {
        const int c = n == "R" ? 0 : n == "G" ? 1 : n == "B" ? 2 : 3;
        for (int x = 0; x < w; ++x) {
          const float v = c < 3 ? rgb[(size_t(y) * w + x) * 3 + size_t(c)] : alpha ? alpha[size_t(y) * w + x] : 1.f;
          if (half) {
            uint16_t hv;
            if (!float_to_half(v, hv)) throw std::runtime_error(path + ": value " + std::to_string(v) + " cannot be stored as half float (write --exr-type float)");
            raw[q++] = uint8_t(hv);
            raw[q++] = uint8_t(hv >> 8);
          } else {
            uint32_t bits;
            std::memcpy(&bits, &v, 4);
            for (int k = 0; k < 4; ++k) raw[q++] = uint8_t(bits >> (8 * k));
          }
        }
      }
    }
    std::vector<uint8_t> packed;
    if (compression == ExrRle) {
      std::vector<uint8_t> t = raw;
      predict(t);
      packed = rle_encode(t);
    }
#if ADR_CLI_HAVE_ZLIB
    else if (compression == ExrZip || compression == ExrZips) {
      std::vector<uint8_t> t = raw;
      predict(t);
      uLongf len = compressBound(uLong(t.size()));
      packed.resize(len);
      if (compress2(packed.data(), &len, t.data(), uLong(t.size()), 4) != Z_OK) throw std::runtime_error(path + ": zlib failed");
      packed.resize(len);
    }
#endif
    const std::vector<uint8_t>& data = compression == ExrNone || packed.size() >= raw.size() ? raw : packed;
    const uint64_t offset = out.size();
    for (int k = 0; k < 8; ++k) out[table + 8 * b + size_t(k)] = uint8_t(offset >> (8 * k));
    put32(out, uint32_t(y0 + first));
    put32(out, uint32_t(data.size()));
    out.insert(out.end(), data.begin(), data.end());
  }
  write_file(path, out);
  return 0;
}

Format format_of(const std::string& path, const std::vector<uint8_t>& head) {
  if (head.size() >= 4 && (rd32(head.data(), true) == kDpxMagic || rd32(head.data(), false) == kDpxMagic)) return Format::Dpx;
  if (head.size() >= 4 && rd32(head.data(), false) == 20000630u) return Format::Exr;
  if (head.size() >= 2 && head[0] == 'P' && (head[1] == '5' || head[1] == '6')) return Format::Pnm;
  fail(path, "unknown image format (DPX, OpenEXR, PGM or PPM expected)");
}

}  // namespace

const char* format_name(Format f) { return f == Format::Dpx ? "dpx" : f == Format::Exr ? "exr" : "pnm"; }

const char* exr_compression_name(int c) {
  static const char* names[] = {"none", "rle", "zips", "zip", "piz", "pxr24", "b44", "b44a", "dwaa", "dwab"};
  return c >= 0 && c < 10 ? names[c] : "unknown";
}
bool exr_compression_from_name(const std::string& name, int& c) {
  for (int k = 0; k <= ExrZip; ++k)
    if (name == exr_compression_name(k)) { c = k; return true; }
  return false;
}

bool zlib_available() { return ADR_CLI_HAVE_ZLIB != 0; }

ImageInfo read_info(const std::string& path) {
  auto head = read_file(path, 1 << 16);
  switch (format_of(path, head)) {
    case Format::Dpx: {
      auto info = dpx_info(path, head);
      return info;
    }
    case Format::Exr: {
      // Header only; grow the read until the header ends.
      for (size_t limit = size_t(1) << 16;; limit *= 4) {
        try {
          return exr_parse(path, head).info;
        } catch (const std::runtime_error& e) {
          if (std::string(e.what()).find("truncated") == std::string::npos || head.size() < limit) throw;
          head = read_file(path, limit * 4);
        }
      }
    }
    case Format::Pnm: return pnm_read(path).info;
  }
  fail(path, "unknown format");
}

Image read_image(const std::string& path) {
  auto head = read_file(path, 4);
  switch (format_of(path, head)) {
    case Format::Dpx: {
      const auto file = read_file(path);
      Image im;
      im.info = dpx_info(path, file);
      im.info.header.assign(file.begin(), file.begin() + std::ptrdiff_t(std::min<size_t>(im.info.data_offset, file.size())));
      dpx_decode(path, file, im);
      const size_t end = im.info.data_offset + dpx_row_bytes(im.info) * size_t(im.info.height);
      if (file.size() > end && file.size() - end <= (size_t(1) << 20)) im.info.trailer.assign(file.begin() + std::ptrdiff_t(end), file.end());
      return im;
    }
    case Format::Exr: return exr_read(path);
    case Format::Pnm: return pnm_read(path);
  }
  fail(path, "unknown format");
}

uint64_t write_image(const std::string& path, const WriteSpec& spec, int width, int height, const float* rgb, const float* alpha) {
  if (spec.format == Format::Dpx) return dpx_encode(path, spec, width, height, rgb, alpha);
  if (spec.format == Format::Exr) return exr_write(path, spec, width, height, rgb, alpha);
  throw std::runtime_error("cannot write " + path + ": output must be DPX or OpenEXR");
}

float half_to_float(uint16_t value) {
  uint32_t sign = uint32_t(value & 0x8000u) << 16, exponent = (value >> 10) & 31u, mantissa = value & 1023u, bits = sign;
  if (exponent == 31u) bits |= 0x7f800000u | (mantissa << 13);
  else if (exponent) { bits |= (exponent + 112u) << 23; bits |= mantissa << 13; }
  else if (mantissa) {
    int power = -14;
    while (!(mantissa & 1024u)) { mantissa <<= 1; --power; }
    bits |= uint32_t(power + 127) << 23;
    bits |= (mantissa & 1023u) << 13;
  }
  float result;
  std::memcpy(&result, &bits, 4);
  return result;
}

// The OFX plugin's binary16 encoder: round to nearest even, no clamping.
bool float_to_half(float value, uint16_t& out) {
  if (!std::isfinite(value)) return false;
  uint32_t bits;
  std::memcpy(&bits, &value, 4);
  const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
  const uint32_t magnitude = bits & 0x7fffffffu, mantissa = magnitude & 0x7fffffu;
  if (magnitude == 0) { out = sign; return true; }
  const int power = int(magnitude >> 23) - 127;
  if (power < -25) { out = sign; return true; }
  uint32_t rounded = 0;
  if (power < -14) {
    const unsigned shift = unsigned(-power - 1);
    const uint32_t significand = 0x800000u | mantissa;
    rounded = significand >> shift;
    const uint32_t remainder = significand & ((1u << shift) - 1u), tie = 1u << (shift - 1u);
    if (remainder > tie || (remainder == tie && (rounded & 1u))) ++rounded;
    out = uint16_t(sign | rounded);
    return true;
  }
  if (power > 15) return false;
  uint32_t exponent = uint32_t(power + 15);
  rounded = mantissa >> 13;
  const uint32_t remainder = mantissa & 8191u;
  if (remainder > 4096u || (remainder == 4096u && (rounded & 1u))) ++rounded;
  if (rounded == 1024u) { rounded = 0; ++exponent; }
  if (exponent >= 31u) return false;
  out = uint16_t(sign | (exponent << 10) | rounded);
  return true;
}

}  // namespace adrcli
