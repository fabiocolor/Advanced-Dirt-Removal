#!/usr/bin/env python3
"""Entrypoint of the packed GPU check (see gpu_pack.py): finds the staged footage and runs
cli/tests/gpu_check.py.

Footage: dpx/, exr/ and crop/ folders, each one image sequence, either as folders or inside
ZIP files anywhere under the input folder ($CWC_EXPERIMENT_INPUT_DIR, $CWC_INPUT_DIR or
--input). A small run may stage only crop/: the crop then stands in for the missing folders,
so run only the crop-* parity cases (--cases). Results go to $CWC_OUTPUT_DIR (or --output).
Arguments after -- go to gpu_check.py.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

here = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser()
ap.add_argument("--input", default=os.environ.get("CWC_EXPERIMENT_INPUT_DIR") or os.environ.get("CWC_INPUT_DIR", ""))
ap.add_argument("--output", default=os.environ.get("CWC_OUTPUT_DIR", ""))
ap.add_argument("--work", default=tempfile.gettempdir())
ap.add_argument("rest", nargs=argparse.REMAINDER)
a = ap.parse_args()
if not a.input or not a.output:
    sys.exit("give --input and --output (or run under CWC)")
work = os.path.join(a.work, "adr-gpu-check")
footage = os.path.join(work, "footage")
os.makedirs(footage, exist_ok=True)
os.makedirs(a.output, exist_ok=True)

# Unpack footage ZIPs (relative member names only).
for root, _, files in os.walk(a.input, followlinks=True):
    for f in sorted(files):
        if not f.lower().endswith(".zip"):
            continue
        with zipfile.ZipFile(os.path.join(root, f)) as z:
            for m in z.infolist():
                name = m.filename.replace("\\", "/")
                if name.startswith("/") or ".." in name.split("/"):
                    sys.exit(f"{f}: unsafe member name {m.filename!r}")
            z.extractall(footage)


def find(name):
    for base in (a.input, footage):
        for root, dirs, files in os.walk(base, followlinks=True):
            if os.path.basename(root) == name and any(x.lower().endswith((".dpx", ".exr")) for x in files):
                return root
    return None


folders = {n: find(n) for n in ("dpx", "exr", "crop")}
if not folders["crop"]:
    sys.exit(f"no crop/ footage under {a.input}")
folders["dpx"] = folders["dpx"] or folders["crop"]
folders["exr"] = folders["exr"] or folders["dpx"]
for f in ("build/cli/adr", "build/cli/adr_plugin_parity"):
    os.chmod(os.path.join(here, f), 0o755)
out = os.path.join(work, "check")
cmd = [sys.executable, os.path.join(here, "cli", "tests", "gpu_check.py"), "--build", os.path.join(here, "build"),
       "--dpx", folders["dpx"], "--exr", folders["exr"], "--crop", folders["crop"], "--out", out,
       "--reference", os.path.join(here, "cpu_reference.json")] + [x for x in a.rest if x != "--"]
print("running:", " ".join(cmd), flush=True)
code = subprocess.call(cmd)
for name in ("gpu_check.json", "gpu_check.md"):
    if os.path.exists(os.path.join(out, name)):
        shutil.copy(os.path.join(out, name), os.path.join(a.output, name))
for b in ("cuda", "opencl", "metal", "cpu"):
    for f in ("parity.json", "parity.md"):
        p = os.path.join(out, "parity-" + b, f)
        if os.path.exists(p):
            shutil.copy(p, os.path.join(a.output, f"{b}-{f}"))
sys.exit(code)
