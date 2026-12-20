# Changelog

Longer notes for each release are in [docs/RELEASE_NOTES.md](docs/RELEASE_NOTES.md).

## Unreleased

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
- **GPU engine and host transport performance**:
  - Ported Detail guard difference detection, ROI extraction, feathered masking
    and blending onto the GPU (cutting Detail guard overhead from ~2–3× slower to
    a few milliseconds per frame across Metal, CUDA and OpenCL).
  - Optimised core GPU kernels across Metal, CUDA and OpenCL (hardware 4-byte SAD
    instructions on CUDA/AMD OpenCL and SWAR lanes on Metal, compacted active-block
    byte searches, exact branch-and-bound motion search and regularisation,
    self-checking adaptive L1/L0 motion search, concurrent Metal command
    dispatch, tiled Gaussian/contrast/finish passes, GPU-side bounds init, and
    batched scene-error downloads) while preserving bit-exact output on all 58
    reference engine hashes.
  - Added zero-copy GPU-to-GPU host transport for CUDA and Metal in DaVinci
    Resolve, GPU-side finishing (`Restored`, `Auto recovery matte`, `Red
    difference`, `True difference`, `High frequency`, Cineon delta and paint
    blending directly into host GPU output with no PCIe round-trips), zero-copy
    GPU passthrough for untouched Spanish dirt removal frames (~1 ms/frame),
    pooled staging buffers, persistent OFX row thread pool and single-pass
    source packing. Real-time 24 fps playback on 2K Cineon log scans with Auto
    recovery on.
- **Faster Auto recovery (AI) and Find dirt (shot)**:
  - Added pure IEEE-754 FP32 double-buffered CUDA convolution kernels
    (`nn_conv_cuda_m32`, `nn_conv_cuda_m64`, `nn_conv_cuda_m128`) and Apple
    Silicon Metal `simdgroup_float8x8` matrix kernels (`nn_conv_matrix`,
    `nn_conv_matrix_m32` for `co <= 32` layers) with zero external library
    dependencies.
  - Moved Auto recovery pre-processing and 13-channel crop extraction onto the
    GPU, skipped unused enlargement outputs on neighbouring frames, replaced
    full-frame label scans with O(active) counting-sort sparse mask scatter,
    batched whole-frame dirt-detection filter inference, and added persistent
    worker thread pools, mathematically exact fused smoothing in the neighbour
    test, and reusable scratch buffers.
  - On 48 frames of 2K Cineon log footage in DaVinci Resolve Studio (NVIDIA
    RTX 4500 Ada, CUDA), whole-shot **Calculate recovery** dropped from 53 s to
    10.1 s (5.2× faster) and stacked Spanish **Find dirt (shot)** dropped from
    54.0 s to 14.9 s (3.6× faster), with identical output across backends.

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
