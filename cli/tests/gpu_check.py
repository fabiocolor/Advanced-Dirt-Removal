#!/usr/bin/env python3
"""GPU parity and speed check for the command-line tool.

For every GPU backend this build can open (CUDA, OpenCL, Metal):
  1. parity: cli/tests/parity.py on that backend (adr and the plugin, same frames,
     SHA-256 of every delivered frame), and the same hashes compared with a CPU
     reference made on another computer (the engine gives identical frames on every
     backend);
  2. speed: whole sequences cleaned by adr (with and without the per-frame hash,
     Cineon, auto recovery) and by the plugin in the parity host, frames per second
     and per-stage times.

  python3 cli/tests/gpu_check.py --build build --dpx /scans/dpx --exr /scans/exr \
      --crop /scans/dpx_crop --out /tmp/adr-gpu [--reference cpu_reference.json]

Writes OUT/gpu_check.json and OUT/gpu_check.md. Exit code 0 when every parity case
is identical or close to the plugin (parity.py), and adr's hashes match the
reference where one is given.
"""
import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def run(cmd, env=None, cwd=None):
    t0 = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, env=env, cwd=cwd)
    return p, time.time() - t0


def gpu_inventory():
    out = {"platform": platform.platform(), "cpu_threads": os.cpu_count()}
    if shutil.which("nvidia-smi"):
        p, _ = run(["nvidia-smi", "--query-gpu=name,driver_version,memory.total", "--format=csv,noheader"])
        out["nvidia_smi"] = p.stdout.strip()
    return out


def stage_means(summary):
    frames = [f for f in summary.get("frames", []) if f.get("status") == "written"]
    keys = ("read", "engine", "recovery", "finish", "write", "total")
    if not frames:
        return {}
    return {k: round(sum(f["ms"].get(k, 0) for f in frames) / len(frames), 1) for k in keys}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", required=True, help="build folder (cli/adr, cli/adr_plugin_parity, the plugin bundle)")
    ap.add_argument("--dpx", required=True)
    ap.add_argument("--exr", required=True)
    ap.add_argument("--crop", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--reference", help="CPU reference hashes: {case: {frame: sha256}}")
    ap.add_argument("--backends", default="cuda,opencl,metal")
    ap.add_argument("--skip-parity", action="store_true")
    ap.add_argument("--skip-speed", action="store_true")
    ap.add_argument("--cases", default="", help="parity cases to run (default: all)")
    ap.add_argument("--speed-frames", type=int, default=0, help="limit the speed runs to the first N frames")
    a = ap.parse_args()
    exe = ".exe" if os.name == "nt" else ""
    adr = os.path.join(a.build, "cli", "adr" + exe)
    host = os.path.join(a.build, "cli", "adr_plugin_parity" + exe)
    plugin_dir = os.path.join(a.build, "AdvancedDirtRemoval.ofx.bundle", "Contents")
    plugin = next((os.path.join(plugin_dir, d, "AdvancedDirtRemoval.ofx") for d in ("Linux-x86-64", "MacOS", "Win64")
                   if os.path.exists(os.path.join(plugin_dir, d, "AdvancedDirtRemoval.ofx"))), None)
    os.makedirs(a.out, exist_ok=True)
    env = dict(os.environ)
    env.setdefault("ADR_LOG", os.path.join(a.out, "plugin-log"))
    env.setdefault("ADR_USER_DEFAULTS_DIR", os.path.join(a.out, "plugin-defaults"))
    for k in ("ADR_LOG", "ADR_USER_DEFAULTS_DIR"):
        os.makedirs(env[k], exist_ok=True)

    version = json.loads(run([adr, "version"], env)[0].stdout)
    available = [b for b in a.backends.split(",") if b and any(
        x.get("backend") == b and x.get("available") for x in version.get("backends", []))]
    report = {"machine": gpu_inventory(), "adr_version": version, "backends_tested": available, "parity": {}, "speed": {}}
    reference = json.load(open(a.reference)) if a.reference else {}
    ok = bool(available)
    if not available:
        report["error"] = "no GPU backend available: " + json.dumps(version.get("backends"))

    for backend in available:
        if not a.skip_parity:
            pout = os.path.join(a.out, "parity-" + backend)
            p, secs = run([sys.executable, os.path.join(HERE, "parity.py"), "--build", a.build, "--dpx", a.dpx, "--exr", a.exr,
                           "--crop", a.crop, "--out", pout, "--backend", backend] + (["--cases", a.cases] if a.cases else []), env)
            results = json.load(open(os.path.join(pout, "parity.json"))) if os.path.exists(os.path.join(pout, "parity.json")) else []
            cases = []
            for r in results:
                c = {"case": r["case"], "result": r["result"], "frames": len(r["frames"]),
                     "cli_seconds": r.get("cli_seconds"), "plugin_seconds": r.get("plugin_seconds"),
                     "max_difference_codes": r.get("max_difference_codes")}
                ref = reference.get(r["case"])
                if ref and "hashes" in r:
                    c["matches_cpu_reference"] = all(ref.get(f) == h["cli"] for f, h in r["hashes"].items())
                    ok &= c["matches_cpu_reference"]
                ok &= r["result"] in ("identical", "close")
                cases.append(c)
            report["parity"][backend] = {"exit": p.returncode, "seconds": round(secs), "cases": cases,
                                         "log_tail": (p.stdout + p.stderr)[-1500:]}
            ok &= p.returncode == 0

        if not a.skip_speed:
            speed = {}
            sout = os.path.join(a.out, "speed-" + backend)
            runs = {
                "dpx_defaults": [a.dpx],
                "dpx_defaults_no_hash": [a.dpx, "--no-hash"],
                "dpx_cineon": [a.dpx, "--encoding", "cineon_log"],
                "dpx_cineon_auto_recovery": [a.dpx, "--encoding", "cineon_log", "--auto-recovery", "on"],
                "exr_defaults": [a.exr],
            }
            def frames_arg(folder):
                if not a.speed_frames:
                    return []
                info = json.loads(run([adr, "info", "-i", folder], env)[0].stdout)["input"]
                return ["--frames", f"{info['first_frame']}-{info['first_frame'] + a.speed_frames - 1}"]
            for name, args in runs.items():
                args = args + frames_arg(args[0])
                out = os.path.join(sout, name)
                cmd = [adr, "clean", "-q", "-i"] + args + ["-o", os.path.join(out, "frames"), "--overwrite", "--backend", backend,
                                                          "--json", os.path.join(out, "summary.json")]
                os.makedirs(out, exist_ok=True)
                p, secs = run(cmd, env)
                entry = {"exit": p.returncode, "wall_seconds": round(secs, 2)}
                if os.path.exists(os.path.join(out, "summary.json")):
                    s = json.load(open(os.path.join(out, "summary.json")))
                    n = s["totals"]["frames_written"]
                    entry.update(frames=n, frames_per_second=round(n / secs, 3) if secs else None,
                                 render_frames_per_second=s["totals"].get("frames_per_second"),
                                 stage_ms=stage_means(s), device=s.get("backend", {}).get("device"),
                                 peak_device_mib=s["totals"].get("device_peak_mib"))
                if p.returncode:
                    entry["stderr"] = p.stderr[-800:]
                speed[name] = entry
                shutil.rmtree(os.path.join(out, "frames"), ignore_errors=True)
            # The plugin, rendering the same whole DPX sequence in the parity host.
            if plugin and os.path.exists(host):
                info = json.loads(run([adr, "info", "-i", a.dpx], env)[0].stdout)["input"]
                clip = f"{info['first_frame']}-{info['last_frame']}"
                frames = f"{info['first_frame']}-{info['first_frame'] + a.speed_frames - 1}" if a.speed_frames else clip
                pattern = info["pattern"]
                penv = dict(env, ADR_BACKEND=backend)
                for name, sets in (("plugin_dpx_defaults", []), ("plugin_dpx_cineon", ["--set", "encoding=1"])):
                    p, secs = run([host, "--plugin", plugin, "--input", pattern, "--clip", clip, "--frames", frames] + sets, penv)
                    n = len(json.loads(p.stdout)["frames"]) if p.returncode == 0 else 0
                    speed[name] = {"exit": p.returncode, "wall_seconds": round(secs, 2), "frames": n,
                                   "frames_per_second": round(n / secs, 3) if secs and n else None}
            report["speed"][backend] = speed
            ok &= all(v["exit"] == 0 for v in speed.values())

    report["ok"] = ok
    json.dump(report, open(os.path.join(a.out, "gpu_check.json"), "w"), indent=1)
    with open(os.path.join(a.out, "gpu_check.md"), "w") as md:
        md.write(f"# adr GPU check\n\n{json.dumps(report['machine'])}\n\nBackends: {', '.join(available) or 'none'}\n\n")
        for b, pr in report["parity"].items():
            md.write(f"## Parity, {b}\n\n| Case | Frames | adr vs plugin | vs CPU reference |\n| --- | --- | --- | --- |\n")
            for c in pr["cases"]:
                ref = {True: "identical", False: "DIFFERENT"}.get(c.get("matches_cpu_reference"), "n/a")
                diff = f" (max {c['max_difference_codes']:.2g} of a 10-bit code)" if c.get("max_difference_codes") is not None else ""
                md.write(f"| {c['case']} | {c['frames']} | {c['result']}{diff} | {ref} |\n")
            md.write("\n")
        for b, sp in report["speed"].items():
            md.write(f"## Speed, {b}\n\n| Run | Frames | Wall s | Frames/s (wall) | Frames/s (render) | Stage means (ms) |\n| --- | --- | --- | --- | --- | --- |\n")
            for name, e in sp.items():
                md.write(f"| {name} | {e.get('frames')} | {e.get('wall_seconds')} | {e.get('frames_per_second')} | {e.get('render_frames_per_second', '')} | {json.dumps(e.get('stage_ms', ''))} |\n")
            md.write("\n")
        md.write(f"Result: {'passed' if ok else 'FAILED'}\n")
    print(open(os.path.join(a.out, "gpu_check.md")).read())
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
