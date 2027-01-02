// What an agent needs to drive adr without the OFX host: the options that are
// not plugin controls (with the plugin parameter or input each one mirrors),
// the plugin parameters that have no command-line counterpart and why, and the
// working guide printed by `adr guide` and carried in `adr controls`.
//
// cli/tests/test_agent_interface.py checks these tables against the plugin's
// own parameter definitions in ofx/src, so a parameter added to the plugin
// fails the test until it is mirrored or listed here.
#pragma once
#include <string>
#include <vector>

namespace adrcli {

// Stages, in the order a frame goes through them.
inline const std::vector<const char*>& stage_order() {
  static const std::vector<const char*> list = {"input", "repeated_frames", "cleaning", "recovery", "view", "output"};
  return list;
}

struct Option {
  const char* name;                   // as typed, e.g. "--mask"
  const char* value;                  // "" for a switch
  const char* fallback;               // what applies when the option is not given
  const char* stage;
  std::vector<const char*> ofx_ids;   // plugin parameters or inputs it stands for (empty: command line only)
  const char* description;
};

inline const std::vector<Option>& options() {
  static const std::vector<Option> list = {
      {"--input", "INPUT", "required", "input", {"clip:Source"},
       "The shot: a folder holding one DPX or OpenEXR sequence, a pattern (%08d or ####) or one file. Short form -i."},
      {"--single", "", "off", "input", {}, "Treat one file as a one-frame clip (no neighbouring frames, so nothing can be repaired from them)."},
      {"--frames", "SPEC", "every frame of the sequence", "input", {},
       "Frames to clean and write: 1001-1100, 1005 or 1001-1010,1050. Neighbouring frames are read for context but not written."},
      {"--clip", "A-B", "the run of consecutive frames on disk around the requested frames", "input", {},
       "The shot's first and last frame. Temporal context never reaches outside it; give it when one folder holds several shots."},
      {"--warmup", "N|all", "8", "input", {},
       "Frames before the first requested frame fed for motion history, as the plugin does after a seek. all starts at the clip's first frame."},
      {"--set", "NAME=VALUE", "", "cleaning", {}, "Any control by name; repeatable. --NAME VALUE is the same."},
      {"--params", "FILE.json", "", "cleaning", {},
       "Controls from a JSON object {\"sensitivity\": 0.9}, or from the summary of an earlier run (its \"controls\" list), to repeat its settings."},
      {"--factory-settings", "", "off", "cleaning", {"cleaning_default_factory"},
       "Start from the plugin's factory cleaning settings of the chosen --mask-mode (Use factory settings). Recovery: the defaults. "
       "Spanish dirt removal: sensitivity 1, extra_sensitivity on, analysis_detail 1, repair_amount 1.5, motion_guard 0. "
       "Controls given on the command line or in --params still win."},
      {"--load-defaults", "", "off", "cleaning", {"cleaning_default_load"},
       "Start from this user's saved cleaning settings for the chosen --mask-mode (Load my default), the file the plugin's "
       "Save as my default writes. Controls given on the command line or in --params still win. Fails if nothing is saved."},
      {"--save-defaults", "", "off", "cleaning", {"cleaning_default_save"},
       "Save this run's cleaning settings as this user's default for the chosen --mask-mode (Save as my default). "
       "The plugin's Load my default then loads them. Replaces the saved file; not with --dry-run."},
      {"--recovery-model", "PATH", "$ADR_RECOVERY_MODEL, then recovery-model.bin next to the program", "recovery", {},
       "The auto recovery model file."},
      {"--dirt-model", "PATH", "$ADR_FIGUE_MODEL, then figue-model.bin next to the program", "recovery", {},
       "The dirt detection model file (Dirt check and --find-dirt)."},
      {"--recovery-maps", "DIR", "maps are not saved", "recovery", {"recovery_calculate", "recovery_folder"},
       "Save each frame's auto recovery probability map (probability.FRAME.pgm, 0 = not repaired, else 1 + p * 254) and maps.json, "
       "which records the cleaned picture each belongs to (Calculate recovery into a Matte folder). Needs --auto-recovery on."},
      {"--reuse-recovery-maps", "DIR", "every frame is scored again", "recovery", {"recovery_folder"},
       "Use the maps saved by --recovery-maps instead of running the model again, so another --recovery-confidence costs no "
       "scoring (in the plugin, saved mattes are reused and Confidence updates without recalculating). A map is used "
       "only when the frame's cleaned picture is exactly the one it was calculated from; otherwise the run stops. Not with "
       "--dirt-check on."},
      {"--mask", "SPEC", "no mask", "recovery", {"clip:Mask"},
       "A mask image sequence (DPX, OpenEXR, PGM or PPM), matched by frame number. Recovery: white gives the original back, black "
       "keeps the repair. Spanish dirt removal: only the masked area is repaired."},
      {"--mask-offset", "N", "0", "recovery", {}, "Mask frame = frame + N. Needs --mask."},
      {"--boxes", "FILE.json", "no strokes", "recovery",
       {"paint_data", "paint_tool", "paint_shape", "paint_size", "paint_softness", "paint_opacity", "paint_hold", "paint_rect_width",
        "paint_rect_height", "paint_stroke_on", "paint_delete"},
       "Rectangles or brush strokes per frame, in pixels from the top left; they are the plugin's painted strokes. Keys: frame or "
       "first/last (Hold), x y w h (Rectangle) or points with diameter and shape round|square, softness 0..1, opacity 0..1, "
       "erase true|false (the Erase tool). A stroke that is switched off or deleted in the plugin is a box left out here."},
      {"--paint", "FILE", "no strokes", "recovery", {"paint_data", "paint_figue_file", "paint_figue_import"},
       "The plugin's own stroke document (its saved paint data, or one written by --export-strokes)."},
      {"--paint-offset", "N", "0", "recovery", {"paint_figue_offset"}, "Stroke frame = frame + N. Needs --paint."},
      {"--export-strokes", "FILE", "not written", "recovery", {"paint_data"},
       "Write the strokes of this run (boxes, paint, picture area, dirt found) as the plugin's stroke document."},
      {"--find-dirt", "", "off", "recovery", {"paint_figue_generate", "paint_figue_generate_shot"},
       "Spanish dirt removal: find dirt on the requested frames and add each spot as a soft rectangle stroke (Find dirt (frame) "
       "for one frame, Find dirt (shot) for a range)."},
      {"--spanish-route", "auto|window|sequence", "auto", "recovery", {},
       "How Spanish frames are cleaned. window: each painted frame from 8 frames before to 3 after, as the plugin does in DaVinci "
       "Resolve. sequence: one continuous pass, as with a Mask input in other hosts. auto: window for strokes, sequence for --mask."},
      {"--picture-area", "X,Y,W,H", "the whole frame", "recovery", {},
       "Recovery only: the picture inside an overscanned frame, in pixels from the top left. Everything outside it is delivered "
       "exactly as the source (it adds four Recovery rectangles for the whole clip). The plugin has no such control; there the "
       "same is done by painting those rectangles. Cleaning still reads the whole frame."},
      {"--additional-source", "SPEC", "off: the input is cleaned", "recovery",
       {"clip:Original", "paint_source_kind", "paint_source_folder"},
       "Paint source: Additional source. The input is a picture already cleaned elsewhere and SPEC is its aligned original "
       "(same size). Nothing is cleaned: Recovery strokes or a mask give the original back, and the views show what the other "
       "tool changed. Needs encoding video, auto recovery off, repeated frames off and Recovery mode, as in the plugin."},
      {"--additional-source-offset", "N", "0", "recovery", {"paint_source_offset"},
       "Original frame = frame + N. Needs --additional-source."},
      {"--output", "DIR", "required (not for --dry-run or adr info)", "output", {"clip:Output"},
       "Output folder. Never the input folder; an input file is never overwritten. Short form -o."},
      {"--output-pattern", "PATTERN", "the input file names", "output", {}, "File names inside the output folder, e.g. clean.%08d.exr."},
      {"--overwrite", "", "off", "output", {}, "Replace existing files in the output folder."},
      {"--format", "same|dpx|exr", "same", "output", {}, "Output format."},
      {"--dpx-bits", "same|8|10|12|16", "same", "output", {}, "DPX bit depth."},
      {"--exr-type", "same|half|float", "same", "output", {}, "OpenEXR sample type."},
      {"--exr-compression", "same|none|rle|zips|zip", "same", "output", {}, "OpenEXR compression."},
      {"--backend", "auto|metal|cuda|opencl|cpu[:index]", "auto", "cleaning", {},
       "Where the engine runs. Every backend gives the same frames; the CPU is much slower. The plugin's counterpart is the "
       "ADR_BACKEND environment variable."},
      {"--reciprocal-table", "host|amd|intel", "host", "cleaning", {},
       "CPU backend: pin the reciprocal table so CPUs of different makes give identical frames."},
      {"--json", "PATH", "the summary goes to stdout", "output", {}, "Write the JSON summary to a file."},
      {"--no-hash", "", "off", "output", {}, "Skip the per-frame SHA-256 in the summary."},
      {"--dry-run", "", "off", "output", {}, "Check inputs, frames, controls and output names and print the plan; nothing is written."},
      {"--quiet", "", "off", "output", {}, "No progress on stderr. Short form -q."},
  };
  return list;
}

// Plugin parameters with no command-line counterpart, and why none is needed.
struct PluginOnly {
  const char* ofx_id;
  const char* reason;
};

inline const std::vector<PluginOnly>& plugin_only() {
  static const char* ui = "Interactive painting in the host's viewer; on the command line strokes are data (--boxes, --paint).";
  static const char* status = "A status text the plugin shows; the command line reports in its JSON summary.";
  static const char* internal = "Internal storage of the plugin in the host project.";
  static const char* prepared =
      "Prepared shot (experimental) stores original/cleaned pairs so a host can paint without its neighbouring frames; "
      "the command line reads the neighbouring frames from disk.";
  static const std::vector<PluginOnly> list = {
      {"paint", ui},
      {"paint_outlines", ui},
      {"paint_undo", ui},
      {"paint_redo", ui},
      {"paint_previous", ui},
      {"paint_next", ui},
      {"paint_resume", ui},
      {"paint_stroke", ui},
      {"paint_smoothing", ui},
      {"paint_pressure", ui},
      {"paint_keys", ui},
      {"paint_stroke_info", status},
      {"paint_figue_status", status},
      {"recovery_status", status},
      {"cleaning_default_status", status},
      {"recovery_request", internal},
      {"cleaning_profiles", internal},
      {"repeat_groups", internal},
      {"prepare_shot", prepared},
      {"prepare_folder", prepared},
      {"prepare_request", internal},
  };
  return list;
}

// The guide: plain text, one entry per line. Every statement describes what this program does.
inline const std::vector<std::string>& guide_lines() {
  static const std::vector<std::string> lines = {
      "Advanced Dirt Removal (adr): working guide for agents",
      "",
      "What it is for. adr removes dirt, dust and sparkle that appear in one frame of a film scan and fills them from the "
      "neighbouring frames of the same shot. It masks damage with picture from nearby frames; it does not invent detail. It is "
      "the engine and the controls of the Advanced Dirt Removal OFX plugin without an OFX host: the same settings give the "
      "same frames. `adr controls` lists every control and option as JSON with the plugin parameter it mirrors; `adr help` "
      "has the full syntax.",
      "What it is not for. Damage that stays in the same place over several frames (a scratch running down the film, a "
      "stain that lasts) is in the neighbouring frames too, so it is treated as picture and left. Use a scratch or "
      "large-damage tool for those.",
      "",
      "Where this tool sits. Usual signal path for a film scan: 1. signal adjustment (Faded Balancer, `faded-balancer`); "
      "2. stabilisation and position (FilmGate Stabilizer, `fgs_cli`, then Fabiocolor Deflicker, `fabiocolor-deflicker`); "
      "3. damage fixes (Advanced Dirt Removal, `adr`, for single-frame dust and dirt, then scratches and larger damage); "
      "4. long steps such as diffusion healing last, in the background. It is the usual order, not a law: each step should "
      "receive the best signal the steps before it can give, a step whose damage the shot does not have is skipped, and a "
      "step may start from an earlier version when a later one cost it something it needs.",
      "",
      "What to give it.",
      "- The complete, unedited shot as a DPX or OpenEXR sequence, whole frames of 256 to 16384 pixels per side. Give "
      "--clip A-B (the shot's first and last frame) when a folder holds more than one shot: context never reaches outside "
      "the clip.",
      "- Cineon log scans: --encoding cineon_log. Everything else: the default, video.",
      "- Footage at its original frame rate. If film frames are repeated (18 fps film on 24), a speck is in both copies and "
      "is kept; use --repeat-mode detect, or every_n_frames with --repeat-count and --repeat-phase.",
      "- Interlaced material is not supported; deinterlace first.",
      "- adr never writes into the input folder and never overwrites an input file. Write to a scratch folder.",
      "",
      "Work as the plugin is worked: defaults first, then one correction at a time.",
      "1. `adr version` lists the backends this computer can use. `adr clean -i SHOT -o OUT --frames A-B --dry-run` checks "
      "frames, settings and output without writing.",
      "2. Clean a few frames with the defaults: `adr clean -i SHOT -o OUT --frames A-B --clip FIRST-LAST`. "
      "On a shot with speculars, sparkling water or small fast detail, add --auto-recovery on (use a GPU for whole shots).",
      "3. Look at what it did (How to check, below).",
      "4. Change one control, clean the same frames again, compare. Keep the change only if it helped.",
      "5. When the frames are right, clean the shot with the same settings. `--params SUMMARY.json` repeats the settings of "
      "an earlier run from its summary.",
      "",
      "Which control answers which fault.",
      "- Dirt is left: raise --sensitivity (default 0.75, up to 1). Dirt that differs from the picture only in colour: "
      "--analyse rgb. Heavily damaged material that is still dirty at sensitivity 1: --extra-sensitivity on, which can "
      "remove real detail.",
      "- Only dark spots, or only light spots, are dirt: --remove-light off or --remove-dark off leaves the other kind "
      "alone.",
      "- Real detail, grain, edges or highlights are repaired: first --detail-guard on, which puts back real grain, edges "
      "and highlights after checking each repaired spot against the previous and next frame (leave it off on "
      "stain-damaged colour negative, where it can give back one-frame colour stains). If that is not enough, lower "
      "--sensitivity.",
      "- Moving objects are damaged (a fast hand, a wheel): raise --motion-guard (default 0.25; higher protects more and "
      "cleans less in motion).",
      "- Sparks, speculars, rain or other real one-frame detail are removed: --auto-recovery on. A trained model looks at "
      "every repaired spot and gives back those it judges to be real picture. Then --recovery-confidence (0.2 to 0.99, "
      "default 0.5): lower it if real picture is still removed, raise it if dirt comes back. --dirt-check on keeps the "
      "repair on one-frame blobs, hairs and specks that auto recovery would give back; on shots with rain or water spray "
      "look at --view auto_recovery_matte or leave it off.",
      "- Auto recovery is slow on a CPU. Score once with --recovery-maps DIR, then try other confidences with "
      "--reuse-recovery-maps DIR, which runs no model (not with --dirt-check on, whose result depends on the confidence).",
      "- Objects larger than dirt are repaired: --limit-spot-size on with --largest-spot N (pixels, default 25).",
      "- Repairs show a hard edge: keep --blend-repairs on and raise --blend-amount. A found spot is only partly replaced: "
      "raise --repair-amount (default 1, up to 2).",
      "- Frames next to a cut are damaged: give --clip so the other shot is never a neighbour. Inside one clip, "
      "--shot-changes skip leaves frames next to a shot change unrepaired, and --shot-guard sets how cautious guard (the "
      "default) is.",
      "- A one-frame flash (lightning, a photo flash) is repaired as dirt: --flash-guard on.",
      "- One spot was repaired that should not have been: a Recovery box. --boxes FILE.json with the default --mask-mode "
      "gives the original back inside each box; a box with \"erase\": true keeps the repair where auto recovery gave dirt "
      "back.",
      "- A few specks are left and the rest of the frame must not change: Spanish dirt removal. --mask-mode spanish "
      "--factory-settings --boxes FILE.json repairs only inside the boxes, on their frames, and leaves every other pixel "
      "and frame as the source. --find-dirt proposes the boxes; --export-strokes saves them.",
      "- A shot cleaned by another tool lost real detail: --additional-source ORIGINAL with Recovery boxes or a mask "
      "gives the original back there. Nothing is cleaned.",
      "",
      "Picture area. adr needs the whole frame and cleans all of it, overscan, frame lines and perforations included; "
      "never crop the scan for it. The plugin has no picture-area control. On an overscanned scan give --picture-area "
      "X,Y,W,H (pixels from the top left): everything outside it is delivered exactly as the source. It works in Recovery "
      "mode only; Spanish dirt removal already changes nothing outside its strokes.",
      "",
      "How to check a result.",
      "- The JSON summary: exit code 0, \"ok\": true, every requested frame written, and \"warnings\". Per frame, "
      "repaired_pixels counts real repairs (changes above difference_threshold, 0.1 % by default) and changed_pixels any "
      "difference from the source. \"options\" and \"controls\" echo every setting used.",
      "- --view red_difference writes the source in grey with every repair in red: what was touched.",
      "- --view high_frequency writes the restored picture minus a blur, around mid grey: leftover specks and soft or "
      "smeared repairs stand out. Lower --hf-sigma (1 to 2) isolates fine dust and grain; higher (15 to 20) also shows "
      "stains and soft smears. `adr high-frequency -i FRAMES -o DIR` renders it for frames cleaned by any other tool.",
      "- --view true_difference is the change itself, amplified; --view auto_recovery_matte is white where auto recovery "
      "gives the original back.",
      "- Views are review pictures, never a delivery. A run with a view other than restored says so in \"warnings\" and "
      "sets \"delivery\": false. Write views to a review folder and render the delivered frames with the default view.",
      "",
      "What never to do.",
      "- Never deliver a view, and never write into the folder that holds the scan.",
      "- Never clean an edited sequence across cuts without --clip, and never clean a frame-rate conversion with repeated "
      "frames as if every frame were new.",
      "- Never raise several controls at once; you will not know which one cost the detail.",
      "- Never give --extra-sensitivity, or the Spanish factory settings, to a whole frame in Recovery mode to chase the "
      "last specks: use Spanish dirt removal boxes on those specks.",
      "- Values outside a control's range and settings that contradict each other are refused (exit code 2), never "
      "adjusted silently. A control that has no effect with the other settings is reported in \"warnings\".",
      "- The model weights are under a non-commercial licence (WEIGHTS_LICENSE); the code is MIT.",
  };
  return lines;
}

}  // namespace adrcli
