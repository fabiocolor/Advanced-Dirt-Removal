# 2.3.2 release readiness: 21 December 2026

2.3.2 fixes a crash and wrong pixels on Radeon RX 400 and RX 500 cards. All six
packages are built from commit `bfc0718`, on the same toolchains as 2.3.1, with
the same model weights. Their SHA-256 hashes are pinned in
[`release/2.3.2.json`](../release/2.3.2.json).

- Passed `tools/check_release.py build` on macOS (Metal, OpenCL, CPU), Windows
  (CUDA, OpenCL, CPU) and Linux (OpenCL, CPU), `ctest` 6/6 on macOS and 5/5 on
  Windows, and `tests/test_release_tools.py`.
- Passed on a Radeon RX 580 with OpenCL, also with several jobs at once
  ([TESTED.md](TESTED.md)).
- The 2.3.2 and 2.3.1 tools gave identical frames on Metal, CUDA and OpenCL.
- `tools/check_release.py scan` on the history since `main`, the six release
  files and their expanded contents: nothing in the history and no personal
  paths. It reports the names of published features and a few chance matches in
  the model files, which the published 2.3.1 packages have as well.
- The macOS and Windows files were built twice from the same commit, because
  `adr` keeps the path of its build folder. The second builds, from neutral
  folders, are the ones released. `ctest` ran on the first builds, and on
  Windows `tools/check_release.py build` too.
- Added the 2.3.2 winget manifest under
  [`installers/win/winget/2.3.2`](../installers/win/winget/2.3.2).
- Installed the macOS package over 2.3.1 and ran it in DaVinci Resolve Studio
  (Metal): identical to the packaged `adr` tool.
- Not tested: Resolve on an AMD card, on Windows with CUDA, and on Linux
  ([TESTED.md](TESTED.md)).

Fabio approved publication (merge to `main`, `v2.3.2` tag, GitHub release and
winget) on 21 December 2026, with the Resolve check on AMD to follow.

# 2.3.1 release readiness: 21 December 2026

The 2.3.1 installers and `adr` command-line tool archives are built on the same
systems and toolchains as 2.3.0: macOS (universal `arm64`/`x86_64`), Windows
(MSVC 2022, CUDA 13.1 and OpenCL, Inno Setup 6) and Linux (`manylinux_2_28`
container with CUDA 13 and OpenCL). All are built from commit `dbdfbda` except
the Linux plugin archive, which is built from `532dc56`. The two commits differ
only in the Linux package and install scripts, the release tools and the
documents. The packages bundle the same auto-recovery weights (`f1e0b7a6…`) and
dirt-detection weights (`a9ff7c3d…`) as 2.2.0 and 2.3.0. Their SHA-256 hashes
are pinned in [`release/2.3.1.json`](../release/2.3.1.json) and the local
candidate was assembled with `tools/stage_release.py`, with a verified
`SHA256SUMS`.

- Passed `tools/check_release.py build` on macOS (Metal, OpenCL, CPU), Windows
  (CUDA, OpenCL, CPU) and Linux (OpenCL, CPU), `ctest` 6/6 on macOS and Linux
  and 5/5 on Windows, and `tests/test_release_tools.py`.
- Each package was opened and checked for the version, both model files and
  the licence files. The packaged `adr` tool reports 2.3.1, finds both models
  when it is started from the `PATH` (on Windows in PowerShell and Command
  Prompt), cleaned an 8-frame test on Metal and CUDA, and wrote the High
  frequency view with both commands ([TESTED.md](TESTED.md)).
- The packaged 2.3.1 and 2.3.0 tools gave byte-identical frames on all three
  systems with four settings, so the cleaning has not changed.
- Passed `tools/check_release.py scan` on the history since `main`, the six
  release files and their expanded contents, with no findings.
- Added the 2.3.1 winget manifest under
  [`installers/win/winget/2.3.1`](../installers/win/winget/2.3.1). Its release
  date is set to 21 December 2026 and should match the day of publication.
- Installed each package with its own installer over 2.3.0 and ran it in
  DaVinci Resolve Studio on macOS (Metal), Windows (CUDA) and Linux (CUDA).
  Renders match the packaged `adr` tool to within one 10-bit code on a few
  pixels, as for 2.3.0. The High frequency view matches to within one code,
  except one pixel by three codes, and bit for bit in float on Windows and
  Linux. **Calculate recovery** works from the Inspector on Windows and Linux
  and by script on macOS, and **Find dirt (shot)** from the Inspector on Linux
  ([TESTED.md](TESTED.md)).
- The Linux plugin archive was built three times. The first packed the model
  files so that only root could read them after installation, and an Auto
  recovery render failed in Resolve. The second was correct, but `install.sh`
  could still install unreadable files from a shell with a restrictive
  `umask`. The third has the corrected `install.sh` and is the one released. It was
  installed for the Resolve check from a shell with `umask 077`.
  `build_tarball.sh` now sets the permissions and `stage_release.py` refuses an
  archive with an unreadable file.
- On Linux the mattes saved by **Calculate recovery** from the Inspector differ
  slightly from the ones calculated during a render (0.8% of the matte pixels,
  none across the default **Confidence**). On macOS and Windows they are
  byte-identical. The recovery code is unchanged since 2.3.0, so this is not
  new in 2.3.1. The cause is not known ([TESTED.md](TESTED.md)).
- While the 2.3.0 and 2.3.1 tools were compared on Windows, the published 2.3.0
  `adr.exe` stopped once after writing 7 of 8 frames, with no GPU activity, and
  was ended by hand. It did not happen again in about 1,245 further runs of
  2.3.0 or 1,250 runs of 2.3.1. The cause is not known.
- Not tested for 2.3.1: Nuke, the plugin on a Color page node with the
  installed packages, painting in the viewer, **Dirt check**,
  **Find dirt (frame)**, and **Find dirt (shot)** in Resolve on Windows. The
  scripted **Calculate recovery** press inside a Fusion composition, which
  froze Resolve on Windows and Linux with 2.3.0, was not tried again there.

Fabio asked for 2.3.1 to be published for all platforms (merge to `main`,
`v2.3.1` tag, GitHub release and winget) on 21 December 2026.

# 2.3.0 release readiness: 21 December 2026

The 2.3.0 installers and `adr` command-line tool archives are built from commit
`e09f370` on macOS (universal `arm64`/`x86_64`), Windows (MSVC 2022, CUDA 13.1
and OpenCL, Inno Setup 6.7.3) and Linux (`manylinux_2_28` glibc 2.28 container
with CUDA 13 and OpenCL). They bundle the same auto-recovery weights
(`f1e0b7a6…`) and dirt-detection weights (`a9ff7c3d…`) as 2.2.0. Their SHA-256
hashes are pinned in [`release/2.3.0.json`](../release/2.3.0.json) and the
local candidate was assembled with `tools/stage_release.py`, with a verified
`SHA256SUMS`.

- Passed `tools/check_release.py build` on macOS (Metal, OpenCL, CPU), Windows
  (CUDA, OpenCL, CPU) and Linux (OpenCL, CPU), `ctest` 4/4 on macOS and
  Windows, and `tests/test_release_tools.py`.
- Each package was opened and checked for the version, both model files and
  the licence files. The packaged `adr` tool reports 2.3.0 and cleaned an
  8-frame test on Metal, CUDA and OpenCL ([TESTED.md](TESTED.md)).
- Passed `tools/check_release.py scan` on the history since `main`, the six
  release files and their expanded contents, with no findings.
- Added the 2.3.0 winget manifest under
  [`installers/win/winget/2.3.0`](../installers/win/winget/2.3.0). Its release
  date is set to 21 December 2026 and should match the day of publication.
- Installed each package with its own installer and ran it in DaVinci Resolve
  Studio on macOS (Metal), Windows (CUDA) and Linux (CUDA). Renders match the
  packaged `adr` tool to within one 10-bit code on a few pixels, which comes
  from Resolve's own conversion of the file. **Calculate recovery** works from
  the Inspector on all three ([TESTED.md](TESTED.md)).
- Pressing **Calculate recovery** by script on the plugin inside a Fusion
  composition froze Resolve on Windows and Linux. A mouse press on the Fusion
  page was not tested.
- Not tested for 2.3.0: Nuke, the plugin on a Color page node with the
  installed packages, painting in the viewer and **Find dirt (frame)**.
- The macOS files were built twice from the same commit. The second build, from
  a neutral folder, is the one released. The build check ran on the first.
- The Linux plugin gives its source revision as `unknown` in the diagnostic
  log. The `adr` tools keep the build folder path as a second place to look for
  the recovery model, after their own folder.

Fabio approved publication (merge to `main`, `v2.3.0` tag, GitHub release and
winget) on 21 December 2026.

# 2.2.0 release readiness — 15 December 2026

The 2.2.0 installers and `adr` command-line tool archives are built from commit
`b1d625d` across macOS (universal `arm64`/`x86_64`), Windows (MSVC 2022 +
CUDA + OpenCL, Inno Setup 6) and Linux (`manylinux_2_28` glibc 2.28 container
with CUDA + OpenCL), bundling the 2.2.0 auto-recovery weights (`f1e0b7a6…`)
and dirt-detection weights (`a9ff7c3d…`). Their exact SHA-256 hashes are pinned
in [`release/2.2.0.json`](../release/2.2.0.json) and the staged local candidate
is assembled via `tools/stage_release.py` (with verified `SHA256SUMS` and
`release-manifest.json`).

- Passed `tools/check_release.py build` on macOS (Metal, OpenCL, CPU), Windows
  (CUDA, OpenCL, CPU) and Linux (CPU), plus `unittest` release-tool checks
  (9/9 OK), `adr_cadence_test` (including 6×/8× optical holds, mixed H.264
  skip-frame copies, and quiet-to-bright hard-cut regression checks), a
  47-case real-footage ProRes/H.264 `Detect` stress suite (46/47 exact pass,
  1 safe fallback to Off, 0 false freeze-frames), and CUDA `adr` CLI
  end-to-end runs (Auto recovery, Dirt check, Find dirt and Repeated frames
  `Detect` with 21/21 byte-identical duplicate pairs on 16-on-24 footage).
- Verified live in DaVinci Resolve Studio 21 on Linux (RTX 3090) for Auto
  recovery, Dirt check, Find dirt brushes and Repeated frames. The 2.2.0
  packages have not been run in Resolve on macOS or Windows.
- Added the 2.2.0 winget manifest under
  [`installers/win/winget/2.2.0`](../installers/win/winget/2.2.0).
- Fabio approved publication (tag, GitHub release with weights, winget) on
  15 December 2026.

# 2.1.1 release readiness — 3 December 2026

The 2.1.1 installers are built from commit `4379716` across macOS (universal
`arm64`/`x86_64`), Windows (MSVC 2022 + CUDA 13 + OpenCL, Inno Setup 6.7.4),
and Linux (`manylinux_2_28` glibc 2.28 container with CUDA 13 + OpenCL). Their
hashes are recorded in [`release/2.1.1.json`](../release/2.1.1.json) and the
staged local candidate is in `build/release-candidate-2.1.1/`.

- Passed `tools/check_release.py build` on macOS (Metal, OpenCL, CPU), Windows
  (CUDA, OpenCL, CPU), and AlmaLinux 8 `manylinux_2_28` (CPU), plus
  `test_release_tools.py`.
- Verified live in DaVinci Resolve Studio 21.1.1 (macOS) and 21.1.2 (Windows,
  RTX A5000) for Auto recovery Cancel and the 3-node stacked seek/scrub
  benchmark ([TESTED.md](TESTED.md)).
- Passed `tools/check_release.py scan` on `origin/main..HEAD` history, all three
  raw installers, and all three expanded payloads with zero new findings.
- Added the 2.1.1 winget manifest under
  [`installers/win/winget/2.1.1`](../installers/win/winget/2.1.1).

Publication (git push, `v2.1.1` tag, GitHub release upload, and winget PR) waits
for Fabio's explicit approval.

# 2.1.0 release readiness — 20 November 2026

The 2.1.0 installers are built from the source in this branch and tested on
macOS, Windows and Linux ([TESTED.md](TESTED.md)), including Resolve Color and
Edit viewer painting on all three platforms. Their hashes are in
[`release/2.1.0.json`](../release/2.1.0.json). Publication waits for Fabio's
approval. Not tested for 2.1.0: Nuke on Windows and a real pen tablet.

# 2.0.0 release readiness — 2 November 2026

The local candidate is assembled. Public publication remains held for Fabio's
explicit approval. The latest public GitHub release and winget manifest were
checked on 2 November and still provide 1.1.3.

## Completed in the finalisation pass

- Verified all three raw installer hashes against
  [`release/2.0.0.json`](../release/2.0.0.json). Earlier Linux tarballs with the
  same filename remain preserved; the candidate uses the corrected `d13f028`
  package, not an earlier build.
- Installed the macOS package into an empty system OFX target. The existing
  1.1.3 receipt upgraded to 2.0.0; all seven installed files match the expanded
  package and strict bundle signature verification passes.
- Ran the installed bundle in Resolve Studio 21.1.1.10 on the M5 Pro with a
  deterministic synthetic clip: default render byte-identical to the engine
  reference, Red Difference pixel-identical to its definition. The isolated
  documentation project is saved; Resolve is closed.
- Added current, unedited screenshots with synthetic content. Original 1.x
  artwork and private qualification material remain preserved.
- Added a release assembler that rejects incorrect installer hashes and
  existing output directories, verifies ZIP payloads and writes `SHA256SUMS`.
  Links in standalone release notes point at the intended version's docs.
- Added UTF-16 metadata and ZIP/tar-member scanning. New-history scanning
  excludes deletion of the accepted public baseline's text; full-history
  scanning remains available and still reports the retained legacy findings.
- Passed all three release-tool tests, current source/new-history scanning,
  archive/member scans, expanded macOS/Linux payload scans, candidate checksum
  verification, relative-document-link checks and `git diff --check`.

The raw Windows setup executable was rescanned and its hash matches the
installer qualified earlier. Its embedded payload was not extracted again on
the Mac; the earlier installed-file and host checks remain the Windows
qualification evidence. No engine or plugin processing code changed in this
pass. See [TESTED.md](TESTED.md) for the full platform/host evidence scope.

## Candidate location

Local, ignored output: `build/finalization-20261102/release-candidate-r2/`.
It contains the macOS/Windows ZIPs, Linux tarball, `INSTALL.md`,
`RELEASE_NOTES.md`, `release-manifest.json` and `SHA256SUMS`. Earlier staged
output is retained. Raw inputs and the Mac install/render receipts are under
`build/finalization-20261102/`; these local receipts are not public assets.

The build revisions in the manifest are intentional. Rebuilding an installer
creates a new candidate requiring the relevant checks and a manifest update.
Do not replace tested downloads with an unchecked rebuild from the final tag.

## Docs, licensing and media pass (2 November, evening)

- Docs rewritten in plain language:
  README, INSTALL, USER_GUIDE, RELEASE_NOTES, a new top-level CHANGELOG.
- Install steps for unsigned releases on each platform: Gatekeeper (Open
  Anyway, right-click → Open, `xattr`), SmartScreen (More info → Run anyway)
  and Linux. Releases stay unsigned by decision.
- The auto-recovery weights are now licensed separately from the code:
  CC BY-NC 4.0 in `WEIGHTS_LICENSE`, weights version 2.0.0
  (`cce1862a…`). The code stays MIT. New builds carry `WEIGHTS_LICENSE.txt` in
  the bundle. The pinned 2.0.0 installers predate this, so the weights licence
  reaches 2.0.0 users as a release attachment (see
  [MAINTAINERS_RELEASE.md](MAINTAINERS_RELEASE.md#model-weights)).
- `stage_release.py` now also attaches the plain Windows `.exe` (as in 1.x),
  `recovery-model-2.0.0.bin`, `WEIGHTS_LICENSE.txt` and `LICENSE`. The staged
  candidate in `release-candidate-r2` predates this; stage a new candidate
  directory before publishing.
- winget manifest in `installers/win/winget/2.0.0`.
- `check_release.py build` passes on the M5 Pro (Metal, OpenCL, CPU) after the
  build change; no processing code changed.

## Remaining launch actions

1. Fabio reviews the candidate and explicitly approves the first public push
   and release. No publication approval has been inferred.
2. Publish the reviewed source, intended tag and checked candidate under
   [MAINTAINERS_RELEASE.md](MAINTAINERS_RELEASE.md). Keep GitHub Actions absent
   and preserve the existing public history.
3. Update winget after the installer URL is live; verify its downloaded hash
   and installation before advertising 2.0 through winget.

The macOS package remains unsigned and its bundle is ad hoc signed. No
Developer ID identity is installed on the build Mac. Developer ID signing and
notarisation are an optional additional distribution path and would require
their own candidate checks. The unsigned route is documented; interactive
Gatekeeper approval and macOS uninstall were not exercised in this pass.

Fresh-OS and Intel-Mac installation, packaged Resolve Color/Edit support,
additional OFX hosts and the future Adobe adapter retain their explicitly
untested/planned status.
