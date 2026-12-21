// The OFX plugin's controls, with the same names, defaults, ranges and choices.
// Names are the plugin's stable parameter identifiers.
#pragma once
#include <string>
#include <vector>

#include "adr/adr.h"

namespace adrcli {

enum class Kind { Bool, Choice, Int, Double };

struct Control {
  const char* name;
  const char* label;
  Kind kind;
  double initial, minimum, maximum;
  std::vector<const char*> choices;
  const char* group;
  const char* hint;
  bool cleaning;  // part of the engine's adr_controls (changing it re-cleans)
};

inline const std::vector<Control>& controls() {
  static const std::vector<Control> list = {
      // Cleaning (engine) controls, in the plugin's order.
      {"enabled", "Enabled", Kind::Bool, 1, 0, 1, {}, "cleaning", "Off passes the source through unchanged.", true},
      {"analyse", "Analyse", Kind::Choice, 0, 0, 1, {"Luma", "RGB"}, "detection",
       "Luma finds spots in brightness; RGB also finds spots that differ only in colour.", true},
      {"remove_dark", "Remove dark spots", Kind::Bool, 1, 0, 1, {}, "detection",
       "Repair spots darker than their surroundings (dust on a print, emulsion specks).", true},
      {"remove_light", "Remove light spots", Kind::Bool, 1, 0, 1, {}, "detection",
       "Repair spots brighter than their surroundings (dirt on a negative, scratches through to the base).", true},
      {"sensitivity", "Sensitivity", Kind::Double, .75, 0, 1, {}, "detection",
       "How readily a temporary change is treated as dirt. Higher finds fainter spots and risks repairing real detail.", true},
      {"extra_sensitivity", "Extra sensitivity", Kind::Bool, 0, 0, 1, {}, "detection",
       "For heavily damaged material: drop detail preservation wherever enough neighbouring frames agree. Can remove real detail.", true},
      {"analysis_detail", "Analysis detail", Kind::Double, .5, 0, 1, {}, "detection",
       "Balance of fine versus coarse analysis when separating dirt from grain and noise.", true},
      {"limit_spot_size", "Limit spot size", Kind::Bool, 0, 0, 1, {}, "detection", "Ignore spots larger than Largest spot.", true},
      {"largest_spot", "Largest spot (px)", Kind::Int, 25, 1, 256, {}, "detection",
       "Largest spot diameter repaired when Limit spot size is on.", true},
      {"extended_range", "Extended-range input", Kind::Bool, 0, 0, 1, {}, "detection",
       "Analyse values below 0 or above 1 (scene-referred or log-to-linear material) instead of the normal display range.", true},
      {"repair_amount", "Repair amount", Kind::Double, 1, 0, 2, {}, "processing",
       "How strongly detected spots are replaced from neighbouring frames.", true},
      {"blend_repairs", "Blend repairs", Kind::Bool, 1, 0, 1, {}, "processing", "Soften the edges of repairs so they blend with grain.", true},
      {"blend_amount", "Blend amount", Kind::Double, .5, 0, 1, {}, "processing", "How much repair edges are softened.", true},
      {"motion_guard", "Motion guard", Kind::Double, .25, 0, 1, {}, "safeguards",
       "Protect moving detail from being mistaken for dirt. Higher protects more and cleans less in motion.", true},
      {"shot_changes", "Shot changes", Kind::Choice, 1, 0, 2, {"Off", "Guard", "Skip"}, "safeguards",
       "Frames from another shot are never used for repair. Off: no extra care. Guard: repair frames next to a shot change more "
       "cautiously. Skip: leave frames next to a shot change unrepaired.", true},
      {"shot_guard", "Shot-change guard", Kind::Double, .75, 0, 1, {}, "safeguards", "How cautious Guard is next to a shot change.", true},
      {"flash_guard", "Flash guard", Kind::Bool, 0, 0, 1, {}, "safeguards", "Leave frames detected as single-frame flashes unrepaired.", true},
      {"detail_guard", "Detail guard (high frequency)", Kind::Bool, 0, 0, 1, {}, "cleaning",
       "Fast automatic detail protection: checks repaired spots in high frequency against neighbouring frames and puts back real grain, edges and highlights. Leave off on stain-damaged colour negative.", true},
      // Input encoding (part of the cleaning: Cineon is cleaned in linear).
      {"encoding", "Input encoding", Kind::Choice, 0, 0, 1, {"Video", "Cineon log"}, "input",
       "Video / already converted: values as delivered. Cineon log: Cineon-encoded film scans; cleaning works on linear values "
       "and the repair is put back in log, so untouched pixels keep their exact values. Cineon also turns Extended-range input on.",
       true},
      // Recovery.
      {"mask_mode", "Mode", Kind::Choice, 0, 0, 1, {"Recovery", "Spanish dirt removal"}, "recovery",
       "Recovery keeps original detail inside the mask. Spanish dirt removal repairs only inside the mask (manual, frame by frame).", false},
      {"auto_recovery", "Auto recovery (AI)", Kind::Choice, 0, 0, 1, {"Off", "On"}, "recovery",
       "Model-based detail protection: a trained neural network inspects repaired spots and puts back real picture detail.", false},
      {"figue_check", "Dirt check", Kind::Choice, 0, 0, 1, {"Off", "On"}, "recovery",
       "On: after auto recovery has given detail back, a second model that recognises dirt looks at the result with its neighbouring frames and keeps the repair on the spots it recognises as dirt.",
       false},
      {"recovery_confidence", "Confidence", Kind::Double, .5, .2, .99, {}, "recovery",
       "Give back only spots the model is at least this sure were real picture detail. Higher gives back less. Lower it if real picture is being removed; raise it if dirt comes back.", false},
      // Repeated frames.
      {"repeat_mode", "Repeated frames", Kind::Choice, 0, 0, 2, {"Off", "Every N frames", "Detect"}, "repeat",
       "Off: every frame is a different picture. Every N frames: each film frame appears N times (12 fps on 24). Detect: finds the copies by comparing neighbouring frames, for uneven patterns such as 16 or 18 fps on 24.",
       false},
      {"repeat_count", "Copies per frame", Kind::Int, 2, 2, 8, {}, "repeat",
       "Every N frames: how many times each film frame appears in a row.", false},
      {"repeat_phase", "First new frame", Kind::Int, 0, 0, 7, {}, "repeat",
       "Every N frames: the frame of the shot (counting from 0) where the first complete group of copies starts.", false},
      {"repeat_tolerance", "Copy tolerance (%)", Kind::Double, 0, 0, 5, {}, "repeat",
       "Detect: largest average difference between a frame and the one before it for the two to count as copies. 0 finds it automatically.",
       false},
      // View.
      {"view", "View", Kind::Choice, 0, 0, 4,
       {"Restored", "Red difference", "True difference", "Auto recovery matte", "High frequency"}, "view",
       "Restored: the result. Red difference: grey picture with every repair in red. True difference: the change, amplified. "
       "Auto recovery matte: where auto recovery gives back the original. High frequency: the result minus a Gaussian "
       "blur around 0.5 grey, to check fine detail, residual dirt and soft repairs.", false},
      {"difference_threshold", "Difference threshold (%)", Kind::Double, .1, 0, 100, {}, "view",
       "Red difference: changes smaller than this are not shown in red.", false},
      {"red_intensity", "Red difference intensity", Kind::Double, 8, 0, 100, {}, "view", "Brightness of the red highlights.", false},
      {"red_opacity", "Red highlight opacity", Kind::Double, .85, 0, 1, {}, "view", "Opacity of the red highlights.", false},
      {"gray_background", "Grayscale background", Kind::Double, 1, 0, 1, {}, "view",
       "Brightness of the grey picture behind the red highlights (0 = black).", false},
      {"difference_gain", "Difference gain", Kind::Double, 4, 0, 100, {}, "view", "Gain of the True difference view.", false},
      {"hf_sigma", "High frequency sigma (px)", Kind::Double, 6, .5, 50, {}, "view",
       "High frequency view: size of the Gaussian blur subtracted from the picture, in full-resolution pixels. Display only.",
       false},
      {"hf_gain", "High frequency gain", Kind::Double, 4, 0, 20, {}, "view",
       "High frequency view: gain of the detail around 0.5 grey. Display only.", false},
  };
  return list;
}

inline const Control* find_control(const std::string& name) {
  // Plain-language name for the plugin's figue_check control.
  const std::string key = name == "dirt_check" ? std::string("figue_check") : name;
  for (auto& c : controls())
    if (key == c.name) return &c;
  return nullptr;
}

}  // namespace adrcli
