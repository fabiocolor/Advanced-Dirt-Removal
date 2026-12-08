// Image files for the command-line tool: DPX, OpenEXR (scanline) and PGM/PPM.
// Pixels are float32, top-down, channels interleaved.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace adrcli {

enum class Format { Dpx, Exr, Pnm };
const char* format_name(Format f);

// EXR compression codes as stored in the file.
enum ExrCompression { ExrNone = 0, ExrRle = 1, ExrZips = 2, ExrZip = 3, ExrPiz = 4 };
const char* exr_compression_name(int c);
bool exr_compression_from_name(const std::string& name, int& c);

struct ExrAttribute {
  std::string name, type;
  std::vector<uint8_t> value;
};

struct ImageInfo {
  Format format = Format::Dpx;
  int width = 0, height = 0;
  int channels = 0;      // 1 (luminance or alpha), 3 RGB or 4 RGBA
  int bits = 0;          // DPX/PNM bits per sample; EXR 16 (half) or 32 (float)
  bool floating = false; // EXR half/float
  // DPX
  bool big_endian = true;
  int packing = 0, descriptor = 0, transfer = 0, colorimetric = 0;
  uint32_t data_offset = 0, eol_padding = 0;
  std::vector<uint8_t> header;   // DPX: every byte before the image data, reused when writing
  std::vector<uint8_t> trailer;  // DPX: bytes after the image data (padding), kept when writing
  // EXR
  int compression = ExrNone;
  std::vector<std::string> exr_channels;  // file channel names in file order
  std::vector<ExrAttribute> exr_attributes; // other header attributes, kept when writing
  int data_window[4] = {0, 0, 0, 0};
};

struct Image {
  ImageInfo info;
  std::vector<float> pixels;  // width*height*channels
};

// Throws std::runtime_error with a readable message.
ImageInfo read_info(const std::string& path);
Image read_image(const std::string& path);

struct WriteSpec {
  Format format = Format::Dpx;
  int dpx_bits = 10;            // 8, 10, 12 or 16
  bool exr_half = true;         // otherwise float
  int exr_compression = ExrZip; // none, rle, zips, zip (piz is read-only)
  int channels = 3;             // 3 or 4 (alpha passed through)
  const ImageInfo* like = nullptr;  // source file whose header/metadata to keep (same format)
};
// rgb: width*height*3; alpha: width*height or nullptr. Returns the number of samples
// clipped to the file's range (integer formats). Throws on failure (for example a
// value an EXR half cannot represent).
uint64_t write_image(const std::string& path, const WriteSpec& spec, int width, int height, const float* rgb,
                     const float* alpha);

bool zlib_available();

// IEEE binary16, rounding to nearest even independently of the FPU mode.
float half_to_float(uint16_t value);
bool float_to_half(float value, uint16_t& out);  // false when not representable

}  // namespace adrcli
