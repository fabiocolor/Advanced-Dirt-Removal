#!/bin/sh
# adr, copied away from the build and called by name through a link on the PATH,
# finds the recovery-model.bin next to the real program.
#   sh cli/tests/on_path.sh build/cli/adr
set -eu
ADR=$1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir "$T/app" "$T/bin" "$T/in"
cp "$ADR" "$T/app/adr"
cp "$(dirname "$ADR")/recovery-model.bin" "$T/app/"
ln -s "$T/app/adr" "$T/bin/adr"
# A 256x256 10-bit RGB DPX frame: only the header fields adr reads, black picture.
python3 - "$T/in/f.0001.dpx" <<'PY'
import struct, sys
h = bytearray(2048)
h[0:4] = b"SDPX"
struct.pack_into(">I", h, 4, 2048)
h[8:12] = b"V1.0"
struct.pack_into(">I", h, 16, 2048 + 256 * 256 * 4)
struct.pack_into(">HHII", h, 768, 0, 1, 256, 256)
h[800] = 50                                  # RGB
h[803] = 10                                  # bits
struct.pack_into(">HHI", h, 804, 1, 0, 2048) # filled, method A; no RLE; offset
open(sys.argv[1], "wb").write(bytes(h) + bytes(256 * 256 * 4))
PY
cd "$T"
env -u ADR_RECOVERY_MODEL PATH="$T/bin:$PATH" adr clean -i "$T/in" -o "$T/out" --auto-recovery on \
  --dry-run --quiet --json "$T/plan.json"
grep -q "$T/app/recovery-model.bin" "$T/plan.json" || { echo "wrong model:"; grep recovery-model "$T/plan.json"; exit 1; }
