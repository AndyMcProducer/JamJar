#!/usr/bin/env bash
# Builds the JamJar macOS installer: one .pkg with three choices,
#   JamJar.app        -> /Applications
#   JamJar.vst3       -> /Library/Audio/Plug-Ins/VST3
#   JamJar.component  -> /Library/Audio/Plug-Ins/Components (Audio Unit)
#
# Usage: build-pkg.sh <version> <build-dir> <output-dir>
#   <build-dir> is the CMake build tree holding NINJAMCompanion_artefacts and
#   JamJarPlugin_artefacts (Release).
#
# The package is unsigned unless PKG_SIGN_IDENTITY names a "Developer ID
# Installer" identity in the keychain; unsigned packages open with
# right-click > Open (Gatekeeper warns about an unidentified developer).
set -euo pipefail

VERSION="${1:?version}"
BUILD_DIR="${2:?build dir}"
OUT_DIR="${3:?output dir}"
HERE="$(cd "$(dirname "$0")" && pwd)"

APP="$BUILD_DIR/NINJAMCompanion_artefacts/Release/JamJar.app"
VST3="$BUILD_DIR/JamJarPlugin_artefacts/Release/VST3/JamJar.vst3"
AU="$BUILD_DIR/JamJarPlugin_artefacts/Release/AU/JamJar.component"
for path in "$APP" "$VST3" "$AU"; do
  [ -e "$path" ] || { echo "missing: $path" >&2; exit 1; }
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$OUT_DIR"

# One payload root per component, laid out as it should land on disk.
stage() {  # <name> <source bundle> <install dir>
  local root="$WORK/root-$1"
  mkdir -p "$root$3"
  ditto "$2" "$root$3/$(basename "$2")"
  echo "$root"
}

APP_ROOT="$(stage app "$APP" /Applications)"
VST3_ROOT="$(stage vst3 "$VST3" /Library/Audio/Plug-Ins/VST3)"
AU_ROOT="$(stage au "$AU" /Library/Audio/Plug-Ins/Components)"

# Bundles must not be relocated by Installer if an older copy sits elsewhere.
for name in app vst3 au; do
  pkgbuild --analyze --root "$WORK/root-$name" "$WORK/$name.plist"
  plutil -replace 0.BundleIsRelocatable -bool NO "$WORK/$name.plist"
done

pkgbuild --root "$APP_ROOT"  --component-plist "$WORK/app.plist" \
  --identifier com.jamjar.app  --version "$VERSION" --install-location / "$WORK/JamJar-app.pkg"
pkgbuild --root "$VST3_ROOT" --component-plist "$WORK/vst3.plist" \
  --identifier com.jamjar.vst3 --version "$VERSION" --install-location / "$WORK/JamJar-vst3.pkg"
pkgbuild --root "$AU_ROOT"   --component-plist "$WORK/au.plist" \
  --identifier com.jamjar.au   --version "$VERSION" --install-location / "$WORK/JamJar-au.pkg"

sed "s/@VERSION@/$VERSION/g" "$HERE/distribution.xml" > "$WORK/distribution.xml"

SIGN_ARGS=()
if [ -n "${PKG_SIGN_IDENTITY:-}" ]; then
  SIGN_ARGS=(--sign "$PKG_SIGN_IDENTITY")
fi

productbuild --distribution "$WORK/distribution.xml" --package-path "$WORK" \
  "${SIGN_ARGS[@]+"${SIGN_ARGS[@]}"}" \
  "$OUT_DIR/JamJar-$VERSION-macos-installer.pkg"

echo "built $OUT_DIR/JamJar-$VERSION-macos-installer.pkg"
