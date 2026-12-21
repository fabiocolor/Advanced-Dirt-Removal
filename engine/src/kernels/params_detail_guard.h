/* Parameter structs for the "detail_guard" stage (int/float members only). */
#ifndef ADR_PARAMS_DETAIL_GUARD_H
#define ADR_PARAMS_DETAIL_GUARD_H

typedef struct {
  int h, w;
  int hdr;       /* 0: clamp [0,1] threshold 0.015; 1: conservative superset |curr - cln| > 1e-5 */
  int capacity;  /* maximum entries in active_pos / active_diff */
} DetailGuardDiffParams;

typedef struct {
  int h, w;
  int n_rois;
  int total_pixels;
  int hdr;       /* 0: clamp to [0,1] on GPU; 1: raw float */
} DetailGuardExtractParams;

typedef struct {
  int n;         /* number of rejected pixels */
  int w;         /* full frame width */
  int ux0, uy0;  /* union bbox origin */
  int uw, uh;    /* union bbox size */
} DetailGuardMaskParams;

typedef struct {
  int w, h;      /* full frame size */
  int ux0, uy0;  /* union bbox origin */
  int uw, uh;    /* union bbox size */
} DetailGuardBlendParams;

#endif
