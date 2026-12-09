#pragma once

#include "adr/adr.h"
#include "gpu/device.h"

namespace adr {
struct FigueModel;
std::shared_ptr<FigueModel> load_figue_model(Device& device, const std::string& path);
std::vector<adr_figue_box> figue_frame(Device& device, const FigueModel& model, const float* prev,
                                      const float* current, const float* next, int width, int height);
}
