# Release notes

## 2.4.0

This release is about the command-line tool, `adr`. The plugin, the engine and
the model weights are unchanged from 2.3.2, and existing commands give the same
frames.

### New

- **For agents and scripts.** `adr controls` prints every control and option as
  JSON, with its range, default and the plugin parameter it mirrors. `adr guide`
  explains how to work with the tool: which control answers which fault and how
  to check a result.
- **Picture area.** `--picture-area X,Y,W,H` leaves everything outside the
  picture of an overscanned scan, such as the sound track, exactly as it was.
- **Plugin abilities the tool did not have.** Give the original back on a
  picture cleaned elsewhere (`--additional-source`), use the Cleaning defaults
  (`--factory-settings`, `--load-defaults`, `--save-defaults`), and try another
  recovery confidence without scoring the shot again (`--reuse-recovery-maps`).
- `--params` also takes the JSON summary of an earlier run.

### Changed

- Settings that contradict each other are refused instead of ignored, for
  example `--recovery-maps` without auto recovery. Check scripts that pass such
  settings. The [changelog](../CHANGELOG.md) lists them.

## 2.3.2

Fixes for older AMD Radeon cards. Nothing changes on other GPUs or on the CPU.

### Fixed

- **Crash on Radeon RX 400 and RX 500 cards.** On Windows, 2.3.0 and 2.3.1
  crashed on these cards as soon as the plugin or `adr` started to use the GPU.
  If you have one of them, update.
- **Wrong pixels on a busy Radeon RX 400 or RX 500 card.** When another program
  used the GPU at the same time, a few frames could come out with wrong pixels.
  This was seen on an RX 580 on small frames, also with 2.2.0. The plugin and
  `adr` now give exact results there. The fix makes these cards, and older
  Radeon cards, slower: about 25% on a 2K frame on an RX 580.

The cleaning, the controls and the model weights are unchanged from 2.3.1.

## 2.3.1

Fixes for the `adr` command-line tool and the Linux installer, and the High
frequency view on the command line. Cleaning is unchanged from 2.3.0.

### Fixed

- **`adr` from the `PATH`.** In 2.2.0 and 2.3.0, `adr` started by name from the
  `PATH` (or through a link) did not find the models next to the program and
  stopped with "auto recovery model not found". It now finds them.
- **Linux installer.** `install.sh` installed the plugin with the permissions
  of the shell it was started from. From a shell with a restrictive `umask`,
  `sudo ./install.sh` left the plugin readable by root only and the host did
  not load it. The installed files are now readable by every user.
- **Linux diagnostic log.** The Linux plugin recorded its source revision as
  `unknown`. It now records the revision it was built from.

### New

- **High frequency view on the command line.** `adr clean --view high_frequency`
  writes the High frequency view of the cleaned frames, with `--hf-sigma` and
  `--hf-gain`. `adr high-frequency` renders the same view of frames that are
  already on disk, with no cleaning, for checking frames cleaned with other
  tools. The plugin and the tool use the same code for this view, so their
  pictures are identical.

The cleaning, the controls and the model weights are unchanged from 2.3.0.

## 2.3.0

Detail guard, a simpler Inspector, real-time GPU playback in DaVinci Resolve,
and faster Auto recovery and Find dirt.

### New

- **Detail guard (high frequency).** A new option in **Cleaning**, off by
  default. After cleaning, each repaired spot is compared with the previous and
  next frames of the same shot. Where the cleaning removed real moving detail
  (grain, edges, highlights), the original picture is put back. It runs live on
  the GPU, with no calculation step and no matte files. It does not catch every
  case, and it can give back one-frame colour stains on stain-damaged colour
  negative, so leave it off on that material. With it off, the output is
  identical to 2.2. On the command line: `--detail-guard on`.

### Changed

- **Simpler Inspector.** The **Cleaning** group now holds the four controls
  used on almost every shot: **Sensitivity**, **Motion guard**, **Detail guard
  (high frequency)** and **Analyse**. **Auto recovery (AI)** is its own group,
  and the expert options are in **Advanced cleaning**. Both start collapsed.
  Existing projects and saved cleaning profiles still work.
- **Real-time playback in DaVinci Resolve.** On CUDA and Metal the picture now
  stays on the GPU between Resolve and the plugin, including painted repairs
  and the checking views. The **High frequency** view is the exception and is
  still filtered on the CPU. A 2K Cineon log scan plays at 24 fps with Auto
  recovery on (measured in DaVinci Resolve Studio 21.2.2 on Windows with an
  NVIDIA RTX 4500 Ada).
- **Faster Auto recovery (AI) and Find dirt (shot).** On 48 frames of 2K Cineon
  log footage in the same Resolve setup, **Calculate recovery** went from 53 s
  to 10.1 s and **Find dirt (shot)** from 54.0 s to 14.9 s. The output is the
  same as before on every backend.
- **Faster cleaning** on Metal, CUDA and OpenCL, with identical output.

### Fixed

- **Plugin version.** The 2.2.0 plugin identified itself as 2.1.1 to hosts and
  in the diagnostic log. 2.3.0 reports its own version.

### Known issue

- **`adr` from the `PATH`.** In 2.2.0 and 2.3.0, `adr` started by name from the
  `PATH` does not find the models next to the program and stops with "auto
  recovery model not found". Call the program by its full path, or set
  `ADR_RECOVERY_MODEL` and `ADR_FIGUE_MODEL`. The plugin is not affected. Fixed
  in 2.3.1.

The model weights are unchanged from 2.2.0.

## 2.2.0

One-pass cleaning for repeated-frame footage, dirt-check and dirt-brush tools,
a high-frequency inspection view, an updated auto-recovery model, and the
standalone `adr` command-line tool for macOS, Windows and Linux.

### New

- **Repeated frames (Off, Every N frames, Detect).** Cleans footage whose film
  frames were repeated to fit a higher frame rate (such as 16 or 18 fps film on
  a 24 fps timeline, or 2–8 frame optical holds) in one pass. Each film frame is
  cleaned once against the neighbouring film frames and every copy receives
  byte-identical pixels
  ([#10](https://github.com/fabiocolor/Advanced-Dirt-Removal/issues/10)).
- **Dirt check (in Auto recovery).** Keeps the repair on one-frame dirt (blobs,
  hairs, fibres, specks) that auto recovery would otherwise give back, combining
  a neighbour-content test with the dirt detection model while leaving moving
  texture (spray, rain) to auto recovery.
- **Find dirt & dirt brushes (Spanish dirt removal).** Proposes editable
  soft-edged Spanish dirt removal strokes for the current frame or the entire
  shot directly inside DaVinci Resolve, with a progress panel and **Cancel**.
  Designed for a two-node workflow: run automatic cleaning + Auto recovery on
  node 1, then finalise remaining spots with **Find dirt (shot)** and manual
  painting on node 2.
- **High frequency view.** Displays the restored picture minus a Gaussian blur
  amplified around 0.5 grey, with **High frequency sigma** and **High frequency
  gain** controls, making residual dirt and grain easier to check during manual
  cleanup.
- **Updated auto-recovery model.** Updated recovery weights (CC BY-NC 4.0,
  SHA-256 `f1e0b7a6…`) paired with the dirt detection model (CC BY-NC 4.0,
  SHA-256 `a9ff7c3d…`).
- **Command-line tool (`adr`).** Standalone headless binary for macOS
  (universal), Windows and Linux (`adr-cli-2.2.0-<platform>`) with full feature
  parity (automatic cleaning, Cineon log, Auto recovery, `--dirt-check on`,
  `--find-dirt`, Repeated frames, masks and painted strokes).
- **Linux progress panel.** **Calculate recovery**, **Dirt check**, **Detect**
  and **Find dirt (shot)** now show a desktop progress dialog with **Cancel** on
  Linux.

### Changed

- **Auto recovery Confidence default lowered to 0.50** (was 0.80), with the
  slider range widened down to **0.20** (was 0.50) so real detail can be
  recovered more easily on varied footage.
- **Plain control names** throughout the UI and messages (**Auto recovery**,
  **Dirt check**, **Dirt brushes**, **Find dirt**).

### Fixed

- **Whole-shot passes on long Resolve shots (>200 frames).** **Detect**
  (Repeated frames), **Calculate recovery** and **Dirt check** now run outside
  the render as soon as requested from the Inspector, avoiding Resolve's
  in-render GPU frame cache limit that could return the wrong frame on long
  shots.
- **16/18 fps clips on 24 fps timelines in Resolve (#10).** The effect detects
  Resolve's converted-frame-rate neighbour behaviour and cleans each frame from
  its own neighbours so every frame renders cleanly, including the last frame.
- **Grainy 4K auto-recovery memory use and speed.** Streams 64-crop batches
  (~21 MB constant buffer instead of multi-GB allocations on grainy 4K scans)
  and optimises neural-network convolution kernels across Metal, CUDA, OpenCL
  and CPU with bit-identical output.
- **Windows Cancel on Find dirt (shot).** The progress window stays responsive
  independently of Resolve's UI thread.
- **Linux stroke navigation.** **Previous stroke** and **Next stroke** now move
  the Resolve playhead on the Color and Edit pages.
- **Repeated frames auto-detection across cuts and compressed codecs.**
  **Detect** now handles up to 8× optical holds, mixed exact-zero and
  compressed H.264 copies, and hard cuts from quiet scenes to bright moving
  shots without falsely freezing the quiet shot.
- **Clearer GPU upload errors.** Out-of-memory errors now report the cause and
  what to do.

## 2.1.1

Faster multi-node graphs and scrubbing in DaVinci Resolve, and a more reliable
Cancel button for **Calculate recovery**.

### Fixed

- **Faster stacked nodes and mid-shot scrubbing.** Jumping into the middle of a
  shot now warms up from a small local window instead of replaying every frame
  from the start of the shot. Cached frames ask upstream nodes only for the
  current frame, and every node keeps a bounded least-recently-used cache of
  recent cleaned frames (whether **Paint in viewer** is on or off), within the
  same memory cap introduced in 2.1.0.
- **Faster thumbnails in DaVinci Resolve.** Node thumbnails clean only a small
  local window and skip warmup frames instead of repairing from frame 0.
- **Reliable Cancel for Calculate recovery.** **Cancel calculation** now stops
  a queued or running job immediately, even when **Bypass** is on or Resolve is
  serving a cached node. If a calculation stays queued without a full render
  starting, the status note explains why.

### Unchanged

- Sequential renders from the start of a shot keep full motion history and give
  the same output as 2.1.0.
- The auto-recovery model weights are unchanged from 2.1.0 (CC BY-NC 4.0,
  SHA-256 `1ba9c708…`).

## 2.1.0

Paint directly in the viewer in DaVinci Resolve, and much lower memory use on
long shots.

### New

- **Paint in the viewer (DaVinci Resolve).** Paint recovery or Spanish dirt
  removal directly in the effect's viewer, on the Fusion, Color and Edit
  pages. No Mask Paint node is needed. Paint, Erase and Select, with round,
  square and rectangle brushes. Strokes can be held over several frames,
  moved, resized and deleted, and **Previous stroke** and **Next stroke** jump
  to them. **Undo paint** and **Redo paint** keep their own history, so
  Resolve's undo stays with the timeline.
- **Additional source.** Paint a processed export back to the original:
  connect the aligned original to the effect's second input and choose
  **Additional source**. Nothing is cleaned; only the current frame is read.
- **Separate settings for Recovery and Spanish dirt removal.** Each method
  keeps its own cleaning settings in the project. Spanish starts with stronger
  settings for manual dust cleaning.
- **Cleaning defaults.** Save your own settings for each method and load them
  in other nodes and projects.
- **Calculate recovery** shows progress and elapsed time, can be cancelled,
  and reuses mattes it has already saved. On Windows a small panel shows the
  progress.
- **Updated auto-recovery model.** Retrained for better detail preservation.
  Review the matte on new material as usual; weights remain under CC BY-NC 4.0.

### Fixed

- Fixed runaway memory use on long shots
  ([#9](https://github.com/fabiocolor/Advanced-Dirt-Removal/issues/9)) and
  reduced GPU memory use in Resolve. On a 330-frame 2K shot with auto recovery,
  peak memory dropped from ~16 GB (with swap) to ~10 GB (no swap).
- Memory is freed cleanly when a shot or its settings change, and after CPU
  processing on Windows.
- Much faster Spanish dirt removal while painting: untouched frames are
  skipped, painted frames clean only their local window, and scrubbing or
  painting downstream reuses cached frames instead of cleaning them again.
- Fixed a crash in some hosts after Calculate recovery.

### Changed

- **Mask** is now called **Method** in Resolve and **Mode** in other hosts.
  Projects that use the Mask input keep working as long as the built-in brush
  isn't used.
- Automatic cleaning gives the same results as in 2.0. Auto recovery uses the
  new model, so its mattes can differ.

## 2.0.0

Advanced Dirt Removal 2.0 is a stand-alone OFX plugin with its own temporal
repair engine. Version 1.x was a Fusion macro for DaVinci Resolve that wrapped
Resolve's built-in dirt removal. 2.0 replaces it, and it works in DaVinci
Resolve, Nuke and other OFX hosts on macOS, Windows and Linux.

### New

- **Own repair engine.** It looks for dirt, dust and sparkle that appear in one
  frame only and fills them from the neighbouring frames, with motion
  compensation. It runs on Apple Metal, NVIDIA CUDA and OpenCL (AMD, Intel,
  NVIDIA), and on the CPU when there is no usable GPU. Every backend gave the
  same output in testing.
- **Input encoding.** Video, or Cineon log for film scans. The effect cleans in
  linear and puts only its change back in log, so untouched pixels keep their
  exact values.
- **Auto recovery.** A small built-in model gives back repaired spots that look
  like real picture detail. **Calculate recovery** goes through the whole shot
  and saves the matte to disk. It is calculated again by itself when a cleaning
  control or the input encoding changes. **Confidence** adjusts it without
  calculating again. It is a help, not a decision: check it on every shot.
- **Recovery mask.** Paint (Mask Paint, Magic Mask, roto, any alpha) where the
  original should stay. With auto recovery on, white strokes give the original
  back and black strokes keep the repair.
- **Spanish dirt removal.** Manual frame-by-frame dust cleaning: paint a small
  mask over a speck and only that spot is repaired.
- **Views.** Restored, Red difference (every repair in red on a grey picture),
  True difference and the auto-recovery matte.
- **Installers** for macOS (`.pkg`), Windows (setup program) and Linux
  (tarball with `install.sh`). They are unsigned; [INSTALL.md](INSTALL.md)
  says how to open them.

### Changed from 1.x

- One plugin instead of the Linear and Cineon macros. The 1.x optical-flow
  motion mask is replaced by **Motion guard** and auto recovery.
- The Windows installer is machine-wide now (the OFX folder needs
  administrator rights) and removes a 1.x installation, including its macros.
  On macOS and Linux a 1.x macro is left in place.

### Licences

The source code is MIT. The auto-recovery model weights are under CC BY-NC 4.0
(non-commercial use only), in `WEIGHTS_LICENSE`. This release uses weights
version 2.0.0, attached as `recovery-model-2.0.0.bin`.
For commercial use of the weights, contact me through
[github.com/fabiocolor](https://github.com/fabiocolor).

### Requirements

- macOS 12 or later (Apple silicon or Intel), Windows 10/11 x64, or Linux
  x86-64 with glibc 2.27 or newer (Rocky/Alma Linux 8 and later, Ubuntu 20.04
  and later).
- A GPU with Metal, CUDA (NVIDIA, compute capability 7.5 or newer) or OpenCL
  1.2. Otherwise it runs on the CPU, much more slowly.

### Tested

The full list is in [TESTED.md](TESTED.md). In short: DaVinci Resolve Studio 21
(Fusion page) and Nuke 17 on macOS, Windows and Linux, with output identical to
the macOS reference on every system and GPU tested. The Resolve Color and Edit
pages, other OFX hosts and Intel Macs haven't been tested yet. Premiere Pro and
After Effects aren't supported yet.
