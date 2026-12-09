#!/usr/bin/env python3
"""Parity between the command-line tool and the OFX plugin on real footage.

For every case, the same frames are cleaned twice: by `adr` and by the built
plugin binary loaded into a minimal OFX host (`adr_plugin_parity`). Both report
the SHA-256 of every delivered float32 RGB frame. A case is "identical" when
every frame's hash is the same. Otherwise both sides' float frames are
compared sample by sample; the case is "close" when no sample differs by more
than --tolerance (in 10-bit codes, default 0.01), else "DIFFERENT".

  python3 cli/tests/parity.py --build build --dpx /scans/dpx --exr /scans/exr \
      --crop /scans/dpx_crop --out /tmp/adr-parity [--cases name,name] [--backend cpu]

--dpx: a 10-bit Cineon DPX film-scan sequence (at least 12 frames);
--exr: a float OpenEXR film-scan sequence; --crop: a smaller crop of a scan for
the auto-recovery cases (the network is slow on a CPU). Results go to
OUT/parity.json and OUT/parity.md.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time


def frames_of(folder):
    out = {}
    for name in sorted(os.listdir(folder)):
        m = re.match(r"^(.*?)(\d+)(\.(dpx|exr))$", name, re.I)
        if m:
            out[int(m.group(2))] = (m.group(1), len(m.group(2)), m.group(3))
    if not out:
        sys.exit(f"no frames in {folder}")
    first = min(out)
    prefix, digits, ext = out[first]
    return os.path.join(folder, f"{prefix}%0{digits}d{ext}"), min(out), max(out)


def write_pgm(path, w, h, pixels):
    with open(path, "wb") as f:
        f.write(b"P5\n%d %d\n255\n" % (w, h))
        f.write(bytes(pixels))


def write_rgba_exr(path, w, h, rgba):
    """Uncompressed float RGBA OpenEXR (channels A, B, G, R)."""
    def attr(name, typ, value):
        return name.encode() + b"\0" + typ.encode() + b"\0" + struct.pack("<i", len(value)) + value
    chans = b"".join(n.encode() + b"\0" + struct.pack("<iBBBBii", 2, 0, 0, 0, 0, 1, 1) for n in "ABGR") + b"\0"
    box = struct.pack("<iiii", 0, 0, w - 1, h - 1)
    header = struct.pack("<ii", 20000630, 2)
    header += attr("channels", "chlist", chans) + attr("compression", "compression", b"\0")
    header += attr("dataWindow", "box2i", box) + attr("displayWindow", "box2i", box)
    header += attr("lineOrder", "lineOrder", b"\0") + attr("pixelAspectRatio", "float", struct.pack("<f", 1))
    header += attr("screenWindowCenter", "v2f", struct.pack("<ff", 0, 0)) + attr("screenWindowWidth", "float", struct.pack("<f", 1))
    header += b"\0"
    table_at = len(header)
    data = bytearray()
    offsets = []
    for y in range(h):
        offsets.append(table_at + 8 * h + len(data))
        line = bytearray()
        for c in (3, 2, 1, 0):  # A B G R
            line += struct.pack("<%df" % w, *[rgba[(y * w + x) * 4 + c] for x in range(w)])
        data += struct.pack("<ii", y, len(line)) + line
    with open(path, "wb") as f:
        f.write(header + b"".join(struct.pack("<Q", o) for o in offsets) + data)


def ellipse_mask(w, h, cx, cy, rx, ry, soft=0.15):
    px = []
    for y in range(h):
        for x in range(w):
            d = ((x + 0.5 - cx) / rx) ** 2 + ((y + 0.5 - cy) / ry) ** 2
            v = 1.0 if d <= 1 - soft else 0.0 if d >= 1 else (1 - d) / soft
            px.append(int(round(v * 255)))
    return px


def read_float_exr(path):
    """RGB float32 samples, top-down and interleaved, of an uncompressed float OpenEXR."""
    data = open(path, "rb").read()
    pos, channels, window = 8, [], None
    while data[pos] != 0:
        end = data.index(b"\0", pos)
        name = data[pos:end].decode()
        tend = data.index(b"\0", end + 1)
        size = struct.unpack_from("<i", data, tend + 1)[0]
        value = data[tend + 5:tend + 5 + size]
        if name == "channels":
            q = 0
            while value[q] != 0:
                e = value.index(b"\0", q)
                channels.append((value[q:e].decode(), struct.unpack_from("<i", value, e + 1)[0]))
                q = e + 17
        elif name == "dataWindow":
            window = struct.unpack("<4i", value)
        elif name == "compression" and value[0] != 0:
            raise ValueError(f"{path}: compressed")
        pos = tend + 5 + size
    if any(t != 2 for _, t in channels):
        raise ValueError(f"{path}: not float")
    w, h = window[2] - window[0] + 1, window[3] - window[1] + 1
    pos += 1 + 8 * h
    order = [c for c, _ in channels]
    plane = {}
    rows = {c: [] for c in order}
    for _ in range(h):
        pos += 8
        for c in order:
            rows[c].append(data[pos:pos + 4 * w])
            pos += 4 * w
    for c in order:
        plane[c] = b"".join(rows[c])
    return w, h, [plane["R"], plane["G"], plane["B"]]


def compare_frames(exr_path, dump_path):
    """Largest difference (10-bit codes), differing samples and samples whose 10-bit code differs."""
    w, h, planes = read_float_exr(exr_path)
    dump = open(dump_path, "rb").read()
    try:
        import numpy as np
        a = np.stack([np.frombuffer(p, "<f4") for p in planes], axis=1).ravel().astype(np.float64)
        b = np.frombuffer(dump, "<f4").astype(np.float64)
        d = np.abs(a - b)
        return float(np.nanmax(d) * 1023), int(np.count_nonzero(a != b)), int(np.count_nonzero(np.rint(a * 1023) != np.rint(b * 1023)))
    except ImportError:
        from array import array
        cli = [array("f", p) for p in planes]
        ref = array("f", dump)
        if sys.byteorder != "little":
            for x in cli + [ref]:
                x.byteswap()
        worst, differ, codes = 0.0, 0, 0
        for k in range(len(ref)):
            x, y = cli[k % 3][k // 3], ref[k]
            if x != y:
                differ += 1
                worst = max(worst, abs(x - y))
                codes += round(x * 1023) != round(y * 1023)
        return worst * 1023, differ, codes


def run(cmd, env):
    t0 = time.time()
    p = subprocess.run(cmd, capture_output=True, text=True, env=env)
    return p, time.time() - t0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", required=True)
    ap.add_argument("--dpx", required=True)
    ap.add_argument("--exr", required=True)
    ap.add_argument("--crop", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--cases", default="")
    ap.add_argument("--backend", default="cpu")
    ap.add_argument("--tolerance", type=float, default=0.01, help="largest difference allowed, in 10-bit codes")
    a = ap.parse_args()
    adr = os.path.join(a.build, "cli", "adr")
    host = os.path.join(a.build, "cli", "adr_plugin_parity")
    plugin = os.path.join(a.build, "AdvancedDirtRemoval.ofx.bundle", "Contents", "Linux-x86-64", "AdvancedDirtRemoval.ofx")
    if sys.platform == "darwin":
        plugin = os.path.join(a.build, "AdvancedDirtRemoval.ofx.bundle", "Contents", "MacOS", "AdvancedDirtRemoval.ofx")
    elif os.name == "nt":
        adr += ".exe"
        host += ".exe"
        plugin = os.path.join(a.build, "AdvancedDirtRemoval.ofx.bundle", "Contents", "Win64", "AdvancedDirtRemoval.ofx")
    os.makedirs(a.out, exist_ok=True)
    model = os.environ.get("ADR_RECOVERY_MODEL") or os.path.join(os.path.dirname(__file__), "..", "..", "ofx", "resources", "recovery-model.bin")
    if not os.path.exists(model):
        model = os.path.join(a.build, "cli", "recovery-model.bin")
    env = dict(os.environ)
    env.update({
        "ADR_BACKEND": a.backend,
        "ADR_RECOVERY_MODEL": os.path.abspath(model),
        "ADR_LOG": os.path.join(a.out, "plugin-log"),
        "ADR_USER_DEFAULTS_DIR": os.path.join(a.out, "plugin-defaults"),
    })
    for k in ("ADR_LOG", "ADR_USER_DEFAULTS_DIR"):
        os.makedirs(env[k], exist_ok=True)

    dpx, d0, d1 = frames_of(a.dpx)
    exr, e0, e1 = frames_of(a.exr)
    crop, c0, c1 = frames_of(a.crop)
    info = json.loads(subprocess.run([adr, "info", "-i", a.dpx], capture_output=True, text=True).stdout)["input"]
    dw, dh = info["width"], info["height"]
    cinfo = json.loads(subprocess.run([adr, "info", "-i", a.crop], capture_output=True, text=True).stdout)["input"]
    cw, ch = cinfo["width"], cinfo["height"]
    work = os.path.join(a.out, "inputs")
    os.makedirs(work, exist_ok=True)

    # Manual masks on two of the four DPX frames.
    t = [d0 + 4, d0 + 5, d0 + 6, d0 + 7]
    boxes = {"frames": {
        str(t[1]): [{"x": 300, "y": 220, "w": 420, "h": 300}, {"x": 1500, "y": 900, "w": 260, "h": 180, "softness": 0.3}],
        str(t[2]): [{"x": 1000, "y": 600, "w": 500, "h": 400, "opacity": 0.75},
                    {"points": [[200, 1300], [600, 1350], [900, 1250]], "diameter": 60}],
    }}
    boxes_path = os.path.join(work, "boxes.json")
    json.dump(boxes, open(boxes_path, "w"), indent=1)
    masks = os.path.join(work, "masks")
    os.makedirs(masks, exist_ok=True)
    for f, (cx, cy) in ((t[1], (800, 600)), (t[2], (1500, 1000))):
        write_pgm(os.path.join(masks, "m.%08d.pgm" % f), dw, dh, ellipse_mask(dw, dh, cx, cy, 500, 350))
    # Recovery mask for the crop: white (give back) and black (keep the repair) RGBA strokes.
    rmasks = os.path.join(work, "rmasks")
    os.makedirs(rmasks, exist_ok=True)
    ct = [c0 + 4, c0 + 5]
    for f in ct:
        rgba = [0.0] * (cw * ch * 4)
        for y in range(ch):
            for x in range(cw):
                k = (y * cw + x) * 4
                if 100 <= x < 500 and 100 <= y < 400:
                    rgba[k:k + 4] = [1, 1, 1, 1]   # white: original back
                elif 600 <= x < 900 and 300 <= y < 600:
                    rgba[k:k + 4] = [0, 0, 0, 1]   # black: keep the repair over the matte
        write_rgba_exr(os.path.join(rmasks, "r.%04d.exr" % f), cw, ch, rgba)

    def rng(frames):
        return f"{frames[0]}-{frames[-1]}"

    dpx_clip = f"{d0}-{d1}"
    exr_clip = f"{e0}-{e1}"
    crop_clip = f"{c0}-{c1}"
    every = {"analyse": 1, "remove_dark": 1, "remove_light": 0, "sensitivity": 0.9, "extra_sensitivity": 1,
             "analysis_detail": 0.3, "limit_spot_size": 1, "largest_spot": 40, "repair_amount": 1.5,
             "blend_repairs": 0, "motion_guard": 0.5, "shot_changes": 2, "shot_guard": 0.5, "flash_guard": 1}
    cases = [
        dict(name="dpx-defaults", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls={}),
        dict(name="dpx-cineon-sens0.9", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls={"encoding": 1, "sensitivity": 0.9}),
        dict(name="dpx-every-control", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls=every),
        dict(name="dpx-cineon-extended-dark-only", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t,
             controls={"encoding": 1, "remove_light": 0, "motion_guard": 0.1, "shot_changes": 0, "blend_amount": 0.8}),
        dict(name="dpx-seek-two-passes", input=dpx, folder=a.dpx, clip=dpx_clip, frames=[d0 + 2, d0 + 15], controls={"encoding": 1}),
        dict(name="dpx-warmup-from-clip-start", input=dpx, folder=a.dpx, clip=dpx_clip, frames=[d0 + 0, d0 + 1, d0 + 2], controls={},
             cli=["--warmup", "all"]),
        dict(name="dpx-red-difference", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t[:2], controls={"view": 1, "red_intensity": 12, "red_opacity": 0.6, "gray_background": 0.5, "difference_threshold": 0.2}),
        dict(name="dpx-true-difference", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t[:2], controls={"view": 2, "difference_gain": 10}),
        dict(name="dpx-spanish-boxes-resolve", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls={"mask_mode": 1, "encoding": 1},
             cli=["--boxes", boxes_path], host="resolve", strokes=True),
        dict(name="dpx-recovery-boxes-resolve", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls={"encoding": 1},
             cli=["--boxes", boxes_path], host="resolve", strokes=True),
        dict(name="dpx-spanish-mask-sequence", input=dpx, folder=a.dpx, clip=dpx_clip, frames=t, controls={"mask_mode": 1},
             cli=["--mask", os.path.join(masks, "m.%08d.pgm")], hostargs=["--mask", os.path.join(masks, "m.%08d.pgm")]),
        dict(name="exr-defaults", input=exr, folder=a.exr, clip=exr_clip, frames=[e0 + 4, e0 + 5, e0 + 6], controls={}),
        dict(name="exr-cineon-every-control", input=exr, folder=a.exr, clip=exr_clip, frames=[e0 + 4, e0 + 5], controls=dict(every, encoding=1)),
        dict(name="crop-auto-recovery", input=crop, folder=a.crop, clip=crop_clip, frames=ct, controls={"auto_recovery": 1}),
        dict(name="crop-auto-recovery-cineon-0.95", input=crop, folder=a.crop, clip=crop_clip, frames=ct,
             controls={"auto_recovery": 1, "encoding": 1, "recovery_confidence": 0.95}),
        dict(name="crop-auto-recovery-matte-view", input=crop, folder=a.crop, clip=crop_clip, frames=ct[:1],
             controls={"auto_recovery": 1, "view": 3}),
        dict(name="crop-auto-recovery-rgba-mask", input=crop, folder=a.crop, clip=crop_clip, frames=ct,
             controls={"auto_recovery": 1}, cli=["--mask", os.path.join(rmasks, "r.%04d.exr")],
             hostargs=["--mask", os.path.join(rmasks, "r.%04d.exr")]),
    ]
    wanted = set(filter(None, a.cases.split(",")))
    results = []
    for case in cases:
        if wanted and case["name"] not in wanted:
            continue
        name = case["name"]
        out = os.path.join(a.out, name)
        os.makedirs(out, exist_ok=True)
        frames = ",".join(str(f) for f in case["frames"])
        sets = []
        for k, v in case["controls"].items():
            sets += ["--set", f"{k}={v}"]
        summary = os.path.join(out, "cli.json")
        cli = [adr, "clean", "-q", "-i", case["folder"], "-o", os.path.join(out, "frames"), "--overwrite", "--frames", frames,
               "--clip", case["clip"], "--backend", a.backend, "--json", summary] + sets + case.get("cli", [])
        if case.get("strokes"):
            cli += ["--export-strokes", os.path.join(out, "strokes.txt")]
        p, cli_s = run(cli, env)
        record = dict(case=name, frames=case["frames"], controls=case["controls"], cli_exit=p.returncode, cli_seconds=round(cli_s, 1))
        if p.returncode:
            record.update(result="cli failed", detail=p.stderr[-2000:])
            results.append(record)
            print(name, "CLI FAILED", p.stderr[-500:], flush=True)
            continue
        cli_json = json.load(open(summary))
        cli_hash = {f["frame"]: f.get("output_sha256") for f in cli_json["frames"]}
        dumps = os.path.join(out, "plugin-frames")
        os.makedirs(dumps, exist_ok=True)
        hostcmd = [host, "--plugin", plugin, "--input", case["input"], "--clip", case["clip"], "--frames", frames,
                   "--host", case.get("host", "nuke"), "--recovery-folder", os.path.join(out, "plugin-mattes"),
                   "--dump", dumps] + sets
        hostcmd += case.get("hostargs", [])
        if case.get("strokes"):
            hostcmd += ["--paint", os.path.join(out, "strokes.txt")]
        q, host_s = run(hostcmd, env)
        record.update(plugin_exit=q.returncode, plugin_seconds=round(host_s, 1))
        if q.returncode:
            record.update(result="plugin failed", detail=q.stderr[-2000:])
            results.append(record)
            print(name, "PLUGIN FAILED", q.stderr[-500:], flush=True)
            continue
        plug_hash = {f["frame"]: f["output_sha256"] for f in json.loads(q.stdout)["frames"]}
        same = [f for f in case["frames"] if cli_hash.get(f) == plug_hash.get(f)]
        result = "identical" if len(same) == len(case["frames"]) else "DIFFERENT"
        if result != "identical":
            # Measure the difference: the same frames again from adr as float OpenEXR.
            floats = os.path.join(out, "float-frames")
            fsummary = os.path.join(out, "cli-float.json")
            fcli = list(cli)
            if "--export-strokes" in fcli:
                k = fcli.index("--export-strokes")
                del fcli[k:k + 2]
            fcli[fcli.index("-o") + 1] = floats
            fcli[fcli.index("--json") + 1] = fsummary
            fcli += ["--format", "exr", "--exr-type", "float", "--exr-compression", "none"]
            fp, _ = run(fcli, env)
            diffs = {}
            if fp.returncode == 0:
                for fr in json.load(open(fsummary))["frames"]:
                    if fr.get("output_sha256") != cli_hash.get(fr["frame"]):
                        diffs = None
                        break
                    worst, differ, codes = compare_frames(fr["output"], os.path.join(dumps, f"plugin-{fr['frame']}.f32"))
                    diffs[str(fr["frame"])] = dict(max_codes=worst, differing_samples=differ, differing_10bit_codes=codes)
            if diffs:
                worst = max(d["max_codes"] for d in diffs.values())
                record.update(differences=diffs, max_difference_codes=worst)
                if worst <= a.tolerance:
                    result = "close"
        for name_ in os.listdir(dumps):
            os.remove(os.path.join(dumps, name_))
        record.update(
            identical=len(same), total=len(case["frames"]),
            result=result,
            hashes={str(f): dict(cli=cli_hash.get(f), plugin=plug_hash.get(f)) for f in case["frames"]},
            stats={str(f["frame"]): {k: f.get(k) for k in ("route", "changed_pixels", "repaired_pixels", "mask_pixels", "spots_scored", "recovery_matte_pixels")}
                   for f in cli_json["frames"]},
            backend=cli_json.get("backend"))
        results.append(record)
        worst = f", max {record['max_difference_codes']:.2g} codes" if "max_difference_codes" in record else ""
        print(f"{name}: {record['result']} ({len(same)}/{len(case['frames'])} frames identical{worst}), cli {cli_s:.0f}s, plugin {host_s:.0f}s", flush=True)
        json.dump(results, open(os.path.join(a.out, "parity.json"), "w"), indent=1)
    json.dump(results, open(os.path.join(a.out, "parity.json"), "w"), indent=1)
    with open(os.path.join(a.out, "parity.md"), "w") as md:
        md.write("| Case | Frames | Controls | Result |\n| --- | --- | --- | --- |\n")
        for r in results:
            ctl = ", ".join(f"{k}={v}" for k, v in r["controls"].items()) or "defaults"
            detail = f" ({r['identical']}/{r['total']} identical" if "identical" in r else ""
            if "max_difference_codes" in r:
                detail += f", max {r['max_difference_codes']:.2g} of a 10-bit code"
            md.write(f"| {r['case']} | {len(r['frames'])} | {ctl} | {r['result']}" + (detail + ")" if detail else "") + " |\n")
    bad = [r for r in results if r["result"] not in ("identical", "close")]
    close = [r for r in results if r["result"] == "close"]
    print(f"{len(results) - len(bad) - len(close)}/{len(results)} cases identical, {len(close)} close (within {a.tolerance} of a 10-bit code)")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
