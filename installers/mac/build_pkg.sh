#!/bin/bash
set -euo pipefail

# Build the macOS installer for the Advanced Dirt Removal OFX effect (/Library/OFX/Plugins)
# and, when the bundle carries the dirt detection model, the command-line tool archive.
#   bash installers/mac/build_pkg.sh [version] [path/to/AdvancedDirtRemoval.ofx.bundle]
# Without a bundle path it builds a universal Release bundle with CMake first; the
# dirt detection model is packed when build/models/figue-model.bin exists.
# ADR_CLI_PROGRAM names the adr program to package (default: cli/adr next to the bundle).
# Set ADR_PKG_SIGN_IDENTITY to a "Developer ID Installer" identity to sign.

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="$REPO_ROOT/installers/mac/build"
# Stage on a local temporary volume: some synced or network volumes keep
# extended attributes as ._ files, which would end up in the package.
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/adr-pkg.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT
PAYLOAD_DIR="$BUILD_DIR/payload"
SCRIPTS_DIR="$REPO_ROOT/installers/mac/scripts"
RESOURCES_DIR="$REPO_ROOT/installers/mac"
PKG_ID="com.fabiocolor.AdvancedDirtRemoval"
VERSION="${1:-2.0.0}"
BUNDLE="${2:-}"
BUNDLE_NAME="AdvancedDirtRemoval.ofx.bundle"


if [ -z "$BUNDLE" ]; then
  MODEL=()
  if [ -f "$REPO_ROOT/build/models/figue-model.bin" ]; then
    MODEL+=(-DADR_FIGUE_MODEL_FILE="$REPO_ROOT/build/models/figue-model.bin")
  fi
  if [ -f "$REPO_ROOT/build/models/ringo-r23m.bin" ]; then
    MODEL+=(-DADR_RECOVERY_MODEL_FILE="$REPO_ROOT/build/models/ringo-r23m.bin" -DADR_RECOVERY_MODEL_JSON="$REPO_ROOT/ofx/resources/ringo-r23m.json")
  fi
  cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build/release-macos" -DCMAKE_BUILD_TYPE=Release -DADR_WITH_OPENCL=ON \
    -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" ${MODEL[@]+"${MODEL[@]}"}
  cmake --build "$REPO_ROOT/build/release-macos" --config Release --parallel
  BUNDLE="$REPO_ROOT/build/release-macos/$BUNDLE_NAME"
fi
[ -d "$BUNDLE" ] || { echo "Bundle not found: $BUNDLE" >&2; exit 1; }
codesign --verify --deep --strict "$BUNDLE"

mkdir -p "$PAYLOAD_DIR/Library/OFX/Plugins"
ditto "$BUNDLE" "$PAYLOAD_DIR/Library/OFX/Plugins/$BUNDLE_NAME"
# No extended attributes in the payload (they would become ._ files).
xattr -cr "$PAYLOAD_DIR"
codesign --verify --deep --strict "$PAYLOAD_DIR/Library/OFX/Plugins/$BUNDLE_NAME"

# Ensure installer scripts are executable Unix text files.
mkdir -p "$BUILD_DIR/scripts"
for script in preinstall postinstall; do
  perl -pe 's/\r$//' "$SCRIPTS_DIR/$script" > "$BUILD_DIR/scripts/$script"
  chmod +x "$BUILD_DIR/scripts/$script"
done
SCRIPTS_DIR="$BUILD_DIR/scripts"

# Install the bundle exactly at /Library/OFX/Plugins: never "upgrade" a bundle
# with the same identifier found elsewhere on the disk.
COMPONENTS="$BUILD_DIR/components.plist"
pkgbuild --analyze --root "$PAYLOAD_DIR" "$COMPONENTS"
for key in BundleIsRelocatable BundleIsVersionChecked; do
  /usr/libexec/PlistBuddy -c "Delete :0:$key" "$COMPONENTS" >/dev/null 2>&1 || true
  /usr/libexec/PlistBuddy -c "Add :0:$key bool false" "$COMPONENTS"
done

pkgbuild \
  --root "$PAYLOAD_DIR" \
  --component-plist "$COMPONENTS" \
  --identifier "$PKG_ID" \
  --version "$VERSION" \
  --scripts "$SCRIPTS_DIR" \
  "$BUILD_DIR/AdvancedDirtRemoval-component.pkg"

DIST_FILE="$BUILD_DIR/distribution.xml"
sed -E "s/version=\"[0-9]+\\.[0-9]+\\.[0-9]+\"/version=\"$VERSION\"/" "$RESOURCES_DIR/distribution.xml" > "$DIST_FILE"

SIGN=()
if [ -n "${ADR_PKG_SIGN_IDENTITY:-}" ]; then SIGN=(--sign "$ADR_PKG_SIGN_IDENTITY"); fi
productbuild \
  --distribution "$DIST_FILE" \
  --resources "$RESOURCES_DIR" \
  --package-path "$BUILD_DIR" \
  ${SIGN[@]+"${SIGN[@]}"} \
  "$BUILD_DIR/AdvancedDirtRemoval-$VERSION.pkg"

mkdir -p "$OUT_DIR"
cp "$BUILD_DIR/AdvancedDirtRemoval-$VERSION.pkg" "$OUT_DIR/"
echo "Built: $OUT_DIR/AdvancedDirtRemoval-$VERSION.pkg"

# Command-line tool archive: the universal adr program with both models.
CLI="${ADR_CLI_PROGRAM:-$(dirname "$BUNDLE")/cli/adr}"
RES="$BUNDLE/Contents/Resources"
if [ -x "$CLI" ] && [ -f "$RES/figue-model.bin" ]; then
  ARCHS="$(lipo -archs "$CLI")"
  case " $ARCHS " in *" arm64 "*) ;; *) echo "CLI missing arm64 slice ($ARCHS)" >&2; exit 1 ;; esac
  case " $ARCHS " in *" x86_64 "*) ;; *) echo "CLI missing x86_64 slice ($ARCHS)" >&2; exit 1 ;; esac
  # Releases are unsigned; an ad-hoc signature is still required on Apple silicon.
  codesign --verify "$CLI" 2>/dev/null || codesign --force --sign - "$CLI"
  rm -f "$OUT_DIR/adr-cli-$VERSION-macos-universal.tar.gz"
  python3 "$REPO_ROOT/tools/package_cli.py" --version "$VERSION" --platform macos-universal --program "$CLI" \
    --recovery-model "$RES/recovery-model.bin" --dirt-model "$RES/figue-model.bin" --output-dir "$OUT_DIR"
else
  echo "Command-line tool archive skipped: needs $CLI and the dirt detection model in the bundle" >&2
fi
