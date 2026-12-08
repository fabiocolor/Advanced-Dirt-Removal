// OpenEXR PIZ decompression (Haar wavelet + Huffman), written from the
// OpenEXR file-format description. Decoding only; one chunk at a time.
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace adrcli {

namespace {

constexpr int kEncBits = 16, kDecBits = 14;
constexpr int kEncSize = (1 << kEncBits) + 1, kDecSize = 1 << kDecBits, kDecMask = kDecSize - 1;
constexpr int kShortZeroRun = 59, kLongZeroRun = 63, kShortestLongRun = 2 + kLongZeroRun - kShortZeroRun;
constexpr int kUshortRange = 1 << 16, kBitmapSize = kUshortRange >> 3;

struct Bad : std::runtime_error {
  Bad() : std::runtime_error("corrupt PIZ-compressed OpenEXR data") {}
};

struct HufDec {
  int len = 0;
  int lit = 0;
  std::vector<int> p;
};

inline uint64_t hufLength(uint64_t code) { return code & 63; }
inline uint64_t hufCode(uint64_t code) { return code >> 6; }

uint32_t read_u32(const uint8_t* b) { return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24); }

uint64_t get_bits(int n, uint64_t& c, int& lc, const uint8_t*& in, const uint8_t* end) {
  while (lc < n) {
    if (in >= end) throw Bad();
    c = (c << 8) | *in++;
    lc += 8;
  }
  lc -= n;
  return (c >> lc) & ((uint64_t(1) << n) - 1);
}

void canonical_table(std::vector<uint64_t>& hcode) {
  uint64_t n[59] = {};
  for (int i = 0; i < kEncSize; ++i) {
    if (hcode[i] > 58) throw Bad();
    n[hcode[i]] += 1;
  }
  uint64_t c = 0;
  for (int i = 58; i > 0; --i) {
    const uint64_t nc = (c + n[i]) >> 1;
    n[i] = c;
    c = nc;
  }
  for (int i = 0; i < kEncSize; ++i) {
    const uint64_t l = hcode[i];
    if (l > 0) hcode[i] = l | (n[l]++ << 6);
  }
}

void unpack_table(const uint8_t*& p, const uint8_t* end, int im, int iM, std::vector<uint64_t>& hcode) {
  uint64_t c = 0;
  int lc = 0;
  for (; im <= iM; ++im) {
    const uint64_t l = hcode[size_t(im)] = get_bits(6, c, lc, p, end);
    if (l == uint64_t(kLongZeroRun)) {
      int zerun = int(get_bits(8, c, lc, p, end)) + kShortestLongRun;
      if (im + zerun > iM + 1) throw Bad();
      while (zerun--) hcode[size_t(im++)] = 0;
      --im;
    } else if (l >= uint64_t(kShortZeroRun)) {
      int zerun = int(l) - kShortZeroRun + 2;
      if (im + zerun > iM + 1) throw Bad();
      while (zerun--) hcode[size_t(im++)] = 0;
      --im;
    }
  }
  canonical_table(hcode);
}

void build_decoder(const std::vector<uint64_t>& hcode, int im, int iM, std::vector<HufDec>& hdec) {
  for (; im <= iM; ++im) {
    const uint64_t c = hufCode(hcode[size_t(im)]);
    const int l = int(hufLength(hcode[size_t(im)]));
    if (c >> l) throw Bad();
    if (l > kDecBits) {
      HufDec& pl = hdec[size_t(c >> (l - kDecBits))];
      if (pl.len) throw Bad();
      pl.lit++;
      pl.p.push_back(im);
    } else if (l) {
      size_t index = size_t(c << (kDecBits - l));
      for (uint64_t i = uint64_t(1) << (kDecBits - l); i > 0; --i, ++index) {
        HufDec& pl = hdec[index];
        if (pl.len || !pl.p.empty()) throw Bad();
        pl.len = l;
        pl.lit = im;
      }
    }
  }
}

struct Output {
  uint16_t* begin;
  uint16_t* out;
  uint16_t* end;
};

inline void get_char(uint64_t& c, int& lc, const uint8_t*& in) {
  c = (c << 8) | *in++;
  lc += 8;
}

inline void get_code(int po, int rlc, uint64_t& c, int& lc, const uint8_t*& in, const uint8_t* ie, Output& o) {
  if (po == rlc) {
    if (lc < 8) {
      if (in >= ie) throw Bad();
      get_char(c, lc, in);
    }
    lc -= 8;
    unsigned char cs = uint8_t(c >> lc);
    if (o.out + cs > o.end || o.out - 1 < o.begin) throw Bad();
    const uint16_t s = o.out[-1];
    while (cs-- > 0) *o.out++ = s;
  } else if (o.out < o.end) {
    *o.out++ = uint16_t(po);
  } else {
    throw Bad();
  }
}

void huf_decode(const std::vector<uint64_t>& hcode, const std::vector<HufDec>& hdec, const uint8_t* in, int ni, int rlc,
                Output& o) {
  uint64_t c = 0;
  int lc = 0;
  const uint8_t* ie = in + (ni + 7) / 8;
  while (in < ie) {
    get_char(c, lc, in);
    while (lc >= kDecBits) {
      const HufDec& pl = hdec[size_t((c >> (lc - kDecBits)) & kDecMask)];
      if (pl.len) {
        lc -= pl.len;
        get_code(pl.lit, rlc, c, lc, in, ie, o);
      } else {
        if (pl.p.empty()) throw Bad();
        int j;
        for (j = 0; j < pl.lit; ++j) {
          const int l = int(hufLength(hcode[size_t(pl.p[size_t(j)])]));
          while (lc < l && in < ie) get_char(c, lc, in);
          if (lc >= l && hufCode(hcode[size_t(pl.p[size_t(j)])]) == ((c >> (lc - l)) & ((uint64_t(1) << l) - 1))) {
            lc -= l;
            get_code(pl.p[size_t(j)], rlc, c, lc, in, ie, o);
            break;
          }
        }
        if (j == pl.lit) throw Bad();
      }
    }
  }
  const int i = (8 - ni) & 7;
  c >>= i;
  lc -= i;
  while (lc > 0) {
    const HufDec& pl = hdec[size_t((c << (kDecBits - lc)) & kDecMask)];
    if (!pl.len) throw Bad();
    lc -= pl.len;
    get_code(pl.lit, rlc, c, lc, in, ie, o);
  }
  if (o.out != o.end) throw Bad();
}

void huf_uncompress(const uint8_t* compressed, size_t n, uint16_t* raw, size_t nraw) {
  if (n == 0) {
    if (nraw) throw Bad();
    return;
  }
  if (n < 20) throw Bad();
  const int im = int(read_u32(compressed)), iM = int(read_u32(compressed + 4));
  const int nbits = int(read_u32(compressed + 12));
  if (im < 0 || im >= kEncSize || iM < 0 || iM >= kEncSize || nbits < 0) throw Bad();
  const uint8_t* p = compressed + 20;
  const uint8_t* end = compressed + n;
  std::vector<uint64_t> hcode(kEncSize, 0);
  unpack_table(p, end, im, iM, hcode);
  if (p + (size_t(nbits) + 7) / 8 > end) throw Bad();
  std::vector<HufDec> hdec(kDecSize);
  build_decoder(hcode, im, iM, hdec);
  Output o{raw, raw, raw + nraw};
  huf_decode(hcode, hdec, p, nbits, iM, o);
}

inline void wdec14(uint16_t l, uint16_t h, uint16_t& a, uint16_t& b) {
  const int16_t ls = int16_t(l), hs = int16_t(h);
  const int hi = hs;
  const int ai = ls + (hi & 1) + (hi >> 1);
  a = uint16_t(int16_t(ai));
  b = uint16_t(int16_t(ai - hi));
}
inline void wdec16(uint16_t l, uint16_t h, uint16_t& a, uint16_t& b) {
  const int m = l, d = h;
  const int bb = (m - (d >> 1)) & 0xffff;
  const int aa = (d + bb - 0x8000) & 0xffff;
  b = uint16_t(bb);
  a = uint16_t(aa);
}

void wav2_decode(uint16_t* in, int nx, int ox, int ny, int oy, uint16_t mx) {
  const bool w14 = mx < (1 << 14);
  const int n = nx > ny ? ny : nx;
  int p = 1, p2;
  while (p <= n) p <<= 1;
  p >>= 1;
  p2 = p;
  p >>= 1;
  auto dec = [&](uint16_t l, uint16_t h, uint16_t& a, uint16_t& b) {
    if (w14) wdec14(l, h, a, b);
    else wdec16(l, h, a, b);
  };
  while (p >= 1) {
    const ptrdiff_t oy1 = ptrdiff_t(oy) * p, oy2 = ptrdiff_t(oy) * p2, ox1 = ptrdiff_t(ox) * p, ox2 = ptrdiff_t(ox) * p2;
    const ptrdiff_t ey = ptrdiff_t(oy) * (ny - p2);
    ptrdiff_t py = 0;
    uint16_t i00, i01, i10, i11;
    for (; py <= ey; py += oy2) {
      ptrdiff_t px = py;
      const ptrdiff_t ex = py + ptrdiff_t(ox) * (nx - p2);
      for (; px <= ex; px += ox2) {
        uint16_t* p00 = in + px;
        uint16_t* p01 = p00 + ox1;
        uint16_t* p10 = p00 + oy1;
        uint16_t* p11 = p10 + ox1;
        dec(*p00, *p10, i00, i10);
        dec(*p01, *p11, i01, i11);
        dec(i00, i01, *p00, *p01);
        dec(i10, i11, *p10, *p11);
      }
      if (nx & p) {
        uint16_t* p00 = in + px;
        uint16_t* p10 = p00 + oy1;
        dec(*p00, *p10, i00, *p10);
        *p00 = i00;
      }
    }
    if (ny & p) {
      ptrdiff_t px = py;
      const ptrdiff_t ex = py + ptrdiff_t(ox) * (nx - p2);
      for (; px <= ex; px += ox2) {
        uint16_t* p00 = in + px;
        uint16_t* p01 = p00 + ox1;
        dec(*p00, *p01, i00, *p01);
        *p00 = i00;
      }
    }
    p2 = p;
    p >>= 1;
  }
}

}  // namespace

// src/n: one PIZ chunk; out: its uncompressed scanlines (line by line, channel by channel).
void exr_piz_decode(const uint8_t* src, size_t n, std::vector<uint8_t>& out, const std::vector<int>& channel_types,
                    int width, int lines) {
  try {
    struct Ch {
      size_t start, end;
      int size;
    };
    std::vector<Ch> chans;
    size_t total = 0;
    for (int t : channel_types) {
      const int size = t == 1 ? 1 : 2;
      chans.push_back({total, total, size});
      total += size_t(width) * size_t(lines) * size_t(size);
    }
    if (total * 2 != out.size()) throw Bad();
    const uint8_t* p = src;
    const uint8_t* end = src + n;
    if (n < 4) throw Bad();
    const uint16_t min_nz = uint16_t(p[0] | (p[1] << 8)), max_nz = uint16_t(p[2] | (p[3] << 8));
    p += 4;
    if (max_nz >= kBitmapSize) throw Bad();
    std::vector<uint8_t> bitmap(kBitmapSize, 0);
    if (min_nz <= max_nz) {
      const size_t len = size_t(max_nz - min_nz + 1);
      if (p + len > end) throw Bad();
      std::memcpy(&bitmap[min_nz], p, len);
      p += len;
    }
    std::vector<uint16_t> lut(kUshortRange, 0);
    int k = 0;
    for (int i = 0; i < kUshortRange; ++i)
      if (i == 0 || (bitmap[size_t(i >> 3)] & (1 << (i & 7)))) lut[size_t(k++)] = uint16_t(i);
    const uint16_t max_value = uint16_t(k - 1);
    if (p + 4 > end) throw Bad();
    const int32_t length = int32_t(read_u32(p));
    p += 4;
    if (length < 0 || p + length > end) throw Bad();
    std::vector<uint16_t> tmp(total);
    huf_uncompress(p, size_t(length), tmp.data(), total);
    for (auto& c : chans)
      for (int j = 0; j < c.size; ++j)
        wav2_decode(tmp.data() + c.start + size_t(j), width, c.size, lines, width * c.size, max_value);
    for (auto& v : tmp) v = lut[v];
    uint8_t* o = out.data();
    for (int y = 0; y < lines; ++y)
      for (auto& c : chans) {
        const size_t count = size_t(width) * size_t(c.size);
        for (size_t s = 0; s < count; ++s) {
          const uint16_t v = tmp[c.end + s];
          *o++ = uint8_t(v);
          *o++ = uint8_t(v >> 8);
        }
        c.end += count;
      }
  } catch (const Bad&) {
    throw std::runtime_error("corrupt PIZ-compressed OpenEXR data");
  }
}

}  // namespace adrcli
