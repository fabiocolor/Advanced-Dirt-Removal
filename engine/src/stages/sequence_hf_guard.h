// Pure-algorithmic zero-regression High-Frequency Temporal Verification (Stage B + Stage B+).
// Active only when ADR_HF_GUARD=1 (experimental R&D gate; legacy path untouched when unset).
#pragma once

#include "controls.h"
#include "stages/stages.h"

namespace adr {

bool hf_guard_enabled();

// Verifies repaired components in `output` (H,W,3 float32) against `prev`, `curr`, `next`
// (all H,W,3 float32 on `device`) and softly restores verified false positives back to `curr`.
// `has_prev` / `has_next` indicate whether `prev` / `next` belong to the same shot.
void apply_hf_temporal_guard(Device& device, const Tensor& prev_orig, bool has_prev, const Tensor& curr_orig,
                             const Tensor& next_orig, bool has_next, Tensor& output, int h, int w,
                             const Controls& controls);

}  // namespace adr
