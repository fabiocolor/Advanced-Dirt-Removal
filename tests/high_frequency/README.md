# High frequency view conformance fixture

The **High frequency** view (plugin view, `adr clean --view high_frequency`,
`adr high-frequency`) follows the Fabiocolor *High frequency view* spec v1
(`High_Frequency_View_Spec.md`, kept in the Fabiocolor research notes with the
Experiment Review Hub, which shows the same view):

    out = 0.5 + (x - G_sigma(x)) * gain   per channel, on the picture's code values

`G_sigma` is a separable Gaussian, weights `exp(-t^2 / (2 sigma^2))` for
`|t| <= r`, `r = max(1, ceil(3 sigma))`, normalised to sum 1, edges clamped.
Unclamped; displays clamp to 0..1. Sigma 0.5 to 50 (default 6) in
full-resolution pixels, gain 0 to 20 (default 4).

- `high_frequency_reference.py`: the spec's reference implementation (pure
  Python, float64). Run it to regenerate the fixture.
- `high_frequency_golden.json`: a 17x11 RGB picture and the expected output for
  five sigma/gain pairs. Every implementation must match within 1e-4.

`engine/tests/high_frequency_test.cpp` (CTest `adr_high_frequency`) checks the
engine's `adr_high_frequency` against this file. Copies of the spec's files
must not be edited here: change the spec, bump its version, regenerate and
update every implementation together.
