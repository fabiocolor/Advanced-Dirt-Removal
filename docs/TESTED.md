# What has been tested

**Tested** means the plugin ran on that combination and its output was compared
with the expected result: byte for byte, or, for the views, recovery and Cineon
modes, pixel for pixel with an independent computation of what they must
produce. **Built** means it compiles for that target but has not been run there.
Anything not listed has not been tried. Please report results from other hosts,
systems and GPUs in [GitHub Issues](https://github.com/fabiocolor/Advanced-Dirt-Removal/issues),
with the diagnostic log.

## Version 2.3.2

December 2026. 2.3.2 fixes two faults on older AMD Radeon cards (Radeon RX 400
and RX 500, GCN 4). The cleaning, the controls and the model weights are the
same as 2.3.1, and so is the output, so the 2.3.1 results below still apply.

### Radeon RX 580

Windows 10, driver 31.0.12027.9001, OpenCL, with the engine and plugin code of
the release. The machine was also doing other work.

| Check | Result |
| --- | --- |
| Start of OpenCL and compilation of every kernel | Passed. 2.3.0 and 2.3.1 crash here |
| 58 engine cases against the reference hashes, six at a time | 58 of 58 |
| Two engine cases rendered again and again by three processes at once | 0 of 120 renders wrong. Without the fix, 14 of 120 were wrong |
| OFX contract test on OpenCL, alone and with three at once (twice) | Passed, 7 of 7 runs |
| Packaged `adr` with the default settings, Auto recovery with Detail guard, Spanish dirt removal with Find dirt, and the High frequency view, on 24 frames of 640x360 | Identical to the CPU |
| Packaged `adr`, four at once, 384 frames of 640x360 | Identical to the CPU |
| Speed on a 2K frame | 80.5 ms, against 64.7 ms without the fix. No measurable difference with three jobs at once |

The wrong pixels were only seen while other work used the GPU, on small frames.
None were seen on 2K frames, or with one job at a time, also without the fix.

Other AMD GPUs do not need either change and keep their speed: a Radeon Pro
W5500 (Windows) and a Radeon 680M (Linux) pass the engine cases on OpenCL.

Not tested yet: DaVinci Resolve on an AMD card with 2.3.2. Resolve did not start
on the RX 580 machine, before it loads any plugin. The OFX contract test above
runs the same plugin code outside Resolve.

### Release packages (2.3.2)

Built from commit `bfc0718` on 21 December 2026, with the same model weights as
2.2.0 to 2.3.1 (`f1e0b7a6…` and `a9ff7c3d…`). The hashes are in
[`release/2.3.2.json`](../release/2.3.2.json).

| Package | Built on | Checks | Result |
| --- | --- | --- | --- |
| macOS `.pkg` and `adr-cli-2.3.2-macos-universal.tar.gz` | macOS 27.2, Apple M5 Pro | `tools/check_release.py build --backends metal,opencl,cpu` (58 engine cases + OFX contract on each); `ctest` 6/6 | Passed |
| Windows `.exe` installer and `adr-cli-2.3.2-win64.zip` | Windows 11, NVIDIA RTX 4500 Ada, MSVC 2022, CUDA 13.1, Inno Setup 6 | `tools/check_release.py build --backends cuda,opencl,cpu` (58 engine cases + OFX contract on each); `ctest` 5/5 | Passed |
| Linux portable `.tar.gz` and `adr-cli-2.3.2-linux-x86_64.tar.gz` | `manylinux_2_28` container with CUDA 13 and OpenCL | `tools/check_release.py build` on the same commit with OpenCL (AMD Radeon 680M) and CPU (58 engine cases + OFX contract on each); every packed file readable by all users | Passed |

Each package was opened and checked for the version and both model hashes. The
`adr` tools of 2.3.2 and 2.3.1 gave identical frames with four settings (default,
Auto recovery with Detail guard, Spanish dirt removal with Find dirt, High
frequency view) on Metal, CUDA (both 24 frames of 1280x720) and OpenCL on the
Radeon 680M (24 frames of 640x360).

### In DaVinci Resolve (2.3.2)

macOS 27.2, Apple M5 Pro, Resolve Studio 21.2.2, Metal. The package was
installed over 2.3.1 and used in a Fusion composition on a 24-frame 1280x720
10-bit DPX test clip with 240 one-frame dirt specks.

| Check | Result |
| --- | --- |
| Plugin switched off | Identical to the source clip |
| Default settings, Detail guard, Auto recovery | 240 of 240 specks removed. Every pixel identical to the packaged `adr` tool |

Not tested with 2.3.2: Resolve on Windows with CUDA and on Linux, the Linux
packages on an NVIDIA GPU, the Inspector buttons, painting in the viewer, and
Nuke. That code has not changed since 2.3.1.

## Version 2.3.1

December 2026. The cleaning, the controls and the model weights are the same as
2.3.0, so the 2.3.0 results below still apply. 2.3.1 changes the `adr`
command-line tool: it gains the High frequency view, which the plugin and the
tool now compute with the same code, and it finds its models when it is started
from the `PATH`.

### Release packages (2.3.1)

Built from commit `dbdfbda` on 21 December 2026 (the Linux plugin archive from
`532dc56`, see below), with the same model weights as
2.2.0 and 2.3.0 (`f1e0b7a6…` and `a9ff7c3d…`). The hashes are in
[`release/2.3.1.json`](../release/2.3.1.json).

| Package | Built on | Checks | Result |
| --- | --- | --- | --- |
| macOS `.pkg` and `adr-cli-2.3.1-macos-universal.tar.gz` | macOS 27.2, Apple M5 Pro, Apple clang 21 | `tools/check_release.py build --backends metal,opencl,cpu` (58 engine cases + OFX contract on each); `ctest` 6/6; package contents, universal `arm64`/`x86_64` binaries, version and both model hashes; packaged `adr` started from the `PATH` and through a link finds both models; 8-frame Metal clean with Auto recovery and Detail guard; `adr clean --view high_frequency` and `adr high-frequency` | Passed |
| Windows `.exe` installer and `adr-cli-2.3.1-win64.zip` | Windows 11, NVIDIA RTX 4500 Ada, MSVC 2022, CUDA 13.1, Inno Setup 6 | `tools/check_release.py build --backends cuda,opencl,cpu` (58 engine cases + OFX contract on each); `ctest` 5/5; bundle contents, CUDA kernels for `sm_75` to `sm_120`, version and both model hashes; packaged `adr` started from the `PATH` in PowerShell and Command Prompt finds both models; 8-frame CUDA clean with Auto recovery and Detail guard; `adr clean --view high_frequency` and `adr high-frequency` | Passed |
| Linux portable `.tar.gz` and `adr-cli-2.3.1-linux-x86_64.tar.gz` | `manylinux_2_28` container with CUDA 13 and OpenCL | `tools/check_release.py build --backends opencl,cpu` on the same commit (AMD Radeon 680M; 58 engine cases + OFX contract on each); `ctest` 6/6; archive contents, version, both model hashes, every packed file readable by all users, no missing libraries, glibc 2.27 symbols at most; the plugin records its source revision; on Ubuntu 24.04 with an NVIDIA RTX 3090, packaged `adr` started from the `PATH` and through a link finds both models; 8-frame 2K CUDA clean of a DPX film scan with Auto recovery and Detail guard; `adr clean --view high_frequency` and `adr high-frequency` | Passed |

The packaged 2.3.1 and 2.3.0 `adr` tools were run on the same frames on each
system (Metal on macOS, CUDA on Windows and Linux) with four settings: default,
Auto recovery with Detail guard, Spanish dirt removal with Find dirt, and the
Red difference view. The output frames were byte-identical in all twelve
comparisons.

The Linux plugin archive was built three times. The first build came from a
source folder whose files only their owner could read, and the archive kept
those permissions: after `sudo ./install.sh` Resolve could not read the model
files and an Auto recovery render failed. The second build had the right
permissions and passed in Resolve, but `install.sh` still copied the files with
the permissions of the shell it was started from, so an install from a shell
with a restrictive `umask` would have had the same fault. The third build is the
one released, and the one checked above and in Resolve below. It comes from
commit `532dc56`, which differs from `dbdfbda` only in the Linux package and
install scripts, the release tools and the documents:

- `installers/linux/install.sh` installs files that every user can read,
  whatever `umask` it is started with. Checked as root in a container under
  `umask 077`, and with `sudo` on Ubuntu 24.04 on files unpacked under
  `umask 077`.
- `installers/linux/build_tarball.sh` sets the permissions in the archive itself.
- `tools/stage_release.py` refuses a Linux plugin archive with a file that not
  every user can read.

No plugin, engine or tool source changed between the two commits, and the Linux
`adr` archive came out byte-identical in all three builds.

### Installed packages in DaVinci Resolve (2.3.1)

21 December 2026. Each package was installed with its own installer over 2.3.0
and run in Resolve on the same 24-frame 1280×720 10-bit DPX test clip with 240
one-frame dirt specks as for 2.3.0. Each Resolve render was compared with the
packaged `adr` 2.3.1 tool on the same machine.

| System | Resolve | Backend |
| --- | --- | --- |
| macOS 27.2, Apple M5 Pro | Studio 21.2.2 | Metal |
| Windows 11, NVIDIA RTX 4500 Ada | Studio 21.2.2 | CUDA |
| Ubuntu 24.04, NVIDIA RTX 3090 | Studio 21.2.0 | CUDA |

The results were the same on all three systems unless noted.

| Check | Result |
| --- | --- |
| Install | The installer completed and Resolve loaded 2.3.1 from the installed bundle, with both model files, and logged the source revision of the build. On Windows the uninstall entry shows 2.3.1. On Linux the archive was unpacked and installed from a shell with `umask 077`, and every installed file can be read by an ordinary user |
| Plugin switched off | Identical to the source clip |
| Default settings | 240 of 240 specks removed. 24 of 22.1 million pixels differ from `adr`, by one 10-bit code |
| Detail guard on | 239 of 240 specks removed. 26 pixels differ from `adr`, by one code |
| Red difference view | 1,495 pixels differ from `adr`, by one code |
| High frequency view, default (sigma 6, gain 4) | 1,837 pixels differ from `adr clean --view high_frequency`, by one code |
| High frequency view, sigma 2.5 and gain 8 (gain 9 on Windows) | 1,984 pixels differ (1,940 on Windows), all by one code except one pixel by three codes |
| Auto recovery | 21 pixels differ from `adr`, by one code. **Calculate recovery** completed from the Inspector on Windows and Linux with the bundled model (24 frames in about 2 s), and by script on macOS (8 s). On macOS and Windows the saved mattes are byte-identical to the ones calculated during a render. On Linux they differ slightly, see below |
| Find dirt (shot) | 274 brushes on macOS and Linux, the same as `adr`. On Linux the button was pressed in the Inspector. Not pressed in Resolve on Windows |
| Logs | No plugin errors or warnings and no crash |

The numbers for the renders that 2.3.0 also has are the same as in the 2.3.0
check. The one-code differences have the same cause: Resolve's float picture
differs from the 10-bit file by one float step on a few percent of the samples.
The pixel that differs by three codes in the High frequency view is one sample
where that moved a repair by a third of a code, and the gain multiplies it.

In float the plugin and the tool agree exactly. On Linux, `adr` given Resolve's
own float picture matches the plugin bit for bit in float OpenEXR for every
render in the table, including both High frequency settings. On Windows,
`adr high-frequency` run on Resolve's cleaned float frames matches Resolve's
High frequency renders bit for bit at both settings.

On Linux the mattes that **Calculate recovery** saves from the Inspector differ
slightly from the ones calculated during a render: 2,305 of 272,813 matte
pixels, about half of them by one step of 255, and none across the default
**Confidence**. The mattes calculated during a render match `adr` exactly, on
the Edit page and in a Fusion composition, and the button gives the same mattes
every time. On macOS and Windows the two sets are byte-identical. The recovery
code is the same as in 2.3.0. The Linux system runs Resolve 21.2.0 and the
others 21.2.2. The cause is not known. `adr` given the clip at half-float or
16-bit precision differs far more than this, and given changes of one float
step far less.

The failed frame request that 2.3.0 logged once on Windows did not happen again.
Not tested with the installed 2.3.1 packages: Nuke, the plugin on a Color page
node, painting in the viewer, **Dirt check**, **Find dirt (frame)**, and
**Find dirt (shot)** in Resolve on Windows.

## Version 2.3.0

December 2026. Checked across macOS (Apple M5 Pro), Windows 11 (NVIDIA RTX 4500
Ada and NVIDIA RTX 5090), and Linux x86-64 (AMD Radeon 680M). Every backend
matches all 58 reference engine hashes byte for byte and passes the OFX contract
test and unit tests.

| System | Checks | Result |
| --- | --- | --- |
| macOS 27, Apple M5 Pro | `tools/check_release.py build --backends metal,opencl,cpu` (58 engine cases + OFX contract on Metal, OpenCL and CPU); `ctest` 4/4 (including `adr_host_metal_transport`); 3-way **Detail guard** parity (Metal == OpenCL == CPU) on 2K 35mm film footage; 14-case Metal plugin-vs-CLI parity (`cli/tests/parity.py`, including Cineon log, views, Spanish/Recovery boxes, mask sequence and Auto recovery); 10-frame 2K Cineon log Auto recovery and Find dirt CLI checks | Passed (`build: passed`, `14/14` plugin parity, `10/10` exact DPX SHA-256 matching CUDA) |
| Windows 11, NVIDIA RTX 4500 Ada & RTX 5090 | Multi-arch CUDA (`sm_75`–`sm_120`), OpenCL and CPU: 58 engine cases + OFX contract on CUDA, OpenCL and CPU; `ctest` 4/4 (including `adr_host_gpu_transport`); 10-frame and 48-frame 2K Cineon log Auto recovery, Dirt check and Find dirt CLI checks (`10/10` and `48/48` bit-exact DPX SHA-256); live DaVinci Resolve Studio 21.2.2 Color-page 2-node reel workflow (48 frames, 2072×1584 Cineon log) | Passed (`build: passed`, `10/10` and `48/48` exact DPX SHA-256 across RTX 4500 Ada & RTX 5090) |
| Linux x86-64, AMD Radeon 680M | `tools/check_release.py build --backends opencl` and `--backends cpu` (58 engine cases + OFX contract on OpenCL and CPU); `ctest` 4/4; `ofx/tests/repeated_frames.py` through built OFX plugin on OpenCL (`passed: true`, all one-pass frames byte-identical to two-pass); `tests/test_release_tools.py` (4/4 OK) | Passed |

### Live DaVinci Resolve Studio 21.2.2 reel workflow (Windows 11, NVIDIA RTX 4500 Ada, CUDA)

48-frame 2072×1584 10-bit Cineon log 35mm film scan on a 24 fps timeline, two
serial Color-page nodes (Node 01: Recovery + Auto recovery; Node 02: Spanish
dirt removal + Find dirt):

| Step | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| Node 01 **Calculate recovery** (48 frames, cold) | 53 s (1.11 s/f) | 10.1 s (0.22 s/f) | 5.2× |
| Node 02 stacked Spanish **Find dirt (shot)** (48 frames) | 54.0 s (1.13 s/f) | 14.9 s (0.31 s/f) | 3.6× |
| Node 01 playback with **Auto recovery** on (zero-copy GPU finishing) | 24 fps (35.9 ms/f) | 24 fps (25.4 ms/f median) | Real-time |
| Node 02 untouched Spanish frames (zero-copy GPU passthrough) | ~35 ms/f | ~1.3 ms/f | ~25× |

### Multi-machine 2K Cineon log CLI timings (10 frames, 2072×1584, 10-bit DPX)

All runs verified `10/10` byte-identical output DPX SHA-256 and `29/29`
identical Find dirt brush proposals across RTX 4500 Ada, RTX 5090 and Apple M5
Pro:

| Hardware / backend | Auto recovery | Find dirt (Spanish) | Auto recovery + Dirt check |
| --- | ---: | ---: | ---: |
| NVIDIA RTX 4500 Ada (CUDA) | 2.12 s (4.73 fps) | 4.90 s (2.04 fps) | 4.39 s (2.28 fps) |
| NVIDIA RTX 5090 (CUDA) | 1.44 s (6.96 fps) | 2.73 s (3.66 fps) | 2.59 s (3.87 fps) |
| Apple M5 Pro (Metal) | 4.92 s (2.03 fps) | 11.04 s (0.91 fps) | 14.71 s (0.68 fps) |

### Release packages (2.3.0)

Built from commit `e09f370` on 20 and 21 December 2026, with the same model
weights as 2.2.0 (`f1e0b7a6…` and `a9ff7c3d…`). The hashes are in
[`release/2.3.0.json`](../release/2.3.0.json).

| Package | Built on | Checks | Result |
| --- | --- | --- | --- |
| macOS `.pkg` and `adr-cli-2.3.0-macos-universal.tar.gz` | macOS 27.2, Apple M5 Pro, Xcode 27.3 | `tools/check_release.py build --backends metal,opencl,cpu`; `ctest` 4/4; package contents, universal `arm64`/`x86_64` binaries, version and both model hashes; `adr version`; 8-frame Metal clean with Detail guard on | Passed. Installed and run in Resolve, see below. Not run in Nuke |
| Windows `.exe` installer and `adr-cli-2.3.0-win64.zip` | Windows 11, NVIDIA RTX 4500 Ada, MSVC 2022, CUDA 13.1, Inno Setup 6.7.3 | `tools/check_release.py build --backends cuda,opencl,cpu`; `ctest` 4/4; OFX contract test on the packaged build on CUDA, OpenCL and CPU; bundle contents, version and both model hashes; `adr version`; 8-frame CUDA clean | Passed. Installed and run in Resolve, see below. Not run in Nuke |
| Linux portable `.tar.gz` and `adr-cli-2.3.0-linux-x86_64.tar.gz` | `manylinux_2_28` container with CUDA 13 and OpenCL | `tools/check_release.py build --backends opencl,cpu` on the same source (AMD Radeon 680M); archive contents, version and both model hashes; `adr version`; 8-frame OpenCL clean of a DPX film scan with Detail guard on and off | Passed. Installed and run in Resolve on CUDA, see below. Not run in Nuke |

### Installed packages in DaVinci Resolve (2.3.0)

21 December 2026. Each package was installed with its own installer over the
version already on the machine and run in Resolve on a 24-frame 1280×720
10-bit DPX test clip with 240 one-frame dirt specks. Each Resolve render was
compared with the packaged `adr` tool on the same machine.

| System | Resolve | Backend | Upgraded from |
| --- | --- | --- | --- |
| macOS 27.2, Apple M5 Pro | Studio 21.2.2 | Metal | 2.1.1 |
| Windows 11, NVIDIA RTX 4500 Ada | Studio 21.2.2 | CUDA | 2.1.1 |
| Ubuntu 24.04, NVIDIA RTX 3090 | Studio 21.2.0 | CUDA | 2.0.0 |

The results were the same on all three systems unless noted.

| Check | Result |
| --- | --- |
| Install | The installer completed and Resolve loaded 2.3.0 from the installed bundle, with both model files. On Windows the uninstall entry shows 2.3.0 |
| Plugin switched off | Identical to the source clip |
| Default settings | 240 of 240 specks removed. 24 of 22.1 million pixels differ from `adr`, by one 10-bit code |
| Detail guard on | 239 of 240 specks removed. 26 pixels differ from `adr`, by one code. Detail guard changes 43,981 pixels in Resolve and in `adr` |
| Red difference view | 1,495 pixels differ from `adr`, by one code |
| Auto recovery | 21 pixels differ from `adr`, by one code. **Calculate recovery** completed from the Inspector with the bundled model (24 frames in about 2 s on CUDA, 8 s on Metal) |
| Find dirt (shot) | 274 brushes on macOS and Linux, the same as `adr`. Not pressed in Resolve on Windows |
| Logs | No plugin errors and no crash in normal use. See the two notes below |

The one-code differences come from how Resolve converts the 10-bit file to
float: its picture differs from the file by one float step on a few percent of
the samples, so some repaired values round the other way. On Linux, `adr` given
Resolve's own float picture matches the plugin bit for bit in float OpenEXR for
the default, Detail guard, Red difference and Auto recovery renders.

- Pressing **Calculate recovery** by script on the plugin inside a Fusion
  composition froze Resolve on Windows and Linux. It worked on macOS. The same
  button pressed in the Edit page Inspector worked on all three. A mouse press on
  the Fusion page was not tested.
- On Windows the plugin logged one failed frame request while Fusion reported
  25 frames for the 24-frame clip. The next render used the correct range and
  matched `adr`.

The plugin was applied as a clip effect on the Edit page and in the clip's
Fusion composition. Not tested in this check: the plugin on a Color page node,
painting in the viewer, **Find dirt (frame)**, the **Dirt check** button and
Nuke.

## Version 2.2.0

December 2026. Built from commit `b1d625d` across macOS (universal
`arm64`/`x86_64`), Windows (MSVC 2022 + CUDA + OpenCL, Inno Setup 6) and Linux
(`manylinux_2_28` glibc 2.28 container with CUDA + OpenCL), bundling the 2.2.0
auto-recovery weights (`f1e0b7a6…`) and dirt-detection weights (`a9ff7c3d…`)
in both the OFX plugin packages and the matching `adr` command-line archives.

| System | Checks | Result |
| --- | --- | --- |
| macOS 27, Apple M5 Pro | Universal `arm64`/`x86_64` `.pkg` and `adr-cli-2.2.0-macos-universal.tar.gz`; `tools/check_release.py build --backends metal,opencl,cpu` (58 engine cases + OFX contract on Metal, OpenCL and CPU) | Passed (`build: passed`). Not run in Resolve on macOS |
| Windows 11, NVIDIA RTX GPU | MSVC 2022 + CUDA + OpenCL `.exe` installer and `adr-cli-2.2.0-win64.zip`; `tools/check_release.py build --backends cuda,opencl,cpu` (58 engine cases + OFX contract on CUDA, OpenCL and CPU) | Passed (`build: passed`). Not run in Resolve on Windows |
| Linux (`manylinux_2_28` glibc 2.28 + Ubuntu 24.04, NVIDIA RTX 3090) | Portable `.tar.gz` and `adr-cli-2.2.0-linux-x86_64.tar.gz`; `tools/check_release.py build --backends cpu` (58 engine cases + OFX contract); live Resolve Studio 21 verification of Auto recovery, Dirt check, Find dirt and Repeated frames; CUDA CLI verification of Auto recovery, Dirt check, Find dirt and Repeated frames (16 fps on 24 fps, 21/21 duplicate pairs byte-identical) | Passed |

The live Resolve test on Linux used the build from `bd89867`. The only plugin
code changed after it is how **Detect** decides which frames are copies; that
change was checked with `adr_cadence_test` and the codec suite below, not again
in Resolve.

### Repeated frames (2.2.0)

Linux x86-64 (Ubuntu 24.04, CPU backend), the built plugin driven by the OFX
parity host (`adr_plugin_parity`) with `ofx/tests/repeated_frames.py`, plus
CUDA CLI verification on 16 fps on 24 fps (`2,1,2,1`) real 35mm Technicolor
footage (`21/21` duplicate pairs byte-identical on `Detect`, vs `8/21` on `Off`).
Synthetic 640×360 film clips: a moving picture with fresh grain on every film
frame and 28 dust specks per film frame, repeated as on a 24 fps timeline.
**Two-pass** cleans the distinct film frames and then repeats the cleaned
frames (the manual workaround); **one-pass** cleans the 24 fps clip with
Repeated frames on. "Dust left" is the share of the dust still present (1 =
untouched); "flicker" is its mean change from one frame to the next.

| Clip | Mode | One-pass = two-pass | Copies identical | Dust left (mean / max) | Frames with over half the dust | Flicker |
| --- | --- | --- | --- | --- | --- | --- |
| 16 fps on 24 (2,1) | Detect | 48/48 byte-identical | yes | 0.12 / 0.21 | 0 | 0.027 |
| 16 fps on 24 | Off | 0/48 | no | 0.70 / 1.00 | 32 | 0.585 |
| 18 fps on 24 (2,1,1) | Detect | 48/48 | yes | 0.13 / 0.24 | 0 | 0.026 |
| 18 fps on 24 | Off | 1/48 | no | 0.56 / 1.00 | 24 | 0.438 |
| 18 fps on 24, copies re-encoded (noise σ 0.0008) | Detect | 48/48 | yes | 0.14 / 0.26 | 0 | 0.041 |
| 18 fps on 24, copies re-encoded | Off | 0/48 | no | 0.56 / 1.00 | 24 | 0.434 |
| 12 fps on 24 | Every 2 frames | 48/48 | yes | 0.12 / 0.24 | 0 | 0.026 |
| 12 fps on 24 | Detect | 48/48 | yes | 0.12 / 0.24 | 0 | 0.026 |
| 12 fps on 24, shot starts on a copy | Every 2 frames, first new frame 1 | 48/48 | yes | 0.11 / 0.19 | 0 | 0.017 |
| 12 fps on 24, shot starts on a copy | Detect | 48/48 | yes | 0.11 / 0.19 | 0 | 0.017 |

`adr_cadence_test` (ctest) checks the groupings: Every N with each phase;
Detect on exact and re-encoded copies of 16, 18, 12 and 8 fps on 24 plus 6×
and 8× optical holds; mixed exact-zero skip frames alongside compressed copies;
no false copies on a shot with a cut and a flash or on a hard cut from a quiet
low-motion shot to a bright moving shot; a still; and an explicit tolerance.
A 47-case real-footage codec stress suite (ProRes 422 HQ and H.264 CRF
18/23/28 across live-action 35mm, Kodachrome, dark indoor scenes, fades to
black, hard cuts, 16/18-on-24 cadences, isolated 4-frame holds, and 3×/6×/8×
optical holds) passed 46/47 with 0 false freeze-frames (the single remaining
case — low-grain 1941 animation `18-on-24` at H.264 CRF 23 — safely fell back
to Off).

## Command-line tool

### Agent interface and plugin-only abilities (unreleased)

January 2027, Linux x86-64, AMD Radeon 680M (OpenCL, Mesa) and CPU, on real
overscanned 720×546 10-bit DPX film frames and the same frames as float OpenEXR.

| Check | Result |
| --- | --- |
| `cli/tests/parity.py`, `adr` against the plugin binary, now with the Spanish factory settings, the picture area, the additional source (restored and red difference) and reused recovery maps | 24/24 cases bit-identical on OpenCL, 24/24 on the CPU |
| Files written by this build and by the released 2.3.2 tool, same commands: 16 groups of controls, masks, views, repeated frames and formats, and 5 with auto recovery, Dirt check and Find dirt using the release's models | 42/42 comparisons byte-identical (21 groups on each backend) |
| `--picture-area`: pixels outside equal the source, pixels inside equal the run without it | 3/3 frames |
| Saved cleaning defaults: written by `adr` and read by the plugin's code, and the reverse | same values |
| `ctest` (with the new `adr_cli_agent_interface`), `tools/check_release.py build --backends opencl,cpu` | passed |

Not run: CUDA, Metal, Windows, macOS, and DaVinci Resolve or Nuke themselves.

### Parity with the plugin (2.2.0)

December 2026, shipped in 2.2.0. The [`adr` command-line tool](CLI.md) was
checked against the plugin built from the same source: for every case below,
the frames were rendered by `adr` and by the plugin binary loaded into a
minimal OFX host (`cli/tests/plugin_parity_host.cpp`, as Nuke or, for the
painted cases, as DaVinci Resolve), and the SHA-256 of every delivered float32
RGB frame was compared. **Every frame of every case is bit-identical**; no
tolerance is needed.

Linux x86-64 (Ubuntu 24.04, 6 CPU threads, CPU backend), with
`cli/tests/parity.py`. Footage, read-only copies of real film scans:

- **DPX**: 20 frames of a 2368×1712 10-bit Cineon (printing density) scan
  written by DaVinci Resolve; cleaned frames 4 to 7 of the shot unless noted.
- **OpenEXR**: 12 frames of the 2368×1712 float film scan used for the 2.0
  host tests.
- **Crop**: a 960×640 crop of 12 of the DPX frames, for auto recovery (the
  network is slow on a CPU).

| Case | Frames | Controls and masks | Result |
| --- | --- | --- | --- |
| DPX defaults | 4 | defaults | identical 4/4 |
| DPX Cineon | 4 | Cineon log, sensitivity 0.9 | identical 4/4 |
| DPX every control | 4 | RGB, light spots off, sensitivity 0.9, extra sensitivity, analysis detail 0.3, spot limit 40, repair 1.5, blend off, motion guard 0.5, shot changes Skip, shot guard 0.5, flash guard | identical 4/4 |
| DPX Cineon dark only | 4 | Cineon, light spots off, motion guard 0.1, shot changes Off, blend 0.8 | identical 4/4 |
| DPX seek | 2 (frames 3 and 16) | Cineon; two separate passes, as after a seek | identical 2/2 |
| DPX clip start | 3 (frames 1–3) | warmup from the first frame of the clip | identical 3/3 |
| DPX Red difference | 2 | threshold 0.2, intensity 12, opacity 0.6, background 0.5 | identical 2/2 |
| DPX True difference | 2 | gain 10 | identical 2/2 |
| DPX Spanish, boxes | 4 | Spanish dirt removal, Cineon; 2 boxes (one soft) on frame 5, a box at 75 % opacity and a brush stroke on frame 6; Resolve painting route | identical 4/4; frames 4 and 7 unchanged |
| DPX Recovery, boxes | 4 | Recovery, Cineon, the same boxes; Resolve painting route | identical 4/4 |
| DPX Spanish, mask sequence | 4 | Spanish dirt removal; soft elliptical PGM masks on frames 5 and 6; Mask input route | identical 4/4; frames 4 and 7 unchanged |
| EXR defaults | 3 | defaults | identical 3/3 |
| EXR every control | 2 | as DPX every control, plus Cineon | identical 2/2 |
| Crop auto recovery | 2 | auto recovery, confidence 0.8 | identical 2/2 (73 and 299 spots scored) |
| Crop auto recovery, Cineon | 2 | auto recovery, Cineon, confidence 0.95 | identical 2/2 |
| Crop auto-recovery matte | 1 | auto recovery, View: Auto recovery matte | identical 1/1 |
| Crop auto recovery + RGBA mask | 2 | auto recovery; an RGBA mask (OpenEXR) with a white area (original back) and a black area (keep the repair over the matte) | identical 2/2 |

Also checked:

- **File round trips**: with the plugin off, a DPX is written back byte for
  byte identical to its source (header, image data and trailing padding). The
  DPX reader gives the same 10-bit codes as OpenImageIO; the OpenEXR reader
  gives the same values as OpenImageIO for uncompressed, RLE, ZIPS, ZIP and PIZ
  files, half and float. A DPX written as float OpenEXR (ZIP) and converted
  back with OpenImageIO gives the original 10-bit codes.
- **Auto recovery at full resolution**: one 2368×1712 Cineon DPX frame with
  auto recovery on the CPU backend: 5878 spots scored in 27.6 minutes (on a
  shared 6-thread CPU). Use a GPU backend for auto recovery.
- **Safety and errors**: writing into the input folder, overwriting existing
  output without `--overwrite`, out-of-range controls, missing input or frames,
  Spanish dirt removal with auto recovery and a missing recovery model are
  refused with the documented exit codes (4, 4, 2, 3, 2, 5) and a JSON error;
  `--dry-run` writes nothing.
- **The plugin is unchanged**: no plugin source changed. The engine gains
  `engine/src/finish.cpp`, a copy of the plugin's finishing code (Cineon
  conversion, masks, recovery matte, views) for the tool; the plugin binary
  does not link it and keeps its own.

The release check (`tools/check_release.py build`: 58 engine cases and the OFX
contract test) passes with the tool in the build on macOS (`metal,opencl,cpu`),
Windows (`cuda,opencl,cpu`) and Linux (`cpu`), and CUDA CLI runs were verified
on Linux (RTX 3090) for Auto recovery, Dirt check, Find dirt and Repeated
frames. Interactive parity tests on macOS and Windows CLI builds remain to be
run.

## Version 2.1.1

December 2026. The cleaning engine and auto-recovery weights are unchanged from
2.1.0: all 58 engine cases give the same hashes on every backend tested below.

The 2.1.1 release builds were tested on these systems:

| System | Checks | Result |
| --- | --- | --- |
| macOS 27, Apple M5 Pro | Universal `arm64`/`x86_64` build, engine and OFX contract on Metal, OpenCL and CPU; `.pkg` payload and signature check; Resolve Studio 21.1.1 auto-recovery Cancel checks | Passed. 58/58 hashes and OFX contract on Metal, OpenCL and CPU; queued/running Cancel and Bypass hint verified in Resolve |
| Windows 11, NVIDIA RTX 3090 / RTX A5000 | MSVC 2022 + CUDA 13 build, engine and OFX contract on CUDA, OpenCL and CPU; Inno Setup installer; Resolve Studio 21.1.2 (RTX A5000) auto-recovery Cancel and 3-node stacked benchmark | Passed. 58/58 hashes and OFX contract on CUDA, OpenCL and CPU; queued/running Cancel and 3-node benchmark verified in Resolve |
| AlmaLinux 8 container (`manylinux_2_28`, glibc 2.28) + Ubuntu 24.04 | Portable Linux release build with CUDA 13 and OpenCL; 58 engine cases and OFX contract on CPU; glibc requirement confirmed `<= 2.27`; paint unit test on Ubuntu 24.04 | Passed |

**Stacked nodes and mid-shot scrubbing**: three stacked Automatic ADR nodes on a
240-frame 1920×1080 ProRes clip in DaVinci Resolve Studio 21.1.2 (Windows 11,
RTX A5000, CUDA). A cold jump to frame 200 dropped from 92.8 s to 5.56 s (16.7×
faster), upstream host fetches on Node 3 dropped from 51.6 s to 2.63 s, stepping
forward dropped from ~785 ms to ~435 ms, and total renders across all three
nodes over the full seek/scrub test dropped from 649 frames to 69 frames, with
slightly lower peak GPU memory (1250 MiB vs 1302 MiB). Bounded 8-frame warmup
was also checked byte for byte against full-shot renders from frame 0 on synthetic
clips and real film footage.

**Auto recovery Cancel**: tested in DaVinci Resolve Studio 21.1.1 (macOS) and
21.1.2 (Windows, 4K at 150% DPI) for queued Cancel with Bypass on, queued hint
after a few seconds, and mid-run Cancel, plus contract tests covering frame
declarations after cancel.

Nuke was not re-run for 2.1.1 (no engine or Nuke-specific code changed; Nuke
evidence carries over from 2.1.0).

## Version 2.1.0

November 2026. The cleaning engine is unchanged: the 58 engine cases give the
same hashes as in 2.0.0 on every backend tested below.

The released installers were tested as built, on these systems:

| System | Checks | Result |
| --- | --- | --- |
| macOS 27, Apple M5 Pro | Engine and OFX contract on Metal, OpenCL and CPU; `.pkg` upgrade on the system disk; Resolve Studio 21.1.1 (Fusion page); Nuke 17.1 | Passed. Resolve 9/9, Nuke 12/12; output and auto-recovery maps identical to the reference |
| Windows 11, NVIDIA RTX 4500 Ada | Engine and OFX contract on CUDA, OpenCL and CPU; installer; Resolve Studio 21.1.2 (Fusion page) | Passed. Resolve 9/9; output and auto-recovery maps identical to macOS. Nuke not run (no licence on this system) |
| Ubuntu 24.04, NVIDIA RTX 3090 | Engine and OFX contract on CUDA, OpenCL and CPU; Resolve Studio 21.0.4 (Fusion page); Nuke 17.1 | Passed. Resolve 9/9, Nuke 12/12; output and auto-recovery maps identical to macOS |
| AlmaLinux 8 container (glibc 2.28) | Release build, engine on CPU, install and uninstall | Passed |

Earlier 2.1.0 builds with the same cleaning engine were also tested on Windows
11 with an NVIDIA RTX A5000 and RTX 3090 (Resolve 21.0.4, 9/9), Windows 10
with an AMD Radeon RX 580 (installer: clean install, upgrade from 2.0.0 and
1.1.3, uninstall) and an NVIDIA Quadro P5000 (falls back to OpenCL and matches
the reference), and the macOS package on a clean disk.

The feature checks are the 2.0.0 ones below: defaults, Red difference, auto
recovery and its matte, Spanish dirt removal, Cineon log, each compared with
the macOS reference on 12 frames of the film scan.

**Viewer painting**, in Resolve Studio 21.1.1 on macOS (Fusion, Color and Edit
pages), Resolve Studio 21.0.4 on Windows (Color and Edit pages), and Resolve
Studio 21.0.4 on Ubuntu 24.04 Linux with the final 2.1.0 release tarball (Color
page Recovery, Spanish dirt removal, Undo paint and Paint-in-viewer toggle; Edit
page Recovery and Spanish dirt removal): round, square and rectangle brushes,
Erase, Select, move and resize, Delete, Undo paint and Redo paint, Previous/Next
stroke, Recovery and Spanish dirt removal, Red and True difference, and
reopening the project (full matrix on macOS/Windows development builds; core
Color/Edit painting checks on the Linux release build). Rendered/captured frames
were verified against the expected stroke output. Strokes were driven
programmatically; a real pen tablet hasn't been tested yet.

**Memory** ([#9](https://github.com/fabiocolor/Advanced-Dirt-Removal/issues/9)):
a 330-frame 2048×1556 ProRes shot with auto recovery in Resolve 21.1.1 on a
24 GB Mac peaked at 10.0 GB with no swap (down from 16 GB with 3.6 GB swap),
with identical rendered frames.

**Painting after an automatic node**: an automatic node followed by a Spanish
node on a 78-frame Color-page shot. Scrubbing and stroke edits reuse cached
frames (~22 ms/frame on macOS, ~16 ms on Linux, ~70 ms on Windows RTX 4500
Ada, down from 280–550 ms) with unchanged output. After an upstream change,
painted frames re-clean and Deliver matches a fresh timeline across all 78
frames (macOS).

## Version 2.0.0

Version 2.0.0, November 2026. Real-footage tests use a 2368×1712 film scan
(float EXR): 56 frames on macOS, a 12-frame excerpt on Windows and Linux,
compared frame by frame with the macOS result.

### macOS: every feature, in DaVinci Resolve and Nuke

Apple M5 Pro, macOS 27, Metal. DaVinci Resolve Studio 21.1 (Fusion page) and
Nuke 17.1, both driven by script with the plugin from this repository.

| Feature | Resolve 21.1, Fusion page | Nuke 17.1 |
| --- | --- | --- |
| Defaults: output identical to the engine | 8 frames, and 2 frames rendered alone after a seek | all 56 frames |
| Every cleaning control away from its default, and the effect bypassed (25 settings) | default and a Sensitivity change | 25/25 settings, all 56 frames identical to the engine's command-line tool with the same values; bypass identical to the source |
| View: Red difference, defaults | exact | exact |
| View: Red difference, all four view options changed | exact | not run |
| View: True difference (gain 10) | exact | exact |
| View: Auto recovery matte | exact | exact |
| Auto recovery: Calculate recovery button | whole shot (56 frames) saved, button returns in 0.3 s, auto recovery switched on | whole shot saved, auto recovery switched on |
| Auto recovery calculated while rendering (no button) | yes | yes |
| Auto recovery result: matte pixels are the source, the rest the repair | exact (confidence 0.8 and 0.95) | exact (0.8) |
| Confidence change does not recalculate | yes | not run |
| Changing a cleaning control recalculates the matte | yes | not run |
| Recovery mask without auto recovery | Mask Paint strokes: exact | alpha-only Rectangle: exact |
| Recovery mask editing the auto matte (white gives back, black keeps the repair) | Mask Paint strokes: exact | not run |
| Spanish dirt removal | Mask Paint strokes: exact | Rectangle: exact |
| Spanish dirt removal with auto recovery on | render error shown | render error shown; renders again once fixed |
| Alpha-only mask | Ellipse: exact | Rectangle: exact |
| Mask made at half resolution | mapped onto the full frame by position: exact | n/a (Nuke uses pixel positions) |
| Input encoding: Cineon log | exact against the independent linear-clean-and-log-delta computation | exact |
| Cineon log with auto recovery | renders, saves its own matte | not run |
| Matte folder empty: user application data folder | yes | not run |
| Auto-recovery maps identical between the two hosts | yes | yes |

On this scan every cleaning control changes the picture except Flash guard
(the scan has no single-frame flashes, so its effect is covered by the synthetic
engine cases only).

Times on this Mac: cleaning about 0.1 s per frame; auto recovery about 1.5 to 3 s
per frame (a 56-frame shot in 90 to 155 s).

### Engine and plugin by system and GPU

| System | GPU / backend | Status |
| --- | --- | --- |
| macOS 27, Apple M5 Pro (arm64) | Metal, OpenCL, CPU fallback | Tested: 58 engine cases on each, and the OFX contract test on each (`tools/check_release.py build`); auto-recovery network on Metal and CPU gives the same maps |
| macOS, x86-64 slice of the universal build | Metal, OpenCL, CPU | Cleaning engine tested under Rosetta 2 on the M5 Pro during development (58 cases on CPU); not re-run since auto recovery was added; not yet on an Intel Mac |
| Windows 11 x64, NVIDIA RTX A5000 | CUDA, OpenCL, CPU fallback | Tested: built with MSVC 2022 and CUDA 13; 58 engine cases and the OFX contract test on each; real-footage output and auto-recovery maps identical to macOS on each |
| Windows 10 x64, AMD Radeon RX 580 | OpenCL, CPU fallback | Tested with the same Windows build: 58 engine cases and the OFX contract test on each; real-footage output and auto-recovery maps identical to macOS |
| Windows 10 x64, NVIDIA Quadro P5000 (Pascal) | OpenCL (automatic fallback) | Tested: CUDA needs compute capability 7.5 or newer, so the engine falls back to OpenCL by itself and matches the reference; forcing CUDA reports that no kernel image fits the device |
| Linux x86-64, Ubuntu 24.04, NVIDIA RTX 3090 | CUDA, OpenCL, CPU fallback | Tested with the release build: 58 engine cases and the OFX contract test on each; real-footage output and auto-recovery maps identical to macOS |
| Linux x86-64, AlmaLinux 8 (glibc 2.28) | CPU fallback | Release build made and tested in a container: 58 engine cases and the OFX contract test; the plugin needs glibc 2.27 or newer |

### Hosts

| Host | System | Status |
| --- | --- | --- |
| DaVinci Resolve Studio 21.1, Fusion page | macOS, Metal | Tested: every feature (table above) |
| DaVinci Resolve, Color and Edit pages | any | Not tested |
| Nuke 17.1 | macOS, Metal | Tested: every feature (table above) |
| DaVinci Resolve Studio 21.0.4, Fusion page | Windows 11, RTX 3090 (CUDA) | Tested with the release installer on a 12-frame scan: plugin and controls load, every frame identical to macOS, Red difference, auto recovery (maps identical to macOS), the Spanish + auto recovery error and rendering again after fixing it, Cineon log |
| DaVinci Resolve Studio 21.0.4, Fusion page | Ubuntu 24.04, RTX 3090 (CUDA) | Tested with the release tarball installed in `/usr/OFX/Plugins` on a 12-frame scan: plugin and controls load, every frame identical to macOS, Red difference, auto recovery (maps identical to macOS), the Spanish + auto recovery error and rendering again after fixing it, Cineon log |
| Nuke 17.0 (Indie) | Windows 11, RTX 3090 (CUDA) | Tested with the release installer on a 12-frame scan: every frame identical to macOS; Red difference, auto recovery (maps identical to macOS), Rectangle mask recovery, Spanish dirt removal, the Spanish + auto recovery error, and rendering again after fixing it |
| Nuke 17.1 (Indie) | Ubuntu 24.04, RTX 3090 (CUDA) | Tested with the release tarball installed on a 12-frame scan: every frame identical to macOS; Red difference, auto recovery (maps identical to macOS), Rectangle mask recovery, Spanish dirt removal, the Spanish + auto recovery error, and rendering again after fixing it |
| Other OFX hosts (Fusion Studio, Flame, Baselight and others) | any | Not tested |
| Adobe Premiere Pro, After Effects | any | Not supported yet (they do not load OFX plugins; an adapter is planned) |

The first Linux Nuke render exposed a C++ runtime symbol collision between the
plugin and the host. Linux builds now export only the two OFX entry points; the
release tarball was rebuilt with this fix and passed every check above. Host
results are scripted render checks with output compared by machine; they are
not a review of picture quality on many films.

### Installers

| Installer | Status |
| --- | --- |
| macOS `.pkg` | Installed successfully on the M5 Pro into an empty system OFX target; the existing 1.1.3 package receipt upgraded to 2.0.0. All 7 installed files match the expanded package, and the bundle passes strict signature verification. Resolve 21.1.1.10 loaded this installed package: a synthetic-frame render is byte-identical to the engine and Red Difference matches its definition exactly. This is a clean plugin-target test on the existing Mac; a fresh OS, Intel Mac and interactive uninstall have not been tested. |
| Windows installer (Inno Setup) | Built from this source; silent install puts files identical to the build in the OFX folder; upgrade from 1.1.3 removes the 1.x installation and its macros; uninstall restores the OFX folder exactly (Windows 11 and Windows 10). `installers/win/build_installer.ps1` (Visual Studio 2022 generator) also builds a working installer |
| Linux tarball | Built in a manylinux_2_28 container (`installers/linux/build_portable.sh`); needs glibc 2.27 or newer. Installed in the system OFX folder on Ubuntu 24.04 and used by Resolve and Nuke there; user install and uninstall also tested |

### How the checks are run

`python3 tools/check_release.py build` builds the plugin and checks the engine on
each available backend against `tests/engine_hashes.json`: 29 control settings
(every control away from its default, plus combinations) on two synthetic clips,
one with odd dimensions. It then drives the plugin through a minimal OFX host
(`ofx/tests/contract_host.cpp`): exact RGB output, alpha, row padding, seeking,
parameter edits, a missing frame, a time outside the clip, and the render-lock
behaviour hosts depend on.

The host feature tests drive Resolve and Nuke by script and compare every
rendered pixel with NumPy; they need the test footage and are kept with the
maintainer's test material.
