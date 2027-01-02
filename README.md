# Advanced Dirt Removal

[![Version](https://img.shields.io/badge/version-2.3.2-blue?style=flat-square)](https://github.com/fabiocolor/Advanced-Dirt-Removal/releases)
[![Code licence](https://img.shields.io/badge/code-MIT-green?style=flat-square)](LICENSE)
[![Weights licence](https://img.shields.io/badge/model%20weights-CC%20BY--NC%204.0-orange?style=flat-square)](WEIGHTS_LICENSE)
[![Platform](https://img.shields.io/badge/platform-macOS%20%7C%20Windows%20%7C%20Linux-lightgrey?style=flat-square)](#install)

Free, open-source OFX plugin that removes dust and dirt from film scans, for
DaVinci Resolve, Nuke and other OFX hosts. Built for archives, educators and
small restoration projects.

![Advanced Dirt Removal showcase](assets/documentation/demo-2.3.gif)

[Full-quality MP4 (1080p60, 39 s)](assets/documentation/demo-2.3.mp4). The
pictures are real engine output; the Resolve control panels and the terminal are
redrawn so they stay readable.

It looks for dirt, dust and sparkle that appear in a single frame and fills
those spots from the neighbouring frames with motion compensation. It masks
damage using real picture from adjacent frames rather than inventing detail, so
damage that stays in place across several frames (like a long scratch or a hair
in the gate) is left alone.

Runs on the GPU (Apple Metal, NVIDIA CUDA, and OpenCL for AMD, Intel and
NVIDIA) with a CPU fallback. Every backend produces the same result, so renders
match across machines.

## What's in it

One effect does everything:

- **Input encoding:** Video, or Cineon log for film scans. Cineon is cleaned in
  linear, and pixels it doesn't touch keep their exact log values.
- **Paint in the viewer (Resolve):** paint where you want the original back,
  or where you want dust removed, directly in the effect's viewer. Other hosts
  use the Mask input.
- **Detail guard (high frequency):** fast, opt-in GPU protection that checks
  repaired spots against neighbouring frames and puts back real moving detail
  (grain, edges, highlights) live during playback with no pre-calculation.
- **Auto recovery (AI) & Dirt check:** a built-in recovery model gives back repaired
  spots that look like real picture detail, while **Dirt check** keeps the
  repair on one-frame dirt (blobs, hairs, fibres, specks). You can paint on top
  of its matte to add or remove areas.
- **Spanish dirt removal & Find dirt:** manual frame-by-frame dust cleaning,
  plus **Find dirt** to propose editable soft-edged brushes for one frame or the
  whole shot in Resolve.
- **Repeated frames:** clean 16 or 18 fps film on a 24 fps timeline (or optical
  holds) in one pass with byte-identical copies.
- **Additional source:** paint a clip that was cleaned elsewhere back to its
  original.
- **Views:** Restored, Red difference (every repair in red on a grey picture),
  True difference, Auto recovery matte, and **High frequency** for inspecting
  fine detail and residual dirt.
- **Command-line tool (`adr`):** standalone headless binary for macOS, Windows
  and Linux with full plugin parity.

## What it does

Clips from 35mm trailer scans at 2K. Each links to the full-quality MP4.

**Cleanup.** The dust and specks go; the picture and its grain stay.

![Cleanup: source and restored](assets/documentation/cleanup.gif)

[Full-quality video](https://github.com/user-attachments/assets/f63015f2-2e2f-429e-8a57-5d5ce77a3ae5)

**Difference view.** Every repair in red.

![Difference view](assets/documentation/difference.gif)

[MP4, 7 s](assets/documentation/difference.mp4)

**Spanish dirt removal.** Manual frame-by-frame dust cleaning, only where you
mask.

![Spanish dirt removal](assets/documentation/spanish-dirt-removal.gif)

[MP4, 10 s](assets/documentation/spanish-dirt-removal.mp4)

**Auto recovery.** Off and on. Moving highlights are given back; the dirt stays
repaired.

![Auto recovery off and on](assets/documentation/auto-recovery.gif)

[MP4, 10.5 s](assets/documentation/auto-recovery.mp4)

Sources: [SOURCES.md](assets/documentation/SOURCES.md).

> **What's new in 2.3.** **Detail guard (high frequency)** is a new option in
> **Cleaning** that puts back real moving detail the cleaning removed, live on
> the GPU with no calculation step. The Inspector is simpler, with four everyday
> **Cleaning** controls and the expert options in **Advanced cleaning**.
> Playback of a 2K Cineon log scan in DaVinci Resolve holds 24 fps on CUDA,
> with Auto recovery on. **Calculate recovery** is up to 5 times faster and
> **Find dirt (shot)** up to 3.6 times faster, with the same output. 2.3.1 adds
> the High frequency view to the `adr` command-line tool and fixes `adr` when it
> is started from the `PATH`. 2.3.2 fixes a crash and wrong pixels on AMD Radeon
> RX 400 and RX 500 cards.
> [Changelog](CHANGELOG.md) · [What was tested](docs/TESTED.md)

## Install

The installers are unsigned. I don't pay for an Apple Developer ID or a Windows
code-signing certificate, so the first time you'll get a warning. This is
how to get past it. Full details, manual installation and uninstalling are in
[docs/INSTALL.md](docs/INSTALL.md).

**macOS.** Download `AdvancedDirtRemoval-<version>-macos.zip` from the
[releases page](https://github.com/fabiocolor/Advanced-Dirt-Removal/releases),
unzip it and open the `.pkg`. macOS will block it the first time:

- macOS 15 and later: System Settings → Privacy & Security → **Open Anyway**.
- macOS 14 and earlier: right-click the `.pkg` → **Open** → **Open**.

Or remove the quarantine flag in Terminal and open it normally:

```sh
xattr -dr com.apple.quarantine ~/Downloads/AdvancedDirtRemoval-<version>.pkg
```

**Windows.** Download `AdvancedDirtRemoval-Setup-<version>.exe` (or the
`-win64.zip` and extract it) and run it. When SmartScreen says "Windows
protected your PC", click **More info** → **Run anyway**. It needs
administrator rights for the shared OFX folder.

Or with winget: `winget install FabioColor.AdvancedDirtRemoval`.

**Linux.**

```sh
tar -xzf AdvancedDirtRemoval-<version>-linux-x86_64.tar.gz
cd AdvancedDirtRemoval-<version>-linux-x86_64
sudo ./install.sh
```

Restart your host afterwards. The plugin goes in the standard OFX folder:
`/Library/OFX/Plugins` (macOS), `C:\Program Files\Common Files\OFX\Plugins`
(Windows) or `/usr/OFX/Plugins` (Linux).

## Quick start

1. Add **Advanced Dirt Removal** (group **FabioColor**) to the complete,
   unedited shot:
   - **DaVinci Resolve:** Fusion page → Add Tool → OpenFX → FabioColor, or
     drag it from the OpenFX library on the Color or Edit page.
   - **Nuke:** Tab → "Advanced Dirt Removal".
2. Set **Input encoding** to *Cineon log* for Cineon scans. Leave *Video*
   otherwise.
3. Check what it did with **View: Red difference**.
4. Where it repaired real detail, press **Calculate recovery** for auto
   recovery, and/or paint the original back. In Resolve, turn on the viewer's
   Open FX Overlay and paint in the viewer; in other hosts, connect a paint or
   mask tool to the **Mask** input.

The [user guide](docs/USER_GUIDE.md) goes through every control, the recovery
workflow and the views.

![Advanced Dirt Removal 2.0 in Resolve's Fusion page on macOS](assets/documentation/macos-resolve-2.0-restored.png)

DaVinci Resolve Studio 21.1 on macOS (Fusion page), showing the restored output
on the left and the plugin controls on the right
([Red difference view](assets/documentation/macos-resolve-2.0-red-difference.png)).

| Control group | Controls |
| --- | --- |
| Top | Input encoding, View |
| Cleaning | Sensitivity, Motion guard, Detail guard (high frequency), Analyse |
| Auto recovery (AI) | Method (Mode in other hosts), Auto recovery (AI), Dirt check, Confidence, Calculate recovery, Calculation, Matte folder |
| Paint (Resolve) | Method (Recovery / Spanish dirt removal), Paint in viewer, Show strokes, Tool, Brush, Size, Softness, Undo paint, Redo paint, Strokes, Dirt brushes, Brush options, Source setup |
| Advanced cleaning | Remove dark spots, Remove light spots, Repair amount, Blend repairs, Blend amount, Extra sensitivity, Analysis detail, Limit spot size, Largest spot, Shot changes, Shot-change guard, Flash guard, Extended-range input, Cleaning defaults (Resolve) |
| Repeated frames | Repeated frames (Off / Every N frames / Detect), Copies per frame, First new frame, Copy tolerance |
| View options | Difference threshold, Red difference intensity, Red highlight opacity, Grayscale background, Difference gain, High frequency sigma, High frequency gain |

### Held frames and optical effects

When a speck repeats with a held picture, ADR can mistake it for a real
detail. **Repeated frames** groups the copies before tracking and cleaning,
then puts the same cleaned picture on every frame of the hold. Shot length
and timing stay unchanged.

- For a steady hold, choose **Every N frames** and set **Copies per frame**
  to the total length of the hold, including the first frame (2–8).
  Leave **First new frame** at 0 unless the shot starts partway through a
  hold. If one partial frame precedes the first complete group, set it to 1.
- For changing holds (such as 2, 3, then 4 frames), choose **Detect**.
  Start with **Copy tolerance** at 0 for automatic detection. Check slow
  motion and dissolves before raising it. Too high a value can freeze motion.

Use this on whole-picture holds. If only one layer is held, apply ADR to
that layer before compositing when possible. Dirt that persists across
different pictures may still need a manual repair.

## Command line

`adr` runs the same cleaning without an OFX host, for scripts, render farms
and agents. It reads DPX and OpenEXR sequences, takes every plugin control by
name, supports auto recovery and manual masks (including Spanish dirt removal
from boxes drawn per frame), writes to a separate folder and reports what it
did as JSON. Its frames are identical to the plugin's.

```sh
adr clean -i /scans/reel1 -o /out/reel1 --frames 1001-1100 \
    --encoding cineon_log --sensitivity 0.85 --auto-recovery on --json run.json
adr clean -i /scans/reel1 -o /out/reel1 --frames 1004-1006 \
    --mask-mode spanish --boxes boxes.json
```

Each release has a download of the tool for macOS, Windows and Linux, and it
is built with the plugin (`build/cli/adr`). See [docs/CLI.md](docs/CLI.md)
for every option, the JSON summary and the exit codes. Agents can start with
`adr guide` (how to work with the tool) and `adr controls` (every control and
option as JSON).

## Limits

- Very fast motion can look like dirt. Raise **Motion guard**, use auto
  recovery and paint back what is left. Always review moving shots.
- Damage that stays for more than a frame or two isn't touched.
- Interlaced material isn't supported. Deinterlace first.
- OpenFX plugins load in both DaVinci Resolve Free and Studio; release testing
  is on DaVinci Resolve Studio 21 and Nuke 17 across macOS, Windows, and Linux
  (reports from Resolve Free and other OFX hosts are welcome). Intel Macs are
  untested; Premiere Pro and After Effects aren't supported since they don't
  load OFX plugins.
- This native OFX plugin and the `adr` command-line tool supersede the older
  2025 DaVinci Resolve / Fusion macro.

The plugin keeps a diagnostic log (backend, device, timing, errors). Its
location is in the [user guide](docs/USER_GUIDE.md#diagnostics-speed-and-limits).
Please attach it when you report a problem.

## Build from source

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DADR_WITH_OPENCL=ON
cmake --build build --config Release --parallel
python3 tools/check_release.py build
```

Options for CUDA, OpenCL and the CPU fallback are in [docs/BUILD.md](docs/BUILD.md).
There is no CI service. Releases are built and checked locally.

## Other free film restoration tools

See all five [free film restoration tools](https://fabiocolor.github.io/experimental-film-restoration-ml/tools/) for how these fit together on a scan (gate weave, flicker, single-frame dust and faded colour).

## Support

ADR is free and open source. Developing it is not free, though: inference, AI subscriptions and compute all cost money. If it is useful to you, you can support the work on [Ko-fi](https://ko-fi.com/fabiocolor) or [PayPal](https://paypal.me/fabiocolor). Any help is welcome, and thank you. Contributions, bug reports and test footage are welcome too.

- Issues: [GitHub Issues](https://github.com/fabiocolor/Advanced-Dirt-Removal/issues)
- Discussions: [GitHub Discussions](https://github.com/fabiocolor/Advanced-Dirt-Removal/discussions)

Results from hosts, systems and GPUs I haven't tested are very welcome.

## Licence

The code and the model weights have different licences.

- **Source code:** MIT. See [LICENSE](LICENSE).
- **Model weights** (`recovery-model.bin` and `figue-model.bin`, installed
  inside the plugin and command-line tool archives): CC BY-NC 4.0, for
  non-commercial use only. See [WEIGHTS_LICENSE](WEIGHTS_LICENSE). The weights
  are versioned per release and each release also attaches the auto-recovery
  weights as a separate file.
- **OpenFX headers** in `ofx/vendor/openfx`: BSD 3-Clause, see
  [ofx/vendor/openfx/LICENSE.md](ofx/vendor/openfx/LICENSE.md).

For commercial use of the weights, contact me through
[github.com/fabiocolor](https://github.com/fabiocolor).
You can reach me through [GitHub](https://github.com/fabiocolor) or the
[Discussions](https://github.com/fabiocolor/Advanced-Dirt-Removal/discussions) page.

<div align="center">
  <sub>Film restoration tools for archives, educators and preservation projects</sub>
</div>
