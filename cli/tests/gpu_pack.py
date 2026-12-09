#!/usr/bin/env python3
"""Packs the GPU check into one ZIP that runs on a computer without the source tree.

  python3 cli/tests/gpu_pack.py --build build/portable-cuda --reference cpu_parity.json [...] --out adr_gpu_check.zip

--build: a Linux build with CUDA and OpenCL (installers/linux/build_portable.sh options plus
ADR_BUILD_CLI), holding cli/adr, cli/adr_plugin_parity and the plugin bundle.
--reference: one or more parity.json files from cli/tests/parity.py on another backend (usually
the CPU); adr's hashes in their identical and close cases become the reference the GPU frames
must match.

Inside the ZIP, run.py finds dpx/, exr/ and crop/ footage folders under $CWC_INPUT_DIR (or
--input) and writes gpu_check.json/.md and the parity tables to $CWC_OUTPUT_DIR (or --output).
"""
import argparse
import json
import os
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", required=True)
    ap.add_argument("--reference", nargs="+", default=[])
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    files = {
        "run.py": os.path.join(HERE, "gpu_run.py"),
        "cli/tests/parity.py": os.path.join(HERE, "parity.py"),
        "cli/tests/gpu_check.py": os.path.join(HERE, "gpu_check.py"),
        "LICENSE": os.path.join(ROOT, "LICENSE"),
    }
    for name in ("adr", "adr_plugin_parity", "recovery-model.bin", "WEIGHTS_LICENSE.txt"):
        files["build/cli/" + name] = os.path.join(a.build, "cli", name)
    bundle = os.path.join(a.build, "AdvancedDirtRemoval.ofx.bundle")
    for root, _, names in os.walk(bundle):
        for n in names:
            p = os.path.join(root, n)
            files["build/" + os.path.relpath(p, a.build).replace(os.sep, "/")] = p
    missing = [p for p in files.values() if not os.path.exists(p)]
    if missing:
        sys.exit("missing: " + ", ".join(missing))
    reference = {}
    for path in a.reference:
        for r in json.load(open(path)):
            if r.get("result") in ("identical", "close"):
                reference[r["case"]] = {f: h["cli"] for f, h in r["hashes"].items()}
    with zipfile.ZipFile(a.out, "w", zipfile.ZIP_DEFLATED) as z:
        for arc, src in sorted(files.items()):
            info = zipfile.ZipInfo.from_file(src, arc)
            info.date_time = (2026, 1, 1, 0, 0, 0)
            info.compress_type = zipfile.ZIP_DEFLATED
            with open(src, "rb") as f:
                z.writestr(info, f.read())
        info = zipfile.ZipInfo("cpu_reference.json", (2026, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_DEFLATED
        z.writestr(info, json.dumps(reference, indent=1, sort_keys=True))
    print(f"{a.out}: {len(files) + 1} files, {len(reference)} reference cases")


if __name__ == "__main__":
    main()
