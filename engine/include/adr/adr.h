/* Advanced Dirt Removal engine: C API.
 *
 * Input/output frames are top-down, tightly packed float32 RGB, declared
 * full-range display-referred Rec.709 in [0,1]. No colour transform, scaling,
 * retiming or clipping is applied to delivered pixels.
 */
#ifndef ADR_ENGINE_H
#define ADR_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(ADR_BUILDING_SHARED)
#define ADR_API __declspec(dllexport)
#else
#define ADR_API
#endif
#else
#define ADR_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct adr_context adr_context;

/* backend: "auto", "metal", "cuda", "opencl" or "cpu", optionally ":index".
 * "auto" tries the GPU backends first and falls back to the CPU. */
ADR_API adr_context* adr_context_create(const char* backend, char* error, int error_bytes);
ADR_API void adr_context_destroy(adr_context* context);
ADR_API const char* adr_context_device_name(const adr_context* context);
ADR_API const char* adr_context_backend(const adr_context* context);
ADR_API const char* adr_version(void);
/* Releases GPU buffers held in the reuse pool (live sequences are unaffected). */
ADR_API void adr_context_trim(adr_context* context);
/* Device memory held by the context (live plus pooled buffers) and its peak, in bytes. */
ADR_API void adr_context_memory(const adr_context* context, uint64_t* allocated, uint64_t* peak);
ADR_API const char* adr_kernel_source_sha256(void);
/* Reciprocal-approximation table in use (ADR_RECIPROCAL_TABLE: host, amd or
 * intel), e.g. "host (amd)"; NULL when ADR_RECIPROCAL_TABLE is invalid. Results
 * follow the x86 RCPSS table of the chosen CPU family; pin amd or intel so
 * machines with different CPUs render identical frames. */
ADR_API const char* adr_reciprocal_table(void);

typedef struct adr_controls {
  int32_t enabled;            /* default 1 */
  int32_t mode;               /* 0 Luma, 1 RGB */
  int32_t remove_dark;        /* 1 */
  int32_t remove_light;       /* 1 */
  float repair_amount;        /* 0..2, 1 */
  float analysis_detail;      /* 0..1, 0.5 */
  float sensitivity;          /* 0..1, 0.75 */
  int32_t extra_sensitivity;  /* 0 */
  float motion_guard;         /* 0..1, 0.25 */
  int32_t shot_changes;       /* 0 Off, 1 Guard, 2 Skip; 1 */
  float shot_guard;           /* 0..1, 0.75 */
  int32_t blend_repairs;      /* 1 */
  float blend_amount;         /* 0..1, 0.5 */
  int32_t extended_range;     /* 0 */
  int32_t flash_guard;        /* 0 */
  int32_t limit_spot_size;    /* 0 */
  int32_t largest_spot;       /* 1..256, 25 */
  int32_t detail_guard;       /* 0; appended last so earlier fields keep their offsets */
} adr_controls;

ADR_API void adr_controls_default(adr_controls* controls);

/* Streaming sequence renderer. Source frames must be supplied in order from
 * frame zero; output for frame n becomes available once frames up to n+3 (or
 * the clip end) have been pushed. */
typedef struct adr_sequence adr_sequence;
ADR_API adr_sequence* adr_sequence_create(adr_context* context, const adr_controls* controls, int width,
                                       int height, int frame_count, char* error, int error_bytes);
ADR_API void adr_sequence_destroy(adr_sequence* sequence);
/* Motion-history checkpoint store shared by sequences over the same clip,
 * controls and geometry. A sequence created with a store records a checkpoint
 * per motion frame (a few KB of GPU memory each); a later sequence can resume
 * at any checkpoint and reproduce every following output exactly. */
typedef struct adr_history adr_history;
ADR_API adr_history* adr_history_create(void);
ADR_API void adr_history_destroy(adr_history* history);
/* Latest checkpointed frame <= frame (0 when none). */
ADR_API int adr_history_resume_frame(const adr_history* history, int frame);
/* Like adr_sequence_create, recording into history. Starts at the latest
 * checkpoint <= first_output (0 when none); adr_sequence_next_output reports it. */
ADR_API adr_sequence* adr_sequence_create_resumable(adr_context* context, const adr_controls* controls, int width,
                                                 int height, int frame_count, adr_history* history,
                                                 int first_output, char* error, int error_bytes);
/* Index of the next source frame to push, or -1 when all are loaded. */
ADR_API int adr_sequence_next_source(const adr_sequence* sequence);
ADR_API int adr_sequence_next_output(const adr_sequence* sequence);
ADR_API int adr_sequence_push(adr_sequence* sequence, const float* rgb, size_t row_bytes, char* error,
                            int error_bytes);
/* Advances past the next output frame without rendering it (forward seeks);
 * returns its index or -1 when more source frames are needed. */
ADR_API int adr_sequence_skip(adr_sequence* sequence, char* error, int error_bytes);
/* Writes the next output frame; returns its index or -1 when unavailable. */
ADR_API int adr_sequence_pull(adr_sequence* sequence, float* rgb, size_t row_bytes, char* error,
                            int error_bytes);

/* ---- Zero-copy GPU host interop (CUDA / Metal shared-device fast path) ---- */
typedef struct adr_gpu_frame adr_gpu_frame;
ADR_API int adr_context_host_gpu_compatible(const adr_context* context, const char* transport, void* host_handle);
ADR_API int adr_context_supports_fp64_cineon(const adr_context* context);
ADR_API void adr_gpu_frame_destroy(adr_gpu_frame* frame);
ADR_API size_t adr_gpu_frame_bytes(const adr_gpu_frame* frame);
ADR_API int adr_gpu_frame_download(const adr_gpu_frame* frame, float* dst_rgb, char* error, int error_bytes);
ADR_API adr_gpu_frame* adr_gpu_unpack_host_image(adr_context* context, void* host_ptr, size_t host_bytes,
                                                 void* host_queue, int width, int height, int row_bytes, int channels,
                                                 int check_cineon_10bit, uint64_t* out_hash, float* out_min,
                                                 float* out_max, int* out_all_alpha_one, int* out_all_10bit,
                                                 char* error, int error_bytes);
ADR_API int adr_gpu_scan_host_image(adr_context* context, void* host_ptr, size_t host_bytes, void* host_queue,
                                    int width, int height, int row_bytes, int channels, int check_cineon_10bit,
                                    uint64_t* out_hash, float* out_min, float* out_max, int* out_all_alpha_one,
                                    int* out_all_10bit, char* error, int error_bytes);
ADR_API int adr_sequence_push_gpu(adr_sequence* sequence, const adr_gpu_frame* frame, int cineon_linear, char* error,
                                  int error_bytes);
ADR_API int adr_sequence_pull_gpu(adr_sequence* sequence, adr_gpu_frame** out_frame, char* error, int error_bytes);
ADR_API int adr_gpu_pack_host_output(adr_context* context, const adr_gpu_frame* cleaned,
                                     const adr_gpu_frame* source_log_opt, void* host_src_ptr_opt, size_t host_src_bytes,
                                     void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width, int height,
                                     int src_row_bytes, int dst_row_bytes, int channels, int all_alpha_one,
                                     int cineon_delta, char* error, int error_bytes);
ADR_API int adr_gpu_copy_host_image(adr_context* context, void* host_src_ptr, size_t host_src_bytes,
                                    void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width, int height,
                                    int src_row_bytes, int dst_row_bytes, int channels, char* error, int error_bytes);

typedef struct adr_gpu_finish_params {
  int32_t mask_mode;      /* 0: none, 1: recovery, 2: spanish */
  int32_t view;           /* plugin internal view 0..7 */
  int32_t frame_ok;       /* 0 or 1 */
  int32_t prob_cut;       /* 0 if auto_on == 0, else 1..255 */
  int32_t wipe_x;         /* x < wipe_x shows source for view == 2 */
  float amount;
  float thr;
  float red_intensity;
  float red_opacity;
  float gray;
  float gain;
} adr_gpu_finish_params;

ADR_API int adr_gpu_finish_host_output(adr_context* context, const adr_gpu_frame* cleaned,
                                       const adr_gpu_frame* source, void* host_src_ptr_opt, size_t host_src_bytes,
                                       void* host_dst_ptr, size_t host_dst_bytes, void* host_queue, int width,
                                       int height, int src_row_bytes, int dst_row_bytes, int channels,
                                       int all_alpha_one, int cineon_delta, const unsigned char* prob_u8_opt,
                                       const float* paint_val_opt, const float* paint_touched_opt,
                                       const adr_gpu_finish_params* params, char* error, int error_bytes);

/* ---- Auto recovery ---- */
/* A small classifier that estimates, for every spot the cleaning changed,
 * whether it was picture detail to give back.
 * model_path: the recovery model file (weights under WEIGHTS_LICENSE). */
typedef struct adr_recovery adr_recovery;
typedef struct adr_figue adr_figue;
ADR_API adr_recovery* adr_recovery_create(adr_context* context, const char* model_path, char* error, int error_bytes);
ADR_API void adr_recovery_destroy(adr_recovery* recovery);
/* Input encoding of the RGB values. */
enum { ADR_RECOVERY_INPUT_VIDEO = 0, ADR_RECOVERY_INPUT_CINEON_LINEAR = 1 };
/* prev/current/next: source frames; cleaned: the engine's output for current. Top-down float32 RGB rows,
 * row_bytes apart. probability: width*height bytes, 0 where nothing was repaired, otherwise
 * 1 + round(p * 254) for the recovery probability p of the spot covering the pixel.
 * Returns the number of spots scored, or -1 on error. */
ADR_API int adr_recovery_frame(adr_recovery* recovery, const float* prev, const float* current, const float* next,
                               const float* cleaned, int width, int height, size_t row_bytes, int input_encoding,
                               unsigned char* probability, char* error, int error_bytes);

/* Development: classify count prepared crops (count x 13 x 160 x 160 bytes) into probabilities. */
ADR_API int adr_recovery_classify(adr_recovery* recovery, const unsigned char* crops, int count, float* probabilities,
                                  char* error, int error_bytes);

/* ---- Finishing: input encoding, masks, the auto-recovery matte and views ----
 * What the OFX plugin does with the engine's picture before delivering it,
 * available to any host (the command-line tool uses it). CPU only; nothing here
 * changes how dirt is detected or repaired, and a host that only wants the
 * cleaned frame never needs it. Frames are top-down, tightly packed float32 RGB
 * (width*3 values per row); per-pixel planes hold width*height values, top-down. */

/* Cineon log (black 95, white 685, film gamma 0.6; values are code/1023) to linear,
 * for each of count samples. Push linear frames to the engine for Cineon scans. */
ADR_API void adr_cineon_to_linear(const float* log_values, float* linear, size_t count);
/* The engine's change, converted back to log and added to the original log values:
 * exactly the source sample wherever the cleaned linear value equals the source's. */
ADR_API void adr_cineon_delta(const float* source_log, const float* cleaned_linear, float* output, size_t count);

/* The previous and next source frames that score frame f for auto recovery: its
 * neighbours, mirrored inside the shot [first, last] at its ends. */
ADR_API void adr_recovery_neighbours(int f, int first, int last, int* previous, int* next);
/* Auto-recovery matte from an adr_recovery_frame probability map: 1 where a spot's
 * probability reaches confidence (clamped to 0.2..0.99; plugin default 0.5), else 0. */
ADR_API void adr_recovery_matte(const unsigned char* probability, size_t count, double confidence,
                                unsigned char* matte);
/* Dirt check, neighbour test: dirt that lasts one frame is in neither neighbouring frame,
 * while real picture the cleaning took away (usually something that moved) is still in one
 * of them, a little way off. For each sizeable spot that the repair changed and that auto
 * recovery would give back (probability above 1), the spot's content is searched for in
 * prev and next around the frames' overall shift; when neither has it while the spot's
 * surroundings line up, the spot keeps its repair (its probability becomes 1).
 * prev/current/next: source frames; cleaned: the repair of current in the same encoding.
 * Tightly packed float32 RGB, top-down. probability: from adr_recovery_frame, changed in
 * place. Returns the number of spots kept repaired (kept_pixels: their pixels, may be NULL),
 * or -1 on error. */
ADR_API int adr_dirt_unmatched(const float* prev, const float* current, const float* next, const float* cleaned,
                               int width, int height, unsigned char* probability, int* kept_pixels, char* error,
                               int error_bytes);

/* Mask modes: Recovery keeps the repair except where the mask (or the auto-recovery
 * matte) gives the original back; Spanish dirt removal applies the repair only
 * inside the mask (manual, frame-by-frame cleaning). */
enum { ADR_MASK_RECOVERY = 0, ADR_MASK_SPANISH = 1 };
enum {
  ADR_VIEW_RESTORED = 0,
  ADR_VIEW_RED_DIFFERENCE = 1,
  ADR_VIEW_TRUE_DIFFERENCE = 2,
  ADR_VIEW_RECOVERY_MATTE = 3,
  ADR_VIEW_HIGH_FREQUENCY = 4
};
/* Initialise with adr_finish_settings_default, then set fields. hf_sigma and hf_gain
 * were appended after 2.3.0: a host compiled against an older header passes a smaller
 * struct, so rebuild hosts that use the shared library (the plugin and the adr
 * tool link the engine statically and always match). */
typedef struct adr_finish_settings {
  int32_t mask_mode;           /* ADR_MASK_RECOVERY (default) or ADR_MASK_SPANISH */
  int32_t view;                /* ADR_VIEW_*; default restored */
  double difference_threshold; /* Red difference: percent, 0..100, 0.1 */
  double red_intensity;        /* 0..100, 8 */
  double red_opacity;          /* 0..1, 0.85 */
  double gray_background;      /* 0..1, 1 */
  double difference_gain;      /* True difference: 0..100, 4 */
  double hf_sigma;             /* High frequency: Gaussian sigma in pixels of this frame, 0.5..50, 6 */
  double hf_gain;              /* High frequency: 0..20, 4 */
} adr_finish_settings;
ADR_API void adr_finish_settings_default(adr_finish_settings* settings);

/* High frequency view (Fabiocolor High frequency view spec v1), in place on
 * top-down, tightly packed float32 RGB (width*3 values per row). Per channel:
 *   out = 0.5 + (x - G_sigma(x)) * gain
 * G_sigma: separable Gaussian, weights exp(-t^2 / (2 sigma^2)) for |t| <= r,
 * r = max(1, ceil(3 sigma)), normalised to sum 1, horizontal then vertical, edges
 * clamped. The result is not clamped (displays clamp to 0..1). sigma is in pixels
 * of the given frame: a host showing a reduced-resolution picture passes the
 * full-resolution sigma times displayed width / full width (no range clamp here;
 * sigma is floored at 0.001). A flat area is exactly 0.5. Display only: never
 * part of cleaning. Returns 0, or -1 for invalid arguments or out of memory. */
ADR_API int adr_high_frequency(float* rgb, int width, int height, double sigma, double gain);

/* Per-pixel masks for one frame. Every plane is optional (NULL = absent).
 *   recovery_matte  0/1 from adr_recovery_matte (Recovery mode only)
 *   coverage        mask coverage 0..1 (a mask image's alpha; see adr_mask_planes)
 *   colour          stroke colour where covered: 1 white gives the original back,
 *                   0 black keeps the repair over the auto matte (NULL: all white)
 *   paint_value     painted strokes: amount painted, 0..1, premultiplied by touched
 *   paint_touched   how much any stroke, paint or erase, covers the pixel
 * Per pixel, with A the matte, m coverage, s colour, P paint value, T touched:
 *   Recovery: gate = 1 - (A ? A(1-m)(1-T) + s m(1-T) + P : m(1-T) + P)
 *   Spanish:  gate = m(1-T) + P
 *   output  = source + (cleaned - source) * clamp(gate, 0, 1); exactly cleaned at 1
 *             and exactly the source at 0; then the chosen view (High frequency:
 *             adr_high_frequency of that output with hf_sigma and hf_gain, each
 *             clamped to its range). */
typedef struct adr_masks {
  const unsigned char* recovery_matte;
  const float* coverage;
  const float* colour;
  const float* paint_value;
  const float* paint_touched;
} adr_masks;
/* A mask image (top-down, channels 1, 3 or 4 interleaved, float) as coverage and colour planes
 * for a width x height frame: one channel or RGB use the first channel as coverage; RGBA uses
 * alpha as coverage and red/alpha as colour. A mask of another size is mapped by position.
 * colour may be NULL. Returns 0, or -1 with error. */
ADR_API int adr_mask_planes(const float* mask, int mask_width, int mask_height, int channels, int width, int height,
                            float* coverage, float* colour, char* error, int error_bytes);
/* source: the frame as delivered (input encoding); cleaned: the engine's frame in the same
 * encoding (after adr_cineon_delta for Cineon). output may not alias the inputs.
 * Returns 0, or -1 with error (also for Spanish dirt removal with a recovery matte). */
ADR_API int adr_finish_frame(const adr_finish_settings* settings, const float* source, const float* cleaned, int width,
                             int height, const adr_masks* masks, float* output, char* error, int error_bytes);

/* ---- Development API: run one stage on host arrays. ---- */
enum { ADR_U8 = 0, ADR_I8 = 1, ADR_I16 = 2, ADR_U16 = 3, ADR_I32 = 4, ADR_F32 = 5 };
typedef struct adr_array {
  void* data;
  int32_t dtype;
  int32_t ndim;
  int64_t shape[6];
} adr_array;

/* Outputs are allocated by the library; release each with adr_array_free. */
ADR_API int adr_debug_stage(adr_context* context, const char* stage, const adr_array* inputs, int input_count,
                          const double* scalars, int scalar_count, adr_array* outputs, int output_capacity,
                          int* output_count, char* error, int error_bytes);
ADR_API void adr_array_free(adr_array* array);
ADR_API int adr_debug_stage_names(char* buffer, int buffer_bytes);

/* On-device Figue brush proposals, in top-down pixel coordinates with an
 * exclusive right and bottom. Each source is tightly packed RGB float32.
 * adr_figue_frame returns the proposal count, or -1 on error. */
typedef struct { int x0, y0, x1, y1; } adr_figue_box;
#define ADR_FIGUE_MAX_BOXES 6
ADR_API adr_figue* adr_figue_create(adr_context* context, const char* model_path, char* error, int error_bytes);
ADR_API void adr_figue_destroy(adr_figue* model);
ADR_API int adr_figue_frame(adr_figue* model, const float* prev, const float* current, const float* next,
                           int width, int height, adr_figue_box* boxes, char* error, int error_bytes);
/* Find dirt, neighbour test: spots that stand out from both neighbouring frames (darker or
 * lighter than both, aligned at the frames' overall shift) and whose content is in neither
 * of them nearby: dirt that lasts one frame. Same frames as adr_figue_frame. Writes at most
 * capacity boxes, largest spots first; returns the count, or -1 on error. */
ADR_API int adr_dirt_find(const float* prev, const float* current, const float* next, int width, int height,
                          adr_figue_box* boxes, int capacity, char* error, int error_bytes);
/* Find dirt: the dirt detection model's boxes (model may be NULL), then the neighbour test's
 * boxes that overlap none of them. capacity: at least ADR_FIGUE_MAX_BOXES (ADR_FIND_DIRT_MAX_BOXES
 * holds every box). Returns the count, or -1 on error. */
#define ADR_FIND_DIRT_MAX_BOXES 32
ADR_API int adr_find_dirt(adr_figue* model, const float* prev, const float* current, const float* next, int width,
                          int height, adr_figue_box* boxes, int capacity, char* error, int error_bytes);

#ifdef __cplusplus
}
#endif
#endif
