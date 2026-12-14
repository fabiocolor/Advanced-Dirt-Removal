# Building Advanced Dirt Removal

The engine and the OFX plugin build with CMake 3.21 or newer and a C++17
compiler. No GPU SDK is needed except for CUDA: Metal and OpenCL kernels are
compiled at run time from the embedded kernel source, and the OpenCL loader is
opened at run time.

## Repository layout

- `engine/include/adr/adr.h`: public engine API and cleaning controls.
- `engine/src/`: CPU, Metal, CUDA and OpenCL implementations.
- `ofx/src/adr_ofx.cpp`: the OFX plug-in. Identifier
  `com.fabiocolor.advanceddirtremoval`, grouping `FabioColor`, label
  `Advanced Dirt Removal`.
- `cli/`: the `adr` command-line tool ([CLI.md](CLI.md)) and its parity test
  against the plugin (`cli/tests/parity.py`, `adr_plugin_parity`).
- `ofx/resources/recovery-model.bin`: bundled auto-recovery weights.
- `installers/{mac,win,linux}`: platform packages.
- `tests/engine_hashes.json`: deterministic synthetic fixtures and hashes.
- `tests/high_frequency/`: the High frequency view spec's reference
  implementation and golden fixture, shared with the Experiment Review Hub.
- `tools/check_release.py`: engine and contract checks, local sanitization.
- `tools/stage_release.py`: hash-verified local download assembly.

The 1.x Fusion macros (`*.setting`) are historical material, not the current
implementation.

A full local release check, including the OpenCL backend:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DADR_WITH_OPENCL=ON
cmake --build build --config Release --parallel
python3 tools/check_release.py build
python3 -m unittest discover -s tests -p 'test_release_tools.py' -v
python3 tools/check_release.py scan --history-since 56dfe42
```

## Quick start

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

The plugin is written to `build/AdvancedDirtRemoval.ofx.bundle`, with the
auto-recovery model (`ofx/resources/recovery-model.bin`) and its licence
(`WEIGHTS_LICENSE.txt`, CC BY-NC 4.0) in its `Resources` folder. Copy the whole
bundle to your host's OFX plugin folder (see [INSTALL.md](INSTALL.md)).

## Options

| Option | Default | Meaning |
| --- | --- | --- |
| `ADR_WITH_METAL` | ON on macOS | Metal backend (Apple GPUs, and AMD/Intel GPUs in Intel Macs) |
| `ADR_WITH_OPENCL` | OFF | OpenCL 1.2 backend (AMD, Intel and NVIDIA GPUs) |
| `ADR_WITH_CUDA` | OFF | CUDA backend (NVIDIA, compute capability 7.5 and newer); needs the CUDA toolkit (`nvcc`) at build time |
| `ADR_WITH_CPU` | ON | CPU fallback, used when no GPU backend can start |
| `ADR_BUILD_TESTS` | ON | OFX contract test host (`adr_ofx_contract`) |
| `ADR_BUILD_ENGINE_TESTS` | ON | Engine unit tests run by `ctest` (`adr_high_frequency`: the High frequency view against `tests/high_frequency/high_frequency_golden.json`) |
| `ADR_BUILD_CLI` | ON | The `adr` command-line tool (`build/cli/adr`) |
| `ADR_BUILD_CLI_TESTS` | ON (OFF on Windows) | Parity host that loads the built plugin (`adr_plugin_parity`) |
| `CMAKE_OSX_ARCHITECTURES` | `arm64;x86_64` | macOS universal binary; set `arm64` for a faster local build |
| `ADR_CODESIGN_IDENTITY` | `-` (ad hoc) | macOS signing identity for the bundle |
| `ADR_RECOVERY_MODEL_FILE` | empty | Bundle this converted recovery model instead of `ofx/resources/recovery-model.bin` (see below) |
| `ADR_RECOVERY_MODEL_JSON` | empty | `recovery-model.json` for that model; generated when empty |

Typical builds:

```sh
# macOS (Metal + OpenCL + CPU, universal)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DADR_WITH_OPENCL=ON

# Windows x64, Visual Studio 2022 (CUDA + OpenCL + CPU)
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DADR_WITH_CUDA=ON -DADR_WITH_OPENCL=ON
cmake --build build --config Release

# The CUDA kernels need only nvcc, not the full toolkit: NVIDIA's pip wheels work
#   python -m pip install "nvidia-cuda-nvcc>=13,<14" "nvidia-cuda-runtime>=13,<14" "nvidia-cuda-crt>=13,<14"
#   and set CUDA_PATH to site-packages/nvidia/cu13

# Linux x86-64 (CUDA + OpenCL + CPU)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DADR_WITH_CUDA=ON -DADR_WITH_OPENCL=ON
```

Release builds for Linux are made with `sh installers/linux/build_portable.sh`,
which builds in a manylinux_2_28 (AlmaLinux 8) container so the plugin loads on
any distribution with glibc 2.27 or newer. A build on a newer distribution only
loads on that glibc or newer.

## Choosing a backend at run time

The plugin tries Metal, CUDA, OpenCL and then the CPU, and uses the first that
starts. Set `ADR_BACKEND` to force one, optionally with a device index:
`ADR_BACKEND=opencl:1`. The engine writes a diagnostic log (backend, device,
timings and any error); `ADR_LOG=off` disables it.

## The auto-recovery model

`ofx/resources/recovery-model.bin` holds the weights of the auto-recovery
classifier (about 22 MB). The plugin runs it with the same kernels on every
backend, so no machine learning framework is needed to build or run it.
`tools/convert_recovery_model.py` documents the file format.

The weights are not under the MIT licence. They are under CC BY-NC 4.0
([WEIGHTS_LICENSE](../WEIGHTS_LICENSE)), versioned per release, and only for
non-commercial use. A build includes them in the plugin bundle.

The bundle also has `recovery-model.json` next to the weights. The release
version and the weights SHA-256 identify the model.
Auto Recovery matte folders include the weights SHA-256, so a checkpoint
change keeps the earlier model's saved mattes in their original folders.
Close the host before changing model files, then restart it.

## Bundling the Figue model

On-device Figue analysis loads a model resource from the OFX bundle.
Pack the promoted detector and filter with `tools/convert_figue_models.py`
on the build machine, then point CMake at the result using
`-DADR_FIGUE_MODEL_FILE=/path/to/figue-model.bin`. The build copies the
packed resource into the bundle. Resolve runs the models through ADR's
existing compute backend. Python and PyTorch are only used for conversion.

## Bundling a newer recovery model

A build can carry a newer recovery model without changing the weights in the
repository. Convert the checkpoint, check its SHA-256 against the model's
manifest, and point CMake at the result:

```sh
python3 tools/convert_recovery_model.py ringo.pt ringo-recovery-model.bin
sha256sum ringo-recovery-model.bin   # weights_sha256 in ofx/resources/ringo-r23m.json
cmake -S . -B build-ringo -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DADR_RECOVERY_MODEL_FILE=$PWD/ringo-recovery-model.bin \
  -DADR_RECOVERY_MODEL_JSON=$PWD/ofx/resources/ringo-r23m.json
cmake --build build-ringo --parallel
```

The build copies the file into the bundle as `recovery-model.bin` and stops
if the manifest's `weights_sha256` does not match it. Without
`ADR_RECOVERY_MODEL_JSON` the build writes a `recovery-model.json` from the
file's SHA-256 and `ADR_RECOVERY_MODEL_NAME` / `ADR_RECOVERY_MODEL_ID`. The
contract test classifies with the bundled model. Mattes made with another
model stay in their own folders (see above). Conversion needs PyTorch; the
plugin does not.

`ofx/resources/ringo-r23m.json` records the Ringo recovery model
`ringo-recovery-20261117-r23me1-97aa6c4e`: the SHA-256 of its source
checkpoint and of the converted file, and its recommended threshold (0.50).
Release staging (`tools/stage_release.py`) still ships
`ofx/resources/recovery-model.bin`; publishing a release with another model
means replacing that file and adding a row to `ofx/resources/README.md`.

## Determinism

Every backend gives byte-identical output for the same input and controls.
Floating-point contraction is disabled in host code and in every kernel
dialect, and division and square root use IEEE rounding. A few divisions use
the x86 approximate reciprocal; its table is fixed per CPU family
(`ADR_RECIPROCAL_TABLE=amd|intel|host`). Pin one value on render farms that mix
AMD and Intel CPUs.

## Checks

There is no CI service. Run the checks locally before a release:

```sh
python3 tools/check_release.py build                      # build, engine hashes on each backend, OFX contract
python3 tools/check_release.py build --backends cuda,opencl,cpu   # e.g. on Windows or Linux
```

`tests/engine_hashes.json` lists synthetic clips (generated deterministically
by `adr_bench --synthetic`), control settings and the expected output hash.

The engine benchmark measures speed and prints the output hash:

```sh
build/engine/adr_bench --synthetic 7 --width 1920 --height 1080 --frames 24 --backend metal --repeat 3
build/engine/adr_bench --input clip.f32 --width W --height H --frames N --control sensitivity=0.5
```
