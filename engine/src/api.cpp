// C API: contexts, development stage execution and the streaming renderer.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "adr/adr.h"
#include "kernels/kernel_source.h"
#include "kernels/params.h"
#include "stages/nn_recovery.h"
#include "stages/nn_figue.h"
#include "rcpss.h"
#include "tensor.h"
#if ADR_HAVE_SEQUENCE
#include "stages/sequence.h"
#endif

namespace adr {

static std::map<std::string, StageFn>& registry() {
  static std::map<std::string, StageFn> stages;
  return stages;
}
void register_stage(const std::string& name, StageFn fn) { registry()[name] = std::move(fn); }
const StageFn* find_stage(const std::string& name) {
  auto it = registry().find(name);
  return it == registry().end() ? nullptr : &it->second;
}
std::vector<std::string> stage_names() {
  std::vector<std::string> names;
  for (auto& entry : registry()) names.push_back(entry.first);
  return names;
}

}  // namespace adr

struct adr_context {
  std::unique_ptr<adr::Device> device;
  std::string name, backend;
  std::mutex mutex;
};

static void set_error(char* error, int bytes, const char* message) {
  if (!error || bytes <= 0) return;
  std::strncpy(error, message, size_t(bytes) - 1);
  error[bytes - 1] = 0;
}

extern "C" {

ADR_API const char* adr_version(void) { return "2.0.0"; }
ADR_API const char* adr_kernel_source_sha256(void) { return adr::kernel_source_sha256(); }
ADR_API const char* adr_reciprocal_table(void) {
  try {
    return adr::rcpss_table().source.c_str();
  } catch (const std::exception&) {
    return nullptr;
  }
}

ADR_API adr_context* adr_context_create(const char* backend, char* error, int error_bytes) {
  try {
    adr::rcpss_table();  // reject an invalid ADR_RECIPROCAL_TABLE before any render
    auto context = std::make_unique<adr_context>();
    context->device = adr::create_device(backend ? backend : "auto");
    context->name = context->device->name();
    context->backend = context->device->backend();
    return context.release();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return nullptr;
  }
}

ADR_API void adr_context_destroy(adr_context* context) { delete context; }
ADR_API void adr_context_trim(adr_context* context) {
  if (!context) return;
  std::lock_guard<std::mutex> lock(context->mutex);
  try {
    context->device->trim();
  } catch (...) {
  }
}
ADR_API void adr_context_memory(const adr_context* context, uint64_t* allocated, uint64_t* peak) {
  if (allocated) *allocated = context->device->allocated_bytes();
  if (peak) *peak = context->device->peak_bytes();
}
ADR_API const char* adr_context_device_name(const adr_context* context) { return context->name.c_str(); }
ADR_API const char* adr_context_backend(const adr_context* context) { return context->backend.c_str(); }

ADR_API int adr_debug_stage(adr_context* context, const char* stage, const adr_array* inputs, int input_count,
                          const double* scalars, int scalar_count, adr_array* outputs, int output_capacity,
                          int* output_count, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(context->mutex);
    const adr::StageFn* fn = adr::find_stage(stage);
    if (!fn) throw adr::Error(std::string("Unknown stage: ") + stage);
    adr::Device& device = *context->device;
    std::vector<adr::Tensor> in;
    for (int i = 0; i < input_count; ++i) {
      std::vector<int64_t> shape(inputs[i].shape, inputs[i].shape + inputs[i].ndim);
      in.push_back(adr::upload(device, adr::DType(inputs[i].dtype), shape, inputs[i].data));
    }
    std::vector<double> s(scalars, scalars + scalar_count);
    std::vector<adr::Tensor> out = (*fn)(device, in, s);
    if (int(out.size()) > output_capacity) throw adr::Error("Too many stage outputs");
    device.synchronize();
    for (size_t i = 0; i < out.size(); ++i) {
      adr_array& a = outputs[i];
      a.dtype = int32_t(out[i].dtype);
      a.ndim = int32_t(out[i].shape.size());
      for (size_t d = 0; d < out[i].shape.size(); ++d) a.shape[d] = out[i].shape[d];
      a.data = std::malloc(out[i].bytes() ? out[i].bytes() : 1);
      if (out[i].bytes()) device.download(a.data, out[i].buf, out[i].bytes());
    }
    *output_count = int(out.size());
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API void adr_array_free(adr_array* array) {
  if (array && array->data) std::free(array->data);
  if (array) array->data = nullptr;
}

ADR_API int adr_debug_stage_names(char* buffer, int buffer_bytes) {
  std::string all;
  for (auto& n : adr::stage_names()) all += n + "\n";
  if (buffer && buffer_bytes > 0) set_error(buffer, buffer_bytes, all.c_str());
  return int(all.size());
}

#if ADR_HAVE_SEQUENCE
}  // extern "C"

struct adr_sequence {
  adr_context* context;
  std::unique_ptr<adr::Sequence> sequence;
};

extern "C" {

ADR_API adr_sequence* adr_sequence_create(adr_context* context, const adr_controls* controls, int width, int height,
                                       int frame_count, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(context->mutex);
    adr_controls defaults;
    adr_controls_default(&defaults);
    auto seq = std::make_unique<adr_sequence>();
    seq->context = context;
    seq->sequence = std::make_unique<adr::Sequence>(*context->device, adr::Controls::from_c(controls ? *controls : defaults),
                                                   width, height, frame_count);
    return seq.release();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return nullptr;
  }
}

}  // extern "C"
struct adr_history {
  std::shared_ptr<adr::HistoryStore> store = std::make_shared<adr::HistoryStore>();
};
extern "C" {

ADR_API adr_history* adr_history_create(void) { return new adr_history(); }
ADR_API void adr_history_destroy(adr_history* history) { delete history; }
ADR_API int adr_history_resume_frame(const adr_history* history, int frame) {
  return history ? adr::Sequence::resume_frame(*history->store, frame) : 0;
}

ADR_API adr_sequence* adr_sequence_create_resumable(adr_context* context, const adr_controls* controls, int width,
                                                 int height, int frame_count, adr_history* history,
                                                 int first_output, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(context->mutex);
    adr_controls defaults;
    adr_controls_default(&defaults);
    const adr::Controls k = adr::Controls::from_c(controls ? *controls : defaults);
    int start = 0;
    if (history && first_output > 0) {
      start = k.enabled ? adr::Sequence::resume_frame(*history->store, first_output) : first_output;
      start = std::min(start, frame_count - 1);
    }
    auto seq = std::make_unique<adr_sequence>();
    seq->context = context;
    seq->sequence = std::make_unique<adr::Sequence>(*context->device, k, width, height, frame_count,
                                                   history ? history->store : nullptr, std::max(0, start));
    return seq.release();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return nullptr;
  }
}

ADR_API void adr_sequence_destroy(adr_sequence* sequence) {
  if (!sequence) return;
  std::lock_guard<std::mutex> lock(sequence->context->mutex);
  delete sequence;
}

ADR_API int adr_sequence_next_source(const adr_sequence* s) { return s->sequence->next_source(); }
ADR_API int adr_sequence_next_output(const adr_sequence* s) { return s->sequence->next_output(); }

ADR_API int adr_sequence_push(adr_sequence* s, const float* rgb, size_t row_bytes, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(s->context->mutex);
    s->sequence->push(rgb, row_bytes);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_sequence_skip(adr_sequence* s, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(s->context->mutex);
    return s->sequence->skip();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -2;
  }
}

ADR_API int adr_sequence_pull(adr_sequence* s, float* rgb, size_t row_bytes, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(s->context->mutex);
    return s->sequence->pull(rgb, row_bytes);
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -2;
  }
}

}  // extern "C"

struct adr_gpu_frame {
  adr_context* context = nullptr;
  adr::Tensor rgb;  // top-down (H, W, 3) float32 on device
};

namespace {
struct CineonGpuTables {
  adr::Tensor in_bits;     // u32[1024]
  adr::Tensor lin;         // f32[1024]
  adr::Tensor log_of_lin;  // f32[1024]
};

std::shared_ptr<CineonGpuTables> cineon_gpu_tables(adr::Device& device) {
  return device.cached<CineonGpuTables>("host_cineon_10bit_tables", [&] {
    const double c_off = std::pow(10.0, (95.0 - 685.0) * 0.002 / 0.6);
    const double c_gain = 1.0 / (1.0 - c_off);
    std::vector<uint32_t> bits(1024);
    std::vector<float> lin(1024), log_lin(1024);
    for (int k = 0; k < 1024; ++k) {
      const float vf = float(k) / 1023.f;
      std::memcpy(&bits[size_t(k)], &vf, 4);
      const float lv = float(c_gain * std::pow(10.0, (double(vf) * 1023.0 - 685.0) * 0.002 / 0.6) - (c_gain - 1.0));
      lin[size_t(k)] = lv;
      log_lin[size_t(k)] =
          float((685.0 + std::log10(std::max((double(lv) + c_gain - 1.0) / c_gain, 1e-10)) * 0.6 / 0.002) / 1023.0);
    }
    CineonGpuTables t;
    t.in_bits = adr::upload(device, adr::DType::i32, {1024}, bits.data());
    t.lin = adr::upload(device, adr::DType::f32, {1024}, lin.data());
    t.log_of_lin = adr::upload(device, adr::DType::f32, {1024}, log_lin.data());
    return t;
  });
}

void run_host_unpack_or_scan(adr::Device& device, void* host_ptr, size_t host_bytes, void* host_queue, int width,
                             int height, int row_bytes, int channels, int write_dst, int check_cineon_10bit,
                             adr::Tensor* out_rgb, uint64_t* out_hash, float* out_min, float* out_max,
                             int* out_all_alpha_one, int* out_all_10bit) {
  adr::require(host_ptr && width > 0 && height > 0 && (channels == 3 || channels == 4), "GPU host unpack: invalid args");
  adr::require(row_bytes >= width * channels * 4 && (row_bytes & 3) == 0, "GPU host unpack: invalid rowBytes");
  device.wait_host_queue(host_queue);
  adr::Buffer ext_src = adr::Device::wrap_external(host_ptr, host_bytes);
  adr::Tensor dst;
  if (write_dst) dst = adr::empty(device, adr::DType::f32, {height, width, 3});
  auto tables = cineon_gpu_tables(device);
  adr::Tensor stats = adr::empty(device, adr::DType::i32, {256 * 6});
  HostUnpackParams p{height, width, row_bytes / 4, channels, write_dst, check_cineon_10bit ? 1 : 0};
  const adr::Buffer* dst_buf = write_dst ? dst.b() : stats.b();
  device.launch("host_unpack_f32", adr::Dim3{256 * 256, 1, 1}, adr::Dim3{256, 1, 1},
                {&ext_src, dst_buf, tables->in_bits.b(), stats.b()}, p);
  uint32_t host_stats[256 * 6] = {};
  device.download(host_stats, stats.buf, sizeof(host_stats));
  uint32_t sum_lo = 0, sum_hi = 0, ok = 1, alpha_one = (channels == 4) ? 1u : 0u,
           all_10bit = check_cineon_10bit ? 1u : 0u;
  float mn = std::numeric_limits<float>::infinity(), mx = -mn;
  for (int g = 0; g < 256; ++g) {
    const uint32_t* s = host_stats + g * 6;
    sum_lo += s[0];
    sum_hi += s[1];
    ok &= (s[2] & 1u);
    alpha_one &= ((s[2] >> 1) & 1u);
    all_10bit &= ((s[2] >> 2) & 1u);
    if (s[5]) {
      float gmn = 0.f, gmx = 0.f;
      std::memcpy(&gmn, &s[3], 4);
      std::memcpy(&gmx, &s[4], 4);
      if (gmn < mn) mn = gmn;
      if (gmx > mx) mx = gmx;
    }
  }
  adr::require(ok != 0, "Advanced Dirt Removal requires finite RGB input (NaN or infinity found)");
  if (out_hash) *out_hash = (uint64_t(sum_hi) << 32) | uint64_t(sum_lo);
  if (out_min) *out_min = mn;
  if (out_max) *out_max = mx;
  if (out_all_alpha_one) *out_all_alpha_one = int(alpha_one);
  if (out_all_10bit) *out_all_10bit = int(all_10bit);
  if (write_dst && out_rgb) *out_rgb = std::move(dst);
}
}  // namespace

extern "C" {

ADR_API int adr_context_host_gpu_compatible(const adr_context* context, const char* transport, void* host_handle) {
  if (!context || !context->device) return 0;
  return context->device->host_gpu_compatible(transport, host_handle) ? 1 : 0;
}

ADR_API int adr_context_supports_fp64_cineon(const adr_context* context) {
  if (!context || !context->device) return 0;
  return context->device->supports_fp64_cineon() ? 1 : 0;
}

ADR_API void adr_gpu_frame_destroy(adr_gpu_frame* frame) {
  if (!frame) return;
  if (frame->context) {
    std::lock_guard<std::mutex> lock(frame->context->mutex);
    delete frame;
  } else {
    delete frame;
  }
}

ADR_API size_t adr_gpu_frame_bytes(const adr_gpu_frame* frame) { return frame ? frame->rgb.bytes() : 0; }

ADR_API int adr_gpu_frame_download(const adr_gpu_frame* frame, float* dst_rgb, char* error, int error_bytes) {
  try {
    adr::require(frame && frame->context && dst_rgb && frame->rgb.buf, "GPU frame download: invalid frame");
    std::lock_guard<std::mutex> lock(frame->context->mutex);
    frame->context->device->download(dst_rgb, frame->rgb.buf, frame->rgb.bytes());
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API adr_gpu_frame* adr_gpu_unpack_host_image(adr_context* context, void* host_ptr, size_t host_bytes,
                                                 void* host_queue, int width, int height, int row_bytes, int channels,
                                                 int check_cineon_10bit, uint64_t* out_hash, float* out_min,
                                                 float* out_max, int* out_all_alpha_one, int* out_all_10bit,
                                                 char* error, int error_bytes) {
  try {
    adr::require(context && context->device, "GPU unpack: missing context");
    std::lock_guard<std::mutex> lock(context->mutex);
    auto f = std::make_unique<adr_gpu_frame>();
    f->context = context;
    run_host_unpack_or_scan(*context->device, host_ptr, host_bytes, host_queue, width, height, row_bytes, channels, 1,
                            check_cineon_10bit, &f->rgb, out_hash, out_min, out_max, out_all_alpha_one, out_all_10bit);
    return f.release();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return nullptr;
  }
}

ADR_API int adr_gpu_scan_host_image(adr_context* context, void* host_ptr, size_t host_bytes, void* host_queue,
                                    int width, int height, int row_bytes, int channels, int check_cineon_10bit,
                                    uint64_t* out_hash, float* out_min, float* out_max, int* out_all_alpha_one,
                                    int* out_all_10bit, char* error, int error_bytes) {
  try {
    adr::require(context && context->device, "GPU scan: missing context");
    std::lock_guard<std::mutex> lock(context->mutex);
    run_host_unpack_or_scan(*context->device, host_ptr, host_bytes, host_queue, width, height, row_bytes, channels, 0,
                            check_cineon_10bit, nullptr, out_hash, out_min, out_max, out_all_alpha_one, out_all_10bit);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_sequence_push_gpu(adr_sequence* s, const adr_gpu_frame* frame, int cineon_linear, char* error,
                                  int error_bytes) {
  try {
    adr::require(s && frame && frame->rgb.buf, "GPU push: missing sequence/frame");
    std::lock_guard<std::mutex> lock(s->context->mutex);
    if (cineon_linear) {
      adr::Device& device = *s->context->device;
      const int all_10bit = (cineon_linear == 1) ? 1 : 0;
      if (!all_10bit) adr::require(device.supports_fp64_cineon(), "GPU FP64 Cineon requires FP64 support");
      auto tables = cineon_gpu_tables(device);
      adr::Tensor lin = adr::empty(device, adr::DType::f32, frame->rgb.shape);
      const int n = int(frame->rgb.numel());
      HostCineonParams p{n, all_10bit};
      device.launch("host_cineon_lut_f32", adr::Dim3{n, 1, 1}, adr::Dim3{256, 1, 1},
                    {frame->rgb.b(), lin.b(), tables->lin.b()}, p);
      s->sequence->push_device(lin.buf);
    } else {
      s->sequence->push_device(frame->rgb.buf);
    }
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_sequence_pull_gpu(adr_sequence* s, adr_gpu_frame** out_frame, char* error, int error_bytes) {
  try {
    adr::require(s && out_frame, "GPU pull: missing sequence/output");
    std::lock_guard<std::mutex> lock(s->context->mutex);
    adr::Tensor rgb;
    const int idx = s->sequence->pull_device(rgb);
    if (idx < 0) {
      *out_frame = nullptr;
      return idx;
    }
    auto f = std::make_unique<adr_gpu_frame>();
    f->context = s->context;
    f->rgb = std::move(rgb);
    *out_frame = f.release();
    return idx;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -2;
  }
}

ADR_API int adr_gpu_pack_host_output(adr_context* context, const adr_gpu_frame* cleaned,
                                     const adr_gpu_frame* source_log_opt, void* host_src_ptr_opt, size_t host_src_bytes,
                                     void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width, int height,
                                     int src_row_bytes, int dst_row_bytes, int channels, int all_alpha_one,
                                     int cineon_delta, char* error, int error_bytes) {
  try {
    adr::require(context && context->device && cleaned && cleaned->rgb.buf && host_dst_ptr,
                 "GPU pack output: missing args");
    adr::require((channels == 3 || channels == 4) && (dst_row_bytes & 3) == 0 && dst_row_bytes >= width * channels * 4,
                 "GPU pack output: invalid geometry");
    std::lock_guard<std::mutex> lock(context->mutex);
    adr::Device& device = *context->device;
    // Validate every sample is finite BEFORE writing any byte to host_dst_ptr.
    adr::Tensor ok_buf = adr::empty(device, adr::DType::i32, {256});
    HostValidateParams vp{int(cleaned->rgb.numel())};
    device.launch("host_validate_f32", adr::Dim3{256 * 256, 1, 1}, adr::Dim3{256, 1, 1},
                  {cleaned->rgb.b(), ok_buf.b()}, vp);
    uint32_t ok_host[256] = {};
    device.download(ok_host, ok_buf.buf, sizeof(ok_host));
    for (int g = 0; g < 256; ++g)
      adr::require(ok_host[g] != 0, "nonfinite or unrepresentable repaired output");

    device.wait_host_queue(host_queue);
    adr::Buffer ext_dst = adr::Device::wrap_external(host_dst_ptr, host_dst_bytes);
    adr::Buffer ext_src = host_src_ptr_opt ? adr::Device::wrap_external(host_src_ptr_opt, host_src_bytes) : cleaned->rgb.buf;
    HostPackParams pp{height, width, host_src_ptr_opt ? (src_row_bytes / 4) : 0, dst_row_bytes / 4, channels,
                      all_alpha_one ? 1 : 0, cineon_delta == 1 ? 1 : 0};
    if (cineon_delta) {
      adr::require(source_log_opt && source_log_opt->rgb.buf && device.supports_fp64_cineon(),
                   "GPU Cineon delta requires source_log and FP64 support");
      auto tables = cineon_gpu_tables(device);
      device.launch("host_cineon_delta_pack_f32", adr::Dim3{width, height, 1}, adr::Dim3{16, 16, 1},
                    {cleaned->rgb.b(), source_log_opt->rgb.b(), &ext_src, tables->lin.b(), tables->log_of_lin.b(),
                     &ext_dst},
                    pp);
    } else {
      device.launch("host_pack_f32", adr::Dim3{width, height, 1}, adr::Dim3{16, 16, 1},
                    {cleaned->rgb.b(), &ext_src, &ext_dst}, pp);
    }
    device.signal_host_queue(host_queue);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_gpu_copy_host_image(adr_context* context, void* host_src_ptr, size_t host_src_bytes,
                                    void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width, int height,
                                    int src_row_bytes, int dst_row_bytes, int channels, char* error, int error_bytes) {
  try {
    adr::require(context && context->device && host_src_ptr && host_dst_ptr, "GPU copy host image: missing args");
    adr::require((channels == 3 || channels == 4) && (src_row_bytes & 3) == 0 && (dst_row_bytes & 3) == 0 &&
                     src_row_bytes >= width * channels * 4 && dst_row_bytes >= width * channels * 4,
                 "GPU copy host image: invalid geometry");
    std::lock_guard<std::mutex> lock(context->mutex);
    adr::Device& device = *context->device;
    device.wait_host_queue(host_queue);
    adr::Buffer ext_src = adr::Device::wrap_external(host_src_ptr, host_src_bytes);
    adr::Buffer ext_dst = adr::Device::wrap_external(host_dst_ptr, host_dst_bytes);
    if (src_row_bytes == dst_row_bytes) {
      device.copy(ext_dst, ext_src, size_t(height) * size_t(dst_row_bytes));
    } else {
      HostPackParams pp{height, width, src_row_bytes / 4, dst_row_bytes / 4, channels, 0, 0};
      device.launch("host_copy_f32", adr::Dim3{width, height, 1}, adr::Dim3{16, 16, 1}, {&ext_src, &ext_dst}, pp);
    }
    device.signal_host_queue(host_queue);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_gpu_finish_host_output(adr_context* context, const adr_gpu_frame* cleaned,
                                       const adr_gpu_frame* source, void* host_src_ptr_opt, size_t host_src_bytes,
                                       void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width,
                                       int height, int src_row_bytes, int dst_row_bytes, int channels,
                                       int all_alpha_one, int cineon_delta, const unsigned char* prob_u8_opt,
                                       const float* paint_val_opt, const float* paint_touched_opt,
                                       const adr_gpu_finish_params* params, char* error, int error_bytes) {
  try {
    adr::require(context && context->device && cleaned && cleaned->rgb.buf && source && source->rgb.buf &&
                     host_dst_ptr && params,
                 "GPU finish output: missing args");
    adr::require((channels == 3 || channels == 4) && (dst_row_bytes & 3) == 0 && dst_row_bytes >= width * channels * 4,
                 "GPU finish output: invalid geometry");
    std::lock_guard<std::mutex> lock(context->mutex);
    adr::Device& device = *context->device;
    if (cineon_delta) {
      adr::require(device.supports_fp64_cineon(), "GPU finish Cineon delta requires FP64 support");
    }
    // Validate every repaired sample is finite BEFORE writing any byte to host_dst_ptr.
    adr::Tensor ok_buf = adr::empty(device, adr::DType::i32, {256});
    HostValidateParams vp{int(cleaned->rgb.numel())};
    device.launch("host_validate_f32", adr::Dim3{256 * 256, 1, 1}, adr::Dim3{256, 1, 1},
                  {cleaned->rgb.b(), ok_buf.b()}, vp);
    uint32_t ok_host[256] = {};
    device.download(ok_host, ok_buf.buf, sizeof(ok_host));
    for (int g = 0; g < 256; ++g)
      adr::require(ok_host[g] != 0, "nonfinite or unrepresentable repaired output");

    const size_t npix = size_t(width) * size_t(height);
    const int auto_on = (prob_u8_opt != nullptr && params->prob_cut > 0) ? 1 : 0;
    const int painted = (paint_val_opt != nullptr && paint_touched_opt != nullptr) ? 1 : 0;
    adr::Tensor prob_buf = auto_on ? adr::upload(device, adr::DType::u8, {int64_t(npix)}, prob_u8_opt)
                                   : adr::empty(device, adr::DType::u8, {4});
    adr::Tensor pval_buf = painted ? adr::upload(device, adr::DType::f32, {int64_t(npix)}, paint_val_opt)
                                   : adr::empty(device, adr::DType::f32, {4});
    adr::Tensor ptch_buf = painted ? adr::upload(device, adr::DType::f32, {int64_t(npix)}, paint_touched_opt)
                                   : adr::empty(device, adr::DType::f32, {4});
    auto tables = cineon_gpu_tables(device);

    device.wait_host_queue(host_queue);
    adr::Buffer ext_dst = adr::Device::wrap_external(host_dst_ptr, host_dst_bytes);
    adr::Buffer ext_src =
        host_src_ptr_opt ? adr::Device::wrap_external(host_src_ptr_opt, host_src_bytes) : cleaned->rgb.buf;
    HostFinishParams fp{height,
                        width,
                        host_src_ptr_opt ? (src_row_bytes / 4) : 0,
                        dst_row_bytes / 4,
                        channels,
                        all_alpha_one ? 1 : 0,
                        cineon_delta == 1 ? 1 : 0,
                        cineon_delta ? 1 : 0,
                        params->mask_mode,
                        auto_on,
                        params->prob_cut,
                        painted,
                        params->frame_ok ? 1 : 0,
                        params->view,
                        params->wipe_x,
                        params->amount,
                        params->thr,
                        params->red_intensity,
                        params->red_opacity,
                        params->gray,
                        params->gain};
    device.launch("host_finish_pack_f32", adr::Dim3{width, height, 1}, adr::Dim3{16, 16, 1},
                  {cleaned->rgb.b(), source->rgb.b(), &ext_src, tables->lin.b(), tables->log_of_lin.b(), prob_buf.b(),
                   pval_buf.b(), ptch_buf.b(), &ext_dst},
                  fp);
    device.signal_host_queue(host_queue);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}
#endif

ADR_API void adr_controls_default(adr_controls* c) {
  *c = adr_controls{1, 0, 1, 1, 1.f, .5f, .75f, 0, .25f, 1, .75f, 1, .5f, 0, 0, 0, 25, 0};
}

}  // extern "C"

struct adr_recovery {
  adr_context* context;
  std::shared_ptr<adr::RecoveryModel> model;
};

extern "C" {

ADR_API adr_recovery* adr_recovery_create(adr_context* context, const char* model_path, char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(context->mutex);
    auto r = std::make_unique<adr_recovery>();
    r->context = context;
    r->model = adr::load_recovery_model(*context->device, model_path ? model_path : "");
    return r.release();
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return nullptr;
  }
}

ADR_API void adr_recovery_destroy(adr_recovery* recovery) {
  if (!recovery) return;
  std::lock_guard<std::mutex> lock(recovery->context->mutex);
  delete recovery;
}

ADR_API int adr_recovery_frame(adr_recovery* recovery, const float* prev, const float* current, const float* next,
                               const float* cleaned, int width, int height, size_t row_bytes, int input_encoding,
                               unsigned char* probability, char* error, int error_bytes) {
  try {
    adr::require(recovery && prev && current && next && cleaned && probability, "auto recovery: missing input");
    adr::require(width > 0 && height > 0 && row_bytes >= size_t(width) * 12 && row_bytes % 4 == 0,
                 "auto recovery: invalid geometry");
    std::lock_guard<std::mutex> lock(recovery->context->mutex);
    const adr::RecoveryFrame f = adr::recovery_frame(*recovery->context->device, *recovery->model, prev, current, next,
                                                     cleaned, width, height, row_bytes / 4, input_encoding, probability);
    return f.scored;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

ADR_API int adr_recovery_classify(adr_recovery* recovery, const unsigned char* crops, int count, float* probabilities,
                                  char* error, int error_bytes) {
  try {
    std::lock_guard<std::mutex> lock(recovery->context->mutex);
    const auto p = adr::recovery_forward(*recovery->context->device, *recovery->model, crops, count);
    std::copy(p.begin(), p.end(), probabilities);
    return 0;
  } catch (const std::exception& e) {
    set_error(error, error_bytes, e.what());
    return -1;
  }
}

}  // extern "C"

struct adr_figue {
  adr_context* context;
  std::shared_ptr<adr::FigueModel> model;
};

extern "C" {
ADR_API adr_figue* adr_figue_create(adr_context* context,const char* path,char* error,int error_bytes) {
  try {
    adr::require(context&&path,"Figue requires a device and a model resource");
    std::lock_guard<std::mutex> lock(context->mutex);
    return new adr_figue{context,adr::load_figue_model(*context->device,path)};
  } catch(const std::exception& e) {
    set_error(error,error_bytes,e.what());
    return nullptr;
  }
}
ADR_API void adr_figue_destroy(adr_figue* model) {
  if(!model)return;
  std::lock_guard<std::mutex> lock(model->context->mutex);
  delete model;
}
ADR_API int adr_figue_frame(adr_figue* model,const float* prev,const float* current,const float* next,
                            int w,int h,adr_figue_box* out,char* error,int error_bytes) {
  try {
    adr::require(model&&prev&&current&&next&&out&&w>0&&h>0&&w<=16384&&h<=16384,"Invalid Figue source frames");
    std::lock_guard<std::mutex> lock(model->context->mutex);
    const auto boxes=adr::figue_frame(*model->context->device,*model->model,prev,current,next,w,h);
    std::copy(boxes.begin(),boxes.end(),out);
    return int(boxes.size());
  } catch(const std::exception& e) {
    set_error(error,error_bytes,e.what());
    return -1;
  }
}
} // extern "C"
