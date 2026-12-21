#!/bin/sh
# Build the Linux x86-64 release tarball (OFX bundle, licence and install.sh) and,
# when the bundle carries the dirt detection model, the command-line tool archive.
#   sh installers/linux/build_tarball.sh [version] [cmake options...]
# Example: sh installers/linux/build_tarball.sh 2.0.0 -DADR_WITH_CUDA=ON -DADR_WITH_OPENCL=ON
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
VERSION=${1:-2.0.0}
[ $# -gt 0 ] && shift
BUILD="$ROOT/build/release-linux"
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$BUILD" --parallel
NAME="AdvancedDirtRemoval-$VERSION-linux-x86_64"
STAGE="$BUILD/$NAME"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -R "$BUILD/AdvancedDirtRemoval.ofx.bundle" "$STAGE/"
cp "$ROOT/LICENSE" "$STAGE/"
cp "$ROOT/WEIGHTS_LICENSE" "$STAGE/"
cp "$ROOT/installers/linux/install.sh" "$STAGE/"
# The packed modes are the installed modes (install.sh copies them as root), so they must not
# depend on the umask the source was checked out with.
chmod -R u+rwX,go+rX,go-w "$STAGE"
chmod 755 "$STAGE/install.sh"
mkdir -p "$ROOT/installers/linux/build"
tar -C "$BUILD" -czf "$ROOT/installers/linux/build/$NAME.tar.gz" "$NAME"
echo "Built: $ROOT/installers/linux/build/$NAME.tar.gz"
RES="$BUILD/AdvancedDirtRemoval.ofx.bundle/Contents/Resources"
if [ -x "$BUILD/cli/adr" ] && [ -f "$RES/figue-model.bin" ]; then
  rm -f "$ROOT/installers/linux/build/adr-cli-$VERSION-linux-x86_64.tar.gz"
  python3 "$ROOT/tools/package_cli.py" --version "$VERSION" --platform linux-x86_64 --program "$BUILD/cli/adr" \
    --recovery-model "$RES/recovery-model.bin" --dirt-model "$RES/figue-model.bin" --output-dir "$ROOT/installers/linux/build"
else
  echo "Command-line tool archive skipped: build with -DADR_BUILD_CLI=ON and -DADR_FIGUE_MODEL_FILE=..." >&2
fi
