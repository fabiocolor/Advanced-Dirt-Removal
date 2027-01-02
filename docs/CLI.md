# Command-line tool (`adr`)

`adr` runs Advanced Dirt Removal without an OFX host. It reads a DPX or
OpenEXR sequence, cleans the frames you ask for with the same engine and the
same controls as the plugin, and writes them to another folder. It is meant
for scripts, render farms and agents: every run ends with a JSON summary and a
meaningful exit code.

Its output is identical to the plugin's. On real film scans every delivered
frame has the same SHA-256 as the plugin's render of the same frame, with the
same controls; see [How it matches the plugin](#how-it-matches-the-plugin).

## Build

`adr` is built with the plugin:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release [-DADR_WITH_CUDA=ON] [-DADR_WITH_OPENCL=ON]
cmake --build build --config Release --parallel --target adr
build/cli/adr version
```

The engine is linked in statically, so `build/cli/adr` stands alone. The
auto-recovery model (`recovery-model.bin`) and its licence are copied next to
it. ZIP-compressed OpenEXR needs zlib at build time (`-DADR_BUILD_CLI=OFF`
leaves the tool out of the build).

## Download

Each release has a command-line tool archive per platform, next to the plugin
installers: `adr-cli-<version>-linux-x86_64.tar.gz`,
`adr-cli-<version>-macos-universal.tar.gz` and `adr-cli-<version>-win64.zip`.
Each holds one folder with the program, both models (`recovery-model.bin`,
`figue-model.bin`), the licences and this guide. Keep the models next to the
program and put the folder on your `PATH`, or call the program by its path:

```sh
tar -xzf adr-cli-<version>-linux-x86_64.tar.gz
adr-cli-<version>-linux-x86_64/adr version
```

On macOS the program is not notarised: after downloading with a browser, run
`xattr -dr com.apple.quarantine adr-cli-<version>-macos-universal` once.
The tool does not need the plugin to be installed. It uses the same GPU
backends (CUDA, OpenCL, Metal) and falls back to the CPU.

## Quick start

```sh
# Clean frames 1001-1100 of a shot with the plugin's defaults
adr clean -i /scans/reel1 -o /out/reel1 --frames 1001-1100

# Cineon log scan, with live Detail guard and auto (neural-network) recovery
adr clean -i '/scans/reel1/reel1.%08d.dpx' -o /out/reel1 \
    --encoding cineon_log --sensitivity 0.85 --detail-guard on --auto-recovery on --json run.json

# Check what would happen, write nothing
adr clean -i /scans/reel1 -o /out/reel1 --frames 1001-1010 --dry-run

# Spanish dirt removal: repair only inside boxes drawn on two frames
adr clean -i /scans/reel1 -o /out/reel1 --frames 1004-1006 \
    --mask-mode spanish --boxes boxes.json

# Review: grey picture with every repair in red
adr clean -i /scans/reel1 -o /out/review --frames 1001-1010 --view red_difference

# Review: High frequency view of the restored frames
adr clean -i /scans/reel1 -o /out/review --frames 1001-1010 --view high_frequency

# High frequency view of frames cleaned elsewhere (no cleaning), as 8-bit DPX stills
adr high-frequency -i /restored/reel1 -o /out/hf --frames 1001-1010 \
    --format dpx --dpx-bits 8

# Another confidence without scoring the shot again
adr clean -i /scans/reel1 -o /out/a --frames 1001-1100 --auto-recovery on --recovery-maps /out/maps
adr clean -i /scans/reel1 -o /out/b --frames 1001-1100 --auto-recovery on --recovery-confidence 0.7 \
    --reuse-recovery-maps /out/maps

# Overscanned scan: clean the picture, deliver the rest exactly as scanned
adr clean -i /scans/reel1 -o /out/reel1 --frames 1001-1100 --picture-area 100,60,1900,1440
```

`adr help` documents every option. `adr params` lists every control as JSON,
`adr info -i INPUT` describes an input sequence, and `adr version` lists the
versions and the backends available on this computer.

## For agents

- `adr guide` prints how to work with the tool as plain text: what it is for,
  where it sits in the usual signal path, defaults first and then one correction
  at a time, which single control answers which fault and in which direction,
  how to check a result, and what never to do.
- `adr controls` prints one JSON document:
  - `controls`: every control with `option`, `type`, `min`/`max` or `choices`,
    `default`, `ofx_id` (the plugin parameter it mirrors), `stage`,
    `description`, `active_when` (when it only applies with another setting) and
    `spanish_factory_value` (where the plugin's Spanish factory setting differs);
  - `options`: every other option, with the plugin parameters or inputs it
    stands for (`ofx_id`, where `clip:NAME` is an input) and its default;
  - `plugin_only`: the plugin parameters with no counterpart here, and why
    (viewer painting, status texts, the plugin's internal storage);
  - `stage_order`, and `guide` (the lines of `adr guide`).

`cli/tests/test_agent_interface.py` compares this document with the plugin's
parameter definitions, so the two cannot drift apart. `adr params` is the
earlier, shorter list and stays as it was.

Nothing is adjusted silently. A value outside a control's range and settings that
contradict each other are refused (exit code 2). A changed control that has no
effect with the other settings is reported in `warnings`.

## Input

`-i` takes a folder holding one sequence, a pattern (`reel1.%08d.dpx` or
`reel1.########.exr`), or one file. A single file that belongs to a numbered
sequence is cleaned with its neighbours as temporal context; `--single` treats
it as a one-frame clip instead.

- **DPX**: 8, 10 (filled, method A or B), 12 or 16 bit; RGB, RGBA or one
  channel; either byte order. Values are read as `code / (2^bits − 1)`.
- **OpenEXR**: scanline, half, float or uint; uncompressed, RLE, ZIPS, ZIP or
  PIZ. Values are used as stored.

Every frame that will be read is checked before any cleaning starts: same size,
channels and format across the sequence.

## Frames and temporal context

- `--frames 1001-1100` (or `1005`, or `1001-1010,1050`) chooses the frames to
  clean and write. By default every frame of the sequence is cleaned.
- `--clip A-B` is the shot. Temporal context never reaches outside it. By
  default it is the run of consecutive frames on disk around the requested
  frames, so give `--clip` when one folder holds several shots.
- The tool reads neighbouring frames as the plugin does: up to 8 frames before
  the first requested frame for motion history (`--warmup N`, or `all` to
  start at the clip's first frame) and 3 after each frame (more with auto
  recovery). Requested frames further apart than the warmup are cleaned in
  separate passes, exactly as the plugin does after a seek. Only the requested
  frames are written.

## Output

- `-o DIR` is the output folder. It is created if needed. It may not be the
  input folder, and an input file is never overwritten.
- Files keep the input names unless `--output-pattern clean.%08d.exr` is
  given. Existing files are only replaced with `--overwrite`.
- The format, DPX bit depth, OpenEXR sample type and compression default to the
  input's (`--format`, `--dpx-bits`, `--exr-type`, `--exr-compression`).
  Same-format output keeps the input header: DPX keeps every header byte
  (timecode, frame position, film fields), OpenEXR keeps its attributes. PIZ
  input is written as ZIP.
- With the plugin switched off (`--enabled off`) a DPX is written back byte
  for byte identical to its source.
- DPX values outside 0–1 are clipped. `clipped_samples` counts, per frame,
  the samples whose code the clipping changed. With Cineon log, repairs in
  very dark or very bright areas can land outside the 10-bit range; the plugin
  delivers the same values to its host, which clips them the same way when it
  writes DPX. Alpha is passed through (written opaque in the High frequency
  view).
- Each file is written under a temporary name and renamed when complete, so a
  failed or interrupted run never leaves a half-written frame.

## Controls

Every plugin control is available with the plugin's name, default, range and
choices:

```sh
adr clean ... --sensitivity 0.9 --shot-changes skip --remove-light off
adr clean ... --set sensitivity=0.9 --set shot_changes=2
adr clean ... --params settings.json     # {"sensitivity": 0.9, "shot_changes": "skip"}
adr clean ... --params run.json          # every control of an earlier run, from its summary
```

Booleans take `on`/`off`, `true`/`false` or `1`/`0`. Choices take the label
(any case, spaces or dashes as underscores) or the index. Out-of-range values
are refused (exit code 2).

| Group | Controls |
| --- | --- |
| Cleaning | `enabled` |
| Detection | `analyse`, `remove_dark`, `remove_light`, `sensitivity`, `extra_sensitivity`, `analysis_detail`, `limit_spot_size`, `largest_spot`, `extended_range` |
| Processing | `repair_amount`, `blend_repairs`, `blend_amount` |
| Safeguards | `motion_guard`, `shot_changes`, `shot_guard`, `flash_guard`, `detail_guard` |
| Input | `encoding` (`video`, `cineon_log`) |
| Repeated frames | `repeat_mode` (`off`, `every_n_frames`, `detect`), `repeat_count` (2–8), `repeat_phase` (0–7), `repeat_tolerance` (0–5 %) |
| Recovery | `mask_mode` (`recovery`, `spanish_dirt_removal`), `auto_recovery`, `dirt_check`, `recovery_confidence` |
| View | `view` (`restored`, `red_difference`, `true_difference`, `auto_recovery_matte`, `high_frequency`), `difference_threshold`, `red_intensity`, `red_opacity`, `gray_background`, `difference_gain`, `hf_sigma`, `hf_gain` |

What each control does is described in the [user guide](USER_GUIDE.md).
`adr params` prints the full table (type, default, range, choices, help).

### Starting settings of a method

In the plugin, Recovery and Spanish dirt removal each keep their own cleaning
settings, with three **Cleaning defaults** buttons. Here:

| Option | Plugin button | What it does |
| --- | --- | --- |
| `--factory-settings` | Use factory settings | Starts from the factory settings of the chosen `--mask-mode` (for Spanish, the stronger ones below). |
| `--load-defaults` | Load my default | Starts from this user's saved settings for that mode. Refused if none are saved (exit code 3). |
| `--save-defaults` | Save as my default | After a successful run, saves its cleaning settings for that mode. |

Controls given on the command line or in `--params` win over the loaded ones.
The files are the plugin's own (`automatic.adrcfg` and `spanish.adrcfg`), in
`$ADR_USER_DEFAULTS_DIR` or the plugin's folder for this user, so settings saved
in one can be loaded in the other.

## High frequency view

The **High frequency** view is the same picture as the plugin's High frequency
view (Fabiocolor High frequency view spec v1; the plugin and the tool call the
same engine function, `adr_high_frequency`). Per channel, on the frame's code values:

    out = 0.5 + (picture - Gaussian(picture, sigma)) * gain

Flat areas are mid grey; specks, scratches, stains and soft or smeared repairs
stand out. It is display only and never changes the cleaning.

| Option | Control | Default | Range | Meaning |
| --- | --- | --- | --- | --- |
| `--hf-sigma S` | `hf_sigma` | 6 | 0.5–50 | Blur size in full-resolution pixels. Smaller shows only grain and dust; larger also shows stains and soft smears. |
| `--hf-gain G` | `hf_gain` | 4 | 0–20 | Amplification of the detail around mid grey. |

Two ways to use it:

- `adr clean ... --view high_frequency [--hf-sigma S] [--hf-gain G]` writes the
  view of the restored frames (after masks and auto recovery), exactly as the
  plugin shows it.
- `adr high-frequency -i INPUT -o DIR [--frames A-B] [--hf-sigma S] [--hf-gain G]`
  renders the view of frames as they are on disk, with no cleaning: for
  checking frames cleaned with DustBuster+, Phoenix or by hand. Each frame is
  filtered on its own (no neighbouring frames are read, no GPU is used). It
  takes the same input, `--frames`, `--single`, output (`--format`,
  `--dpx-bits`, `--exr-type`, `--exr-compression`, `--output-pattern`,
  `--overwrite`), `--json`, `--dry-run`, `--quiet` and `--no-hash` options as
  `adr clean`, with the same safety rules (never the input folder or an input
  file). Cleaning options and controls are refused (exit code 2). Its JSON
  summary has `input`, `view` (`hf_sigma`, `hf_gain`), `output`, `frames`
  (`status`, `source`, `output`, `ms`, `clipped_samples`, `output_sha256`),
  `totals`, `warnings` and `ok`.

```sh
adr high-frequency -i /restored/reel1 -o /out/hf --frames 1001-1010 --hf-sigma 3
adr high-frequency -i /restored/reel1/reel1.00001005.dpx -o /out/hf \
    --format dpx --dpx-bits 8 --output-pattern hf.%08d.dpx
```

The output keeps the input format by default. The view is not clamped:
OpenEXR keeps values below 0 and above 1, and DPX clips them to 0–1 as a
display would (`clipped_samples` counts them). Alpha is written opaque. There
is no PNG output; for review stills use 8-bit DPX
(`--format dpx --dpx-bits 8`), which most viewers and Resolve open.

## Auto recovery

`--auto-recovery on` gives back repaired spots that the neural network judges
to be real picture detail, as **Calculate recovery** does in the plugin, with
`--recovery-confidence` (0.2–0.99, default 0.5). `--recovery-maps DIR` also
saves each frame's probability map as an 8-bit PGM (0 = not repaired, else
1 + p × 254), the same values as the plugin's matte folder.

`--dirt-check on` adds the plugin's **Dirt check**: spots whose content is in
neither neighbouring frame keep their repair (the neighbour test; the JSON
summary reports `dirt_unmatched_spots` and `dirt_unmatched_pixels` per frame),
and so do the spots the dirt detection model recognises. In Spanish dirt
removal, `--find-dirt` finds dirt on the requested frames with both and adds
each spot as an editable rectangle stroke, like **Find dirt** in the plugin.
Both need the dirt detection model (`--dirt-model PATH`, `$ADR_FIGUE_MODEL`, or `figue-model.bin`
next to the program).

`--recovery-maps` also writes `maps.json`, which records the cleaned picture each
map belongs to. `--reuse-recovery-maps DIR` then uses the maps instead of running
the model, so trying another `--recovery-confidence` costs no scoring, as in the
plugin. A map is used only when the frame's cleaned picture is exactly the one it
was calculated from; if the frames or the cleaning settings changed, the run
stops (exit code 3). It cannot be used with `--dirt-check on`, whose maps depend
on the confidence.

The model is found in this order: `--recovery-model PATH`,
`$ADR_RECOVERY_MODEL`, `recovery-model.bin` next to the program,
`../share/advanced-dirt-removal/recovery-model.bin`, then the source tree. The
JSON summary records its path and SHA-256. The weights are under
[WEIGHTS_LICENSE](../WEIGHTS_LICENSE) (non-commercial).

The network is fast on a GPU (about 0.2 s per 2K frame on an NVIDIA RTX 4500 Ada
and ~0.5 s on an Apple M5 Pro) and slow on a CPU: on a 6-thread CPU, 960×640 crops
with 73 and 299 spots took 19 and 72 seconds, and a full 2368×1712 frame with 5878
spots took 28 minutes. Use a GPU backend for auto recovery and `--find-dirt` on
whole shots.

## Manual masks: Recovery and Spanish dirt removal

`--mask-mode recovery` (the default) keeps original detail inside the mask.
`--mask-mode spanish` repairs only inside the mask, frame by frame, and leaves
every other pixel and every unmasked frame untouched. Spanish dirt removal
cannot be combined with auto recovery.

In the plugin, Spanish dirt removal starts with stronger cleaning settings.
`--mask-mode spanish` changes no other control, so to start from the same
settings as the plugin add `--factory-settings`, which is the same as:

```sh
--sensitivity 1 --extra-sensitivity on --analysis-detail 1 --repair-amount 1.5 --motion-guard 0
```

There are three ways to give a mask:

1. **Boxes** (`--boxes boxes.json`): rectangles in pixels, origin top left,
   per frame. They become the plugin's own painted Rectangle strokes, so the
   result is what you would get by drawing the same boxes in Resolve.

   ```json
   {"frames": {
     "1005": [{"x": 812, "y": 400, "w": 40, "h": 24}],
     "1006": [{"x": 100, "y": 50, "w": 30, "h": 30, "softness": 0.2, "opacity": 0.8}]
   }}
   ```

   A list form is also accepted, with `frame` or a `first`/`last` range per
   box, and brush strokes as `{"points": [[x, y], ...], "diameter": 12,
   "shape": "round"}`. `"erase": true` removes coverage.
   `--export-strokes FILE` saves the result as the plugin's stroke document.
2. **The plugin's stroke document** (`--paint FILE`), as saved by the plugin in
   Resolve (`--paint-offset N` when it was painted on different frame numbers).
3. **A mask sequence** (`--mask SPEC`): DPX, OpenEXR, PGM or PPM, matched by
   frame number (`--mask-offset N`). Coverage is the alpha of an RGBA mask, or
   the first channel. In Recovery mode, the red/alpha of an RGBA mask is the
   stroke colour: white gives the original back, black keeps the repair even
   where auto recovery would give it back. Frames without a mask file have no
   mask. A mask of another size is mapped by position.

`--spanish-route` chooses how Spanish frames are cleaned. `window` cleans each
painted frame on its own, from 8 frames before to 3 after, as the plugin does
in DaVinci Resolve, and copies frames without strokes unchanged. `sequence`
cleans one continuous pass, as the plugin does with a Mask input in other
hosts. The default, `auto`, uses `window` for boxes and stroke documents and
`sequence` for a mask sequence.

## Picture area

On an overscanned scan the whole frame is cleaned, frame lines and perforations
included. `--picture-area X,Y,W,H` (pixels from the top left) delivers everything
outside that rectangle exactly as the source; inside it the result does not
change. It adds four Recovery rectangles for the whole clip, which is how the
same is done in the plugin, and they combine with `--boxes` and `--paint`.
Recovery mode only, and not with `--mask`.

## Additional source: a picture cleaned elsewhere

`--additional-source SPEC` is the plugin's **Paint source: Additional source**. The
input is a picture another tool already cleaned and `SPEC` its aligned original, of
the same size (frame + `--additional-source-offset N`). Nothing is cleaned and no
GPU is used: `--boxes`, `--paint`, `--picture-area` or `--mask` give the original
back, and the views show what the other tool changed.

```sh
adr clean -i /cleaned/reel1 --additional-source /scans/reel1 -o /out/reel1 \
    --frames 1001-1010 --boxes give_back.json
```

As in the plugin it needs Video input encoding, auto recovery off and repeated
frames off. The statistics compare the output with the original. The output keeps
the input's file header.

## Backends

`--backend auto|metal|cuda|opencl|cpu[:index]`. `auto` tries the GPUs first,
then the CPU. `--reciprocal-table host|amd|intel` pins the CPU backend's
reciprocal table so CPUs of different makes give identical frames. The summary
records the backend and device used.

## JSON summary

The summary goes to stdout, or to `--json PATH`. Progress goes to stderr
unless `--quiet`. It holds:

- `tool`, `version`, `engine`, `kernel_source_sha256`, `command`, `dry_run`;
- `input`: pattern, format, size, channels, bit depth, clip and frames;
- `options`: every option as used, given or not;
- `delivery`: false when the run wrote a view instead of the restored picture. A
  view is for review, never a delivery;
- `controls`: every control with its label, type, default and value;
  `changed_controls` lists the ones not at their default;
- `masks`, `output`, `plan` (the passes the frames are cleaned in),
  `frames_read`, `recovery_model` (path and SHA-256), `backend`;
- `frames`: one entry per requested frame with `status`, `route`, `source`,
  `output`, timings in `ms` (`read`, `engine`, `finish`, `write`, `total`)
  and statistics:
  - `repaired_pixels`: pixels whose change is above `difference_threshold`
    (0.1 % by default), the real repairs;
  - `changed_pixels`, `changed_fraction`: any value differing from the source
    (cleaning moves untouched pixels by less than one 10-bit code);
  - `max_change`, `mask_pixels`, `clipped_samples`;
  - with auto recovery, `spots_scored` and `recovery_matte_pixels`;
  - `output_sha256`: SHA-256 of the float32 RGB frame before it is written
    (`--no-hash` skips it);
- `totals`: frames requested, written and failed, `seconds`, `render_seconds`,
  `frames_per_second` and the device's peak memory; then `warnings`, `ok`,
  `exit_code` and, on failure, `error` (`code`, `kind`, `message` and, when it
  applies, `frame`).

`--dry-run` resolves the input, frames, controls and output names, checks
every header and the output folder, prints the plan, and stops. Nothing is
written and no GPU is used.

## Speed

The engine works on one frame at a time on the GPU (or CPU). Everything else
overlaps with it: the next frames are read and decoded ahead on worker threads,
and finished frames are converted, masked, measured, hashed and written on
other worker threads (up to four frames at once, depending on the CPU), so a
fast GPU is not held up by file I/O. The order and content of the output do not
change.

The per-frame SHA-256 (`output_sha256`) is the largest fixed cost after the
cleaning itself; `--no-hash` skips it. With cleaning switched off, a 6-thread
CPU delivers 2368×1712 10-bit DPX frames at about 5 frames per second with the
hash and 10 without it; that is the tool's ceiling around the engine.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | Every requested frame was written |
| 1 | A frame failed (cleaning, finishing or writing); the summary says which |
| 2 | Bad arguments or control values |
| 3 | Input missing, unreadable or inconsistent |
| 4 | Output refused (input folder, input file, existing file without `--overwrite`) or not writable |
| 5 | No usable backend, or the recovery model is missing |

## How it matches the plugin

The tool feeds the engine the same frames in the same order as the plugin
(including the 8-frame warmup, the restart after a seek and Resolve's painting
window), converts Cineon log the same way, and finishes each frame with the
same code the plugin uses (masks, recovery matte, views). The parity test
`cli/tests/parity.py` renders the same frames with `adr` and with the built
plugin binary loaded into a minimal OFX host (`adr_plugin_parity`), and
compares the SHA-256 of every delivered frame. The results are in
[TESTED.md](TESTED.md#command-line-tool).

```sh
python3 cli/tests/parity.py --build build --dpx /scans/dpx --exr /scans/exr \
    --crop /scans/dpx_crop --out /tmp/adr-parity
```

`cli/tests/gpu_check.py` runs the same check on every GPU backend the build can
open, compares the frames with CPU reference hashes, and measures frames per
second for `adr` and for the plugin. `cli/tests/gpu_pack.py` packs it with a
portable Linux build into one ZIP that runs on a GPU computer without the
source tree.

## Limits

- OpenEXR: scanline single-part files only (no tiled or multi-part). PIZ is
  read but not written.
- DPX: filled 10-bit (method A or B), orientation top-to-bottom left-to-right;
  packed 10-bit (packing 0) is not supported.
- Built and packaged for macOS (universal `arm64`/`x86_64`), Windows x64 and Linux x86-64. Full pixel-parity checks against the plugin ran on Linux (CPU and CUDA); macOS and Windows builds pass the full engine and OFX contract checks.
