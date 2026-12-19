// Group "motion": multilevel pair motion estimation.
#pragma once

#include "stages/stages.h"

namespace adr {

// RetainedPairMotion. Every tensor stays on the device.
struct PairMotion {
  Tensor vectors;      // final byte-level vectors, int16 (gh,gw,2)
  Tensor history;      // packed_levels[2].regularized.vectors, int16
  Tensor scene_error;  // uint8 error plane used for cut/flash statistics
  std::vector<Tensor> levels;  // regularized packed levels[:-1] then byte searches
  Tensor motion_noise;         // float32 scalar, shape {}
};

// estimate_prepared_pair with the default MotionSearchConfig for the pyramid
// depth. seed: int16 (sh,sw,2) from reduce_motion_vectors(history).
// motion_noise: optional float32 scalar from the nearest reference (|offset|==2).
PairMotion estimate_pair(Device& device, const Prepared& current, const Prepared& reference, const Tensor& seed,
                         const Tensor* motion_noise);

// Batched variant of estimate_pair for independent reference frames of the same
// current frame; runs each pyramid stage concurrently across the batch on
// backends that support concurrent compute dispatch (bit-identical to calling
// estimate_pair sequentially). noise_source[i] >= 0 feeds outs[noise_source[i]].motion_noise
// into pair i's noise_thresholds stage (used for offsets -2/+2 referencing -1/+1).
std::vector<PairMotion> estimate_pairs_batch(Device& device, const Prepared& current,
                                             const std::vector<const Prepared*>& references,
                                             const std::vector<Tensor>& seeds,
                                             const std::vector<int>& noise_source);

// reduce_motion_vectors(source, quantum=1).
Tensor reduce_motion_vectors(Device& device, const Tensor& source);

// Device float32 scalar: mean of a uint8 plane (integer sum, one division).
Tensor error_mean(Device& device, const Tensor& error);

}  // namespace adr
