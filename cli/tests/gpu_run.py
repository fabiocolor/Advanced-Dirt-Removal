#!/usr/bin/env python3
"""Entrypoint of the packed GPU check (see gpu_pack.py): finds the staged footage and runs
cli/tests/gpu_check.py.

Footage is staged under $CWC_INPUT_DIR (or --input): dpx/, exr/ and crop/ folders, each one
image sequence. Results go to $CWC_OUTPUT_DIR (or --output) as flat files.
"""
import argparse, os, shutil, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser()
ap.add_argument("--input", default=os.environ.get("CWC_INPUT_DIR", ""))
ap.add_argument("--output", default=os.environ.get("CWC_OUTPUT_DIR", ""))
ap.add_argument("--work", default=os.environ.get("TMPDIR", "/tmp"))
ap.add_argument("rest", nargs=argparse.REMAINDER)
a = ap.parse_args()
def find(name):
    for root, dirs, files in os.walk(a.input, followlinks=True):
        if os.path.basename(root) == name and any(f.lower().endswith((".dpx", ".exr")) for f in files):
            return root
    sys.exit(f"no {name}/ footage folder under {a.input}")
for f in ("build/cli/adr", "build/cli/adr_plugin_parity"):
    os.chmod(os.path.join(here, f), 0o755)
work = os.path.join(a.work, "adr-gpu-check")
os.makedirs(a.output, exist_ok=True)
cmd = [sys.executable, os.path.join(here, "cli", "tests", "gpu_check.py"), "--build", os.path.join(here, "build"),
       "--dpx", find("dpx"), "--exr", find("exr"), "--crop", find("crop"), "--out", work,
       "--reference", os.path.join(here, "cpu_reference.json")] + [x for x in a.rest if x != "--"]
code = subprocess.call(cmd)
for name in ("gpu_check.json", "gpu_check.md"):
    if os.path.exists(os.path.join(work, name)):
        shutil.copy(os.path.join(work, name), os.path.join(a.output, name))
for b in ("cuda", "opencl", "metal"):
    for f in ("parity.json", "parity.md"):
        p = os.path.join(work, "parity-" + b, f)
        if os.path.exists(p):
            shutil.copy(p, os.path.join(a.output, f"{b}-{f}"))
sys.exit(code)
