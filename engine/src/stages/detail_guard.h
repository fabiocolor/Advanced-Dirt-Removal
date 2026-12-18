// Detail guard: gives back repaired spots that were picture detail (see detail_guard.cpp).
#pragma once

#include "controls.h"
#include "stages/stages.h"

namespace adr {

// Checks the repaired spots of `output` (H,W,3 float32) against the source frames `prev_orig`,
// `curr_orig` and `next_orig` (H,W,3 float32 on `device`) and blends verified false positives back to
// `curr_orig`. Does nothing unless both neighbours belong to the same shot.
void apply_detail_guard(Device& device, const Tensor& prev_orig, bool has_prev, const Tensor& curr_orig,
                        const Tensor& next_orig, bool has_next, Tensor& output, int h, int w,
                        const Controls& controls);

}  // namespace adr
