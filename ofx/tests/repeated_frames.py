#!/usr/bin/env python3
"""Repeated frames, end to end through the built plugin.

Makes synthetic film clips (moving picture, fresh grain on every film frame,
dust specks), repeats their frames the way a 16 or 18 fps film is put on a
24 fps timeline, and renders them through the plugin with the OFX parity host
(adr_plugin_parity, built with the command-line tool):

  two-pass  clean the distinct film frames, then repeat the cleaned frames
            (collapse, clean, expand done outside the plugin)
  one-pass  clean the 24 fps clip with Repeated frames = Detect (or Every N)
  off       clean the 24 fps clip with Repeated frames = Off (as before)

and checks that every one-pass frame is byte-identical to the two-pass frame,
that all copies of a film frame are byte-identical, and how much dust is left
on each output frame (the flicker of the Off render).

  repeated_frames.py --parity build/cli/adr_plugin_parity \
      --plugin build/AdvancedDirtRemoval.ofx.bundle/Contents/Linux-x86-64/AdvancedDirtRemoval.ofx \
      --out /tmp/repeated-frames [--keep-frames]

Prints a JSON summary; exits non-zero when a check fails.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import numpy as np

W, H = 640, 360


def film(distinct, seed):
    """Clean and dusty film frames (float RGB in 0..1) and each frame's dust mask."""
    rng = np.random.default_rng(seed)
    y, x = np.mgrid[0:H, 0:W].astype(np.float32)
    clean, dusty, masks = [], [], []
    for f in range(distinct):
        dx = 2.5 * f
        base = (0.45 + 0.12 * np.sin((x + dx) / 37.0) * np.cos(y / 29.0)
                + 0.08 * np.sin((x + dx) / 11.0 + y / 17.0))
        # A few soft objects moving at different speeds.
        for k, (cx, cy, r, v, a) in enumerate([(120, 120, 40, 3.0, 0.18), (420, 200, 55, -2.0, -0.15),
                                               (300, 90, 25, 4.5, 0.12)]):
            d2 = (x - (cx + v * f)) ** 2 + (y - cy) ** 2
            base = base + a * np.exp(-d2 / (2 * r * r))
        rgb = np.stack([base * 1.02, base, base * 0.95], -1)
        grain = rng.normal(0, 0.018, (H, W, 1)).astype(np.float32)
        grain = (grain + np.roll(grain, 1, 1) + np.roll(grain, 1, 0)) / np.sqrt(3)  # slightly soft grain
        picture = np.clip(rgb + grain + rng.normal(0, 0.004, (H, W, 3)), 0, 1).astype(np.float32)
        clean.append(picture)
        dirt = picture.copy()
        mask = np.zeros((H, W), bool)
        for _ in range(28):
            cx, cy = rng.uniform(12, W - 12), rng.uniform(12, H - 12)
            r = rng.uniform(1.5, 4.5)
            amount = rng.choice([-1, 1]) * rng.uniform(0.25, 0.45)
            d = np.sqrt((x - cx) ** 2 + (y - cy) ** 2)
            alpha = np.clip(r + 0.5 - d, 0, 1)[..., None]
            dirt = np.clip(dirt + alpha * amount, 0, 1)
            mask |= d <= r + 1
        dusty.append(dirt.astype(np.float32))
        masks.append(mask)
    return clean, dusty, masks


def write_ppm(path, rgb):
    data = np.clip(np.rint(rgb * 65535), 0, 65535).astype(">u2")
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n65535\n" % (W, H))
        f.write(data.tobytes())


def read_ppm(path):
    with open(path, "rb") as f:
        assert f.readline().strip() == b"P6"
        f.readline(), f.readline()
        return np.frombuffer(f.read(), ">u2").reshape(H, W, 3).astype(np.float32) / 65535


def runs_for(pattern, frames):
    runs, total, k = [], 0, 0
    while total < frames:
        r = min(pattern[k % len(pattern)], frames - total)
        runs.append(r)
        total += r
        k += 1
    return runs


def render(args, folder, frames, sets, dump):
    dump.mkdir(parents=True, exist_ok=True)
    cmd = [args.parity, "--plugin", args.plugin, "--input", str(folder / "f%04d.ppm"),
           "--clip", f"0-{frames - 1}", "--frames", f"0-{frames - 1}", "--dump", str(dump)]
    for s in sets:
        cmd += ["--set", s]
    out = subprocess.run(cmd, capture_output=True, text=True,
                         env=dict(os.environ, ADR_BACKEND=args.backend, ADR_LOG="off"))
    if out.returncode:
        raise SystemExit(f"render failed: {' '.join(cmd)}\n{out.stderr}")
    return [json.loads(out.stdout)["frames"][f]["output_sha256"] for f in range(frames)]


def dump_frame(dump, f):
    return np.fromfile(dump / f"plugin-{f}.f32", "<f4").reshape(H, W, 3)


def leftover(out, clean, dusty, mask):
    """Share of the dust still there: 1 = untouched, 0 = fully repaired."""
    before = np.abs(dusty - clean)[mask].sum()
    after = np.abs(out - clean)[mask].sum()
    return float(after / max(before, 1e-9))


def case(args, name, pattern, distinct, seed, copy_noise, modes, start=0):
    root = Path(args.out) / name
    shutil.rmtree(root, ignore_errors=True)
    runs = runs_for(pattern, distinct * sum(pattern) // len(pattern) + start)
    # Shot starts `start` frames into the pattern (a phase offset).
    group = [g for g, r in enumerate(runs) for _ in range(r)][start:]
    group = [g - group[0] for g in group]
    n = len(group)
    distinct = group[-1] + 1
    clean, dusty, masks = film(distinct, seed)
    src = root / "film"; src.mkdir(parents=True)
    tl = root / "timeline"; tl.mkdir()
    rng = np.random.default_rng(seed + 1000)
    for g in range(distinct):
        write_ppm(src / f"f{g:04d}.ppm", dusty[g])
    for t, g in enumerate(group):
        first = t == 0 or group[t - 1] != g
        if first or not copy_noise:
            shutil.copyfile(src / f"f{g:04d}.ppm", tl / f"f{t:04d}.ppm")
        else:  # a re-encoded copy: same picture, slightly different values
            write_ppm(tl / f"f{t:04d}.ppm", np.clip(read_ppm(src / f"f{g:04d}.ppm") + rng.normal(0, copy_noise, (H, W, 3)), 0, 1))
    # Two-pass (the workaround): clean the film frames, then repeat them.
    two = render(args, src, distinct, [], root / "out-two-pass")
    expected = [two[g] for g in group]
    result = {"pattern": pattern, "start": start, "timeline_frames": n, "film_frames": distinct,
              "copies_noisy": bool(copy_noise), "modes": {}}
    ok = True
    for label, sets in modes:
        dump = root / f"out-{label}"
        got = render(args, tl, n, sets, dump)
        same = sum(a == b for a, b in zip(got, expected))
        groups_identical = all(len({got[t] for t in range(n) if group[t] == g}) == 1 for g in range(distinct))
        left = [leftover(dump_frame(dump, t), clean[group[t]], dusty[group[t]], masks[group[t]]) for t in range(n)]
        steps = [abs(left[t] - left[t - 1]) for t in range(1, n)]
        result["modes"][label] = {
            "settings": sets,
            "frames_identical_to_two_pass": f"{same}/{n}",
            "copies_byte_identical": groups_identical,
            "dust_left_mean": round(float(np.mean(left)), 4),
            "dust_left_max": round(float(np.max(left)), 4),
            "frames_with_over_half_the_dust": int(sum(v > 0.5 for v in left)),
            "flicker_mean_frame_to_frame_change": round(float(np.mean(steps)), 4),
            "dust_left_per_frame": [round(v, 3) for v in left],
        }
        if label != "off":
            ok &= same == n and groups_identical
    two_left = [leftover(dump_frame(root / "out-two-pass", g), clean[g], dusty[g], masks[g]) for g in range(distinct)]
    result["two_pass_dust_left_mean"] = round(float(np.mean(two_left)), 4)
    result["two_pass_sha256_of_all_frames"] = hashlib.sha256("".join(expected).encode()).hexdigest()
    if not args.keep_frames:
        for d in (src, tl):
            shutil.rmtree(d)
    return ok, result


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--parity", required=True)
    p.add_argument("--plugin", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--backend", default="cpu")
    p.add_argument("--keep-frames", action="store_true")
    args = p.parse_args()
    detect = ["repeat_mode=2"]
    cases = [
        ("optical-holds", [1, 2, 3, 4, 1], 10, 24, 0.0008,
         [("one-pass-detect", detect), ("one-pass-tolerance", detect + ["repeat_tolerance=0.5"]), ("off", [])], 0),
        ("16-on-24", [2, 1], 32, 16, 0, [("one-pass-detect", detect), ("off", [])], 0),
        ("18-on-24", [2, 1, 1], 36, 18, 0, [("one-pass-detect", detect), ("off", [])], 0),
        ("18-on-24-noisy-copies", [2, 1, 1], 36, 19, 0.0008, [("one-pass-detect", detect), ("off", [])], 0),
        ("12-on-24-every-2", [2], 24, 12, 0,
         [("one-pass-every-2", ["repeat_mode=1", "repeat_count=2", "repeat_phase=0"]), ("one-pass-detect", detect)], 0),
        ("12-on-24-phase-1", [2], 24, 13, 0,
         [("one-pass-every-2-phase-1", ["repeat_mode=1", "repeat_count=2", "repeat_phase=1"]), ("one-pass-detect", detect)], 1),
    ]
    report, ok = {}, True
    for name, pattern, distinct, seed, noise, modes, start in cases:
        c_ok, report[name] = case(args, name, pattern, distinct, seed, noise, modes, start)
        ok &= c_ok
    report["passed"] = bool(ok)
    print(json.dumps(report, indent=1))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
