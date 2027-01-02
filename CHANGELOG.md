# Changelog

Longer notes for each release are in [docs/RELEASE_NOTES.md](docs/RELEASE_NOTES.md).

## Unreleased

Command-line tool only. The plugin and the engine are unchanged, and existing
commands give the same frames.

Added
- `adr controls`: every control and option as JSON, with type, range, default,
  stage, description and the plugin parameter each mirrors, the plugin
  parameters that have no counterpart and why, and the guide. `adr params` is
  unchanged.
- `adr guide`: how to work with the tool, for agents: which control answers
  which fault, how to check a result, and where the tool sits in a restoration.
- Plugin abilities the command line did not have: `--additional-source` (give
  the original back on a picture cleaned elsewhere), `--factory-settings`,
  `--load-defaults` and `--save-defaults` (the Cleaning defaults buttons, same
  files as the plugin), and `--reuse-recovery-maps` (another confidence without
  scoring the shot again).
- `--picture-area X,Y,W,H`: everything outside the picture of an overscanned
  frame is delivered exactly as the source.
- `--params` also takes the JSON summary of an earlier run.
- The summary echoes every option (`options`), says whether the run wrote a
  deliverable picture (`delivery`), and warns about controls that have no effect
  with the other settings, views, and strokes outside the requested frames.

Changed
- Contradictions that were ignored are refused (exit code 2): `--recovery-maps`
  or the Auto recovery matte view without auto recovery, `--spanish-route`
  outside Spanish dirt removal, `--mask-offset` without `--mask`,
  `--paint-offset` without `--paint`, and a negative `--warmup`. In a boxes file,
  an `erase` that is not true or false and an unknown `shape` are refused
  (exit code 3).

## 2.3.2

Fixed
- AMD Radeon RX 400 and RX 500 cards (GCN 4) on Windows: 2.3.0 and 2.3.1 crashed
  as soon as OpenCL started, inside AMD's own compiler. One expression in the
  repair kernel is now written so that compiler accepts it. Results are unchanged.
- The same cards could return wrong pixels while another program was using the
  GPU. This also affected 2.2.0 and earlier. On AMD cards of this generation and
  older, OpenCL work is now submitted one step at a time, which gives exact
  results and costs some speed (about 25% on a 2K frame on an RX 580). Other GPUs
  work as before.

## 2.3.1

Added
- Command-line tool: `adr clean --view high_frequency --hf-sigma S --hf-gain G`,
  and `adr high-frequency -i FRAMES -o DIR` renders the High frequency view of
  existing frames without cleaning (to check frames cleaned with DustBuster+,
  Phoenix or by hand). The plugin's CPU path and the tool use one engine
  function, `adr_high_frequency`, so their pictures are identical.
- The **High frequency** view follows the Fabiocolor High frequency view spec
  v1 and is checked against the spec's golden fixture (`tests/high_frequency`,
  CTest `adr_high_frequency`).
- Engine API: `adr_high_frequency`, `ADR_VIEW_HIGH_FREQUENCY` and the
  `hf_sigma`/`hf_gain` fields of `adr_finish_settings` (appended; rebuild hosts
  that link the shared engine library).

Fixed
- Command-line tool: `adr` started by name from the `PATH` (or through a link)
  did not find `recovery-model.bin` and `figue-model.bin` next to the program,
  and stopped with "auto recovery model not found". It now looks next to the
  real program file. In 2.2.0 and 2.3.0, call the program by its full path, or
  set `ADR_RECOVERY_MODEL` and `ADR_FIGUE_MODEL`.
- Linux: the plugin recorded its source revision as `unknown` in the diagnostic
  log, because the build container could not read the git checkout. The build
  script now passes the revision in.
- Linux: `install.sh` copied the plugin with the permissions of the shell it was
  started from, so `sudo ./install.sh` from a shell with a restrictive `umask`
  installed it readable by root only and the host could not load it. The script
  now sets the permissions, and the package script sets them in the archive.
- Windows build script: `-NoCuda` had no effect, because the CUDA option reached
  CMake unexpanded. Release builds are unchanged (CUDA was and is on).

## 2.3.0

Added
- **Detail guard (high frequency)** (**Cleaning**, off by default; `detail_guard`
  on the command line): after cleaning, every repaired spot is checked against the
  previous and next frames of the same shot, and the source is given back where
  the cleaning removed real moving detail (grain, edges, highlights) rather than
  dirt. Spots whose removed signal is mostly colour, contained one-frame defects
  and spots with no detail to protect keep their repair. In blind tests on unseen
  frames its few losses were all on stain-damaged colour negative, so leave it off
  on such material. Off renders bit-identically to 2.2; the check runs on the GPU
  across Metal, CUDA, OpenCL and CPU with identical output on every backend.

Changed
- **Simplified Inspector menu**: flattened the nested cleaning sub-groups into a
  single **Cleaning** group holding the four everyday controls (**Sensitivity**,
  **Motion guard**, **Detail guard (high frequency)**, **Analyse**), with
  **Auto recovery (AI)** clearly separated and collapsed by default, and expert
  controls moved into **Advanced cleaning** (collapsed by default). Existing
  project files and saved cleaning profiles remain compatible.
- **Real-time playback in DaVinci Resolve**: on CUDA and Metal the picture now
  stays on the GPU between Resolve and the plugin, with no download and upload
  for each frame. The views (**Restored**, **Auto recovery matte**, **Red
  difference**, **True difference**), the Cineon log conversion and painted
  repairs are finished on the GPU as well. The **High frequency** view is still
  filtered on the CPU. Frames that a
  Spanish dirt removal node does not touch pass straight through in about 1 ms.
  A 2K Cineon log scan plays at 24 fps with Auto recovery on (NVIDIA RTX 4500
  Ada, CUDA).
- **Faster cleaning on Metal, CUDA and OpenCL**, including Detail guard, whose
  check runs on the GPU in a few milliseconds per frame. All 58 reference cases
  still match byte for byte on every backend.
- **Faster Auto recovery (AI) and Find dirt (shot)**: more of the work runs on
  the GPU and in parallel, with no new dependencies and the same output on
  every backend. On 48 frames of 2K Cineon log footage in DaVinci Resolve
  Studio (NVIDIA RTX 4500 Ada, CUDA), whole-shot **Calculate recovery** went
  from 53 s to 10.1 s (5.2 times faster) and stacked Spanish **Find dirt
  (shot)** from 54.0 s to 14.9 s (3.6 times faster).

Fixed
- The plugin reports its own version. The 2.2.0 plugin identified itself as
  2.1.1 to hosts and in the diagnostic log.

## 2.2.0

Added
- **Repeated frames** (Off, Every N frames, Detect): cleans footage whose film
  frames were repeated to reach a higher frame rate, such as 16 or 18 fps film
  on a 24 fps timeline, in one pass. Each film frame is cleaned once against
  the neighbouring film frames and every copy gets byte-identical pixels
  (issue #10).
- **High frequency** view: the restored picture minus a Gaussian blur, amplified
  around 0.5 grey, for checking repairs. New **High frequency sigma** and
  **High frequency gain** view options for reviewing manual cleanup in Spanish dirt removal.
  Display only.
- **Dirt brushes**: **Find dirt** generates editable Spanish dirt removal strokes from the
  current frame and its neighbours locally in Resolve, for one frame or the
  whole shot. The shot check shows a progress panel with **Cancel**.
- Linux: the progress panel for **Calculate recovery** and **Find dirt (shot)**
  (the desktop's zenity dialog). Before, Linux showed progress only in the
  **Calculation** field, which Resolve did not refresh until another control
  changed.
- **Dirt check** in Auto recovery keeps the repair on dirt that auto recovery
  would give back, with two checks. The neighbour test looks for each sizeable
  spot's content in the previous and next frames, around the frames' overall
  movement; one-frame dirt (blobs, hairs, fibres) is in neither, while real
  picture that moved is. Spots in moving texture (spray, rain) or in showers
  of such spots are left to auto recovery. The dirt detection model recognises small dirt in the
  restored picture (builds with the model). On the command line:
  `--dirt-check on` and `--find-dirt`.
- **Find dirt** also adds a brush for every spot the neighbour test finds, so
  it catches large blobs and hairs that the dirt detection model misses.
- The `adr` command-line tool is a release download for macOS (universal),
  Windows and Linux, with both models (`adr-cli-<version>-<platform>`).
- Build option `ADR_RECOVERY_MODEL_FILE` (with `ADR_RECOVERY_MODEL_JSON`) to
  bundle a newer converted recovery model without changing the weights in the
  repository. The default build still bundles the 2.1.0 weights. See
  [docs/BUILD.md](docs/BUILD.md).

Changed
- Auto recovery **Confidence** now starts at 0.50 (was 0.80) and goes down to
  0.20 (was 0.50). The lower default gives back more real picture that cleaning
  removed; raise it on footage where dirt comes back.
- Controls and messages use plain names: **Auto recovery**, **Dirt check**,
  **Dirt brushes**.

Fixed
- DaVinci Resolve: **Detect** (Repeated frames), **Calculate recovery** and
  **Dirt check** could read the wrong frames on shots longer than about 200
  frames. Resolve keeps every frame an effect reads during one render in GPU
  memory, and once that was full it returned the frame being rendered instead
  of the one asked for. These whole-shot passes now run as soon as you choose
  **Detect**, click **Calculate recovery** or turn **Dirt check** on, outside
  the render, with the progress panel and **Cancel** (like **Find dirt
  (shot)**). Detect's groups are saved with the project. If a pass must still
  run inside a render and Resolve returns wrong frames, it stops and asks you
  to run it from the Inspector instead of saving a wrong result. Auto recovery
  mattes saved by earlier versions are calculated again once.
- A 16 or 18 fps clip on a 24 fps timeline in DaVinci Resolve now renders
  the right picture on every frame. Resolve gives the effect the clip's own
  neighbouring frames, counted from the frame being rendered, so the shot's
  running sequence drifted one film frame ahead and the last frame kept its
  dirt. The effect now notices this and cleans each frame from the
  neighbours fetched for it, which takes about four times longer (issue #10).
- Windows: **Cancel** on the **Find dirt (shot)** progress panel now works. The
  panel belonged to Resolve's window, so it shared Resolve's input while the
  check kept Resolve busy, and the click waited until the check ended. The
  panel now stays on top by itself. It also opens when another window has the
  focus, and the log says why it closed.
- When a frame cannot be loaded onto the GPU, the error now gives the reason.
  It could end after "auto recovery:" or "Advanced Dirt Removal upload:" with
  no explanation. Running out of GPU memory is now named, with what to do.
- Repeated frames **Detect**: tightened automatic repeat detection so hard cuts
  from quiet low-motion shots to bright moving shots never freeze the quiet
  shot, mixed exact-zero and compressed H.264 copies split cleanly, and 6×–8×
  optical holds are detected automatically.
- Linux: **Previous stroke** and **Next stroke** now move the Resolve playhead
  to the stroke's frame on the Color and Edit pages. The plugin looked for
  Resolve's script interpreter in the wrong folder, so the stroke was selected
  but the viewer stayed on the current frame.

## 2.1.1

Fixed
- Much faster multi-node pipelines and mid-shot scrubbing: uncached jumps clean
  only a local window instead of replaying from the start of the shot, cached
  frames request only themselves from upstream nodes, and every node keeps a
  small bounded cache of recent cleaned frames (including when **Paint in
  viewer** is off).
- Faster node thumbnails in DaVinci Resolve.
- **Cancel calculation** for **Auto recovery** now always stops a queued or
  running calculation, including when **Bypass** is on or the node is cached,
  and explains when Resolve has not started a full render yet.

## 2.1.0

Added
- Painting directly in the viewer in DaVinci Resolve (Fusion, Color and Edit
  pages): Paint, Erase and Select, round, square and rectangle brushes, held
  strokes, Previous/Next stroke, and Undo paint/Redo paint.
- **Additional source** input, to paint a clip cleaned elsewhere back to its
  original.
- Separate cleaning settings for Recovery and Spanish dirt removal, and
  **Cleaning defaults** to save and load your own.
- Progress, cancel and reuse of saved mattes for **Calculate recovery**.
- A new auto-recovery model.

Fixed
- Memory filling up on long shots (#9).
- Lower GPU memory use in Resolve; memory freed after CPU processing on
  Windows.
- Faster Spanish dirt removal while painting.

Changed
- **Mask** is called **Method** in Resolve and **Mode** in other hosts.

## 2.0.0

A new plugin. 1.x was a Fusion macro around DaVinci Resolve's built-in dirt
removal. 2.0 is a stand-alone OFX plugin with its own temporal repair engine,
for Resolve, Nuke and other OFX hosts on macOS, Windows and Linux.

Added
- Own repair engine on Apple Metal, NVIDIA CUDA, OpenCL and the CPU, with the
  same output on all of them.
- Input encoding: Video or Cineon log.
- Auto recovery, with a **Calculate recovery** button and a **Confidence**
  control.
- Recovery mask through the Mask input, and Spanish dirt removal: manual
  frame-by-frame dust cleaning, only inside a small painted mask.
- Views: Restored, Red difference, True difference, Auto recovery matte.
- Installers for macOS (`.pkg`), Windows (setup program) and Linux (tarball
  with `install.sh`).
- A diagnostic log for issue reports.

Changed
- One plugin replaces the Linear and Cineon macros. The 1.x optical-flow motion
  mask is replaced by **Motion guard** and auto recovery.
- The Windows installer is machine-wide now (the OFX folder needs
  administrator rights) and removes a 1.x installation. On macOS and Linux a
  1.x macro is left in place.

Licences
- Source code stays MIT.
- The auto-recovery model weights are under CC BY-NC 4.0
  ([WEIGHTS_LICENSE](WEIGHTS_LICENSE)), versioned per release, and attached to
  each release as a separate file.

## 1.1.3 (1 July 2026)

- Restored the validated dirt removal macro release.
- winget install and upgrade instructions for Windows.

## 1.1.2 (10 February 2026)

- Simpler silent install, so automated installs don't uninstall by accident.

## 1.1.1 (10 February 2026)

- Silent install and uninstall made more reliable for automation.

## 1.1.0 (10 February 2026)

- macOS and Windows installers, shipped in ZIP files, replacing the old
  scripts.
- Version numbers aligned for winget.

## 1.2 (23 November 2025)

- Two macros: `Advanced Dirt Removal.setting` for video and
  `Advanced Dirt Removal Cineon.setting` for Cineon film scans, with the
  Cineon conversion built in.
- A clearer **Motion Mask Safety** control, and separate defaults for each
  macro.

The 1.2 tag predates the 1.1.x tags; the 1.1.x numbers were chosen later for
winget.
