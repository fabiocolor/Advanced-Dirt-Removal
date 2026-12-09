#!/usr/bin/env python3
"""Pack Figue's promoted detector and filter for the ADR native U-Net.

Usage: convert_figue_models.py detector.pt filter.pt figue-model.bin
Training checkpoints are read on the build machine. Resolve uses only the
packed bundle resource and does not need Python or PyTorch.
"""
import argparse
import hashlib
import struct
from pathlib import Path

import numpy as np
import torch


MODELS = (
    ("detector", "1dc1cc81996208171e4726476219bbf2633ce77f6694a320c5ada92ffba41846"),
    ("filter", "3a28843d2cbc2dc80ed788661f6351a6340fbd99356ca0ad96f8bffd2ecbb2ca"),
)


def model_bytes(path, expected):
    if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
        raise ValueError(f"Unexpected Figue checkpoint hash for {path.name}")
    state = torch.load(path, map_location="cpu", weights_only=True)
    for level in ("e1", "e2", "e3", "e4", "b", "d4", "d3", "d2", "d1"):
        for conv, bn in ((0, 1), (3, 4)):
            weight = state[f"{level}.{conv}.weight"].double()
            bias = state[f"{level}.{conv}.bias"].double()
            gain, offset, mean, variance = [
                state[f"{level}.{bn}.{key}"].double()
                for key in ("weight", "bias", "running_mean", "running_var")
            ]
            scale = gain / torch.sqrt(variance + 1e-5)
            yield np.asarray(weight * scale[:, None, None, None], dtype="<f4").tobytes()
            yield np.asarray((bias - mean) * scale + offset, dtype="<f4").tobytes()
    for key in ("out.weight", "out.bias"):
        yield np.asarray(state[key], dtype="<f4").tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name, _ in MODELS:
        parser.add_argument(name, type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = [b"ADRFG001", struct.pack("<I", len(MODELS))]
    for name, digest in MODELS:
        data.extend(model_bytes(getattr(args, name), digest))
    args.output.write_bytes(b"".join(data))


if __name__ == "__main__":
    main()
