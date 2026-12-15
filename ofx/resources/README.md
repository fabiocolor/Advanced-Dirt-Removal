# Auto-recovery model weights

`recovery-model.bin` holds the weights of the auto-recovery model.

**They are not under the MIT licence of the source code.** They are under
CC BY-NC 4.0, for non-commercial use only. See [WEIGHTS_LICENSE](../../WEIGHTS_LICENSE).

| Weights version | SHA-256 |
| --- | --- |
| 2.0.0 | `cce1862ab5bd04f85d7c572c15c4fff538fadd54ba713d29e48be908882da158` |
| 2.1.0 | `1ba9c7080cc7dd37ac5fb5406a282f0ee0838df801b9d9e35ecfada4432f7163` |
| 2.2.0 (auto recovery) | `f1e0b7a672ca855754daeef0230ff72918260996e07e7484d436b8b1b7120532` |
| 2.2.0 (dirt detection) | `a9ff7c3d437b0bf8020e564780936a4b375eb630223356e9f9d083405d7b34f4` |

The weights are versioned per release. A new version gets a new row here and
in WEIGHTS_LICENSE.

`ringo-r23m.json` records the Ringo recovery model, which a build can bundle
with `ADR_RECOVERY_MODEL_FILE` (see [BUILD.md](../../docs/BUILD.md)). Its
weights are not in this repository.

Commercial licensing available — contact Fabio.
