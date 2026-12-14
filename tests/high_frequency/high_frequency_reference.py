#!/usr/bin/env python3
"""Reference implementation of the Fabiocolor High frequency view (spec v1).

out = 0.5 + (x - G_sigma * x) * gain, per channel, on the picture's code values.
G_sigma: separable Gaussian, w(t) = exp(-t^2 / (2 sigma^2)) for |t| <= r,
r = max(1, ceil(3 sigma)), normalised to sum 1, edges clamped (replicate).
Values are not clamped here; displays clamp to 0..1.

Run with no arguments to write high_frequency_golden.json (test fixture shared
by ADR and the Experiment Review Hub). Pure Python, float64.
"""
import json, math, sys

SIGMA_DEFAULT, SIGMA_MIN, SIGMA_MAX = 6.0, 0.5, 50.0
GAIN_DEFAULT, GAIN_MIN, GAIN_MAX = 4.0, 0.0, 20.0


def weights(sigma):
    sigma = max(float(sigma), 1e-3)
    r = max(1, math.ceil(3 * sigma))
    w = [math.exp(-0.5 * t * t / (sigma * sigma)) for t in range(r + 1)]
    total = w[0] + 2 * sum(w[1:])
    return [v / total for v in w]


def high_frequency(rgb, w, h, sigma, gain):
    """rgb: flat list, row-major, 3 values per pixel, top row first."""
    k = weights(sigma)
    r = len(k) - 1
    at = lambda x, y, c: rgb[(y * w + x) * 3 + c]
    horiz = [0.0] * len(rgb)
    for y in range(h):
        for x in range(w):
            for c in range(3):
                horiz[(y * w + x) * 3 + c] = sum(
                    k[abs(t)] * at(min(w - 1, max(0, x + t)), y, c) for t in range(-r, r + 1))
    out = [0.0] * len(rgb)
    for y in range(h):
        for x in range(w):
            for c in range(3):
                blur = sum(k[abs(t)] * horiz[(min(h - 1, max(0, y + t)) * w + x) * 3 + c]
                           for t in range(-r, r + 1))
                out[(y * w + x) * 3 + c] = 0.5 + (at(x, y, c) - blur) * gain
    return out


def fixture(w=17, h=11):
    """Deterministic picture: 8-bit-representable grain, a ramp, an edge, a dark speck, a bright line."""
    state = 12345
    rgb = []
    for y in range(h):
        for x in range(w):
            for c in range(3):
                state = (1103515245 * state + 12345) % (1 << 31)
                v = 90 + 40 * (x >= 9) + 3 * c + x + (state >> 16) % 9 - 4
                if (x, y) == (4, 5): v = 20 + c          # dark speck
                if x == 13 and 2 <= y <= 8: v = 230      # bright scratch line
                rgb.append(v / 255.0)
    return rgb, w, h


def main():
    rgb, w, h = fixture()
    cases = []
    for sigma, gain in [(6, 4), (1, 4), (0.5, 20), (2.5, 1), (50, 4)]:
        cases.append({"sigma": sigma, "gain": gain, "radius": len(weights(sigma)) - 1,
                      "output": [round(v, 9) for v in high_frequency(rgb, w, h, sigma, gain)]})
    doc = {"spec": "fabiocolor-high-frequency-view.v1",
           "definition": "out = 0.5 + (x - gaussian(x, sigma)) * gain per channel; separable, r = max(1, ceil(3 sigma)), weights exp(-t^2/(2 sigma^2)) normalised, edges clamped; unclamped",
           "tolerance": 1e-4, "width": w, "height": h, "layout": "row-major RGB, top row first, code values 0..1",
           "input": [round(v, 9) for v in rgb], "cases": cases}
    path = sys.argv[1] if len(sys.argv) > 1 else "high_frequency_golden.json"
    with open(path, "w") as f:
        json.dump(doc, f, separators=(",", ":"))
    print(path, len(doc["input"]), [c["radius"] for c in cases])


if __name__ == "__main__":
    main()
