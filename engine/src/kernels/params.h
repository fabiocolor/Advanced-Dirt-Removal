/* Kernel parameter structs shared by host C++ and every kernel dialect.
 * Members are 32-bit int/float only so layouts agree across compilers. */
#ifndef ADR_PARAMS_H
#define ADR_PARAMS_H

typedef struct {
  int h, w;        /* analysis (output) geometry */
  int flip;        /* 1: input rows are top-down and are read bottom-up */
  int in_stride;   /* input row stride in floats */
  int rgb_mode;    /* also write quantized RGB analysis planes */
  int hdr;         /* extended-range analysis curve */
} PrepareParams;

typedef struct {
  int h, w;        /* source geometry */
  int oh, ow;      /* output geometry */
  int mode;        /* reduction kernel 0, 1 or 2 */
} ReduceParams;

typedef struct {
  int h, w;        /* source geometry */
  int side, center;
} DoubleParams;

typedef struct {
  int n;
} SizeParams;

typedef struct {
  int n, offset;
  unsigned int value;
} FillParams;

typedef struct {
  int n, dst_offset, src_offset;
} CopyParams;

typedef struct {
  int h, w;
  int src_stride_floats; /* host bottom-up row stride in floats */
  int channels;          /* 3 or 4 */
  int write_dst;         /* 1: write top-down packed RGB to dst, 0: scan/hash only */
  int check_cineon;      /* 1: also check exact 10-bit Cineon code match against lut */
} HostUnpackParams;

typedef struct {
  int n;
  int all_10bit; /* 1: use exact 10-bit LUT, 0: evaluate exact FP64 pow10 (CUDA) */
} HostCineonParams;

typedef struct {
  int n;
} HostValidateParams;

typedef struct {
  int h, w;
  int src_stride_floats; /* host bottom-up source row stride in floats (for alpha or Cineon log) */
  int dst_stride_floats; /* host bottom-up output row stride in floats */
  int channels;          /* 3 or 4 */
  int all_alpha_one;     /* 1: write 1.0f alpha directly without reading host source */
  int all_10bit;         /* 1: use exact 10-bit Cineon LUT for untouched ref, 0: FP64 pow10/log10 */
} HostPackParams;

typedef struct {
  int h, w;
  int src_stride_floats;
  int dst_stride_floats;
  int channels;
  int all_alpha_one;
  int all_10bit;
  int cineon_delta;   /* 0: linear/video, 1: Cineon delta (10-bit LUT or FP64) */
  int mask_mode;      /* 0: none, 1: recovery, 2: spanish */
  int auto_on;        /* 1: read prob_u8 and threshold >= prob_cut */
  int prob_cut;       /* 1..255 */
  int painted;        /* 1: read paint_val and paint_touched */
  int frame_ok;       /* 1: inside active frame range */
  int view;           /* 0..7 */
  int wipe_x;         /* x < wipe_x => source (precomputed in double) */
  float amount;
  float thr;
  float red_intensity;
  float red_opacity;
  float gray;
  float gain;
} HostFinishParams;

#endif
