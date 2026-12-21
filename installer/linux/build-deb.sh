#!/usr/bin/env bash
# Builds the JamJar Debian/Ubuntu package:
#   app (JamJar + web/)  -> /opt/jamjar, launcher /usr/bin/jamjar
#   desktop entry + icon -> /usr/share/applications, /usr/share/icons
#   JamJar.vst3          -> /usr/lib/vst3 (system VST3 folder every Linux host scans)
#
# Usage: build-deb.sh <version> <build-dir> <output-dir> <repo-root>
set -euo pipefail

VERSION="${1:?version}"
BUILD_DIR="${2:?build dir}"
OUT_DIR="${3:?output dir}"
REPO="${4:?repo root}"

APP_DIR="$BUILD_DIR/NINJAMCompanion_artefacts/Release"
VST3="$BUILD_DIR/JamJarPlugin_artefacts/Release/VST3/JamJar.vst3"
for path in "$APP_DIR/JamJar" "$APP_DIR/web" "$VST3"; do
  [ -e "$path" ] || { echo "missing: $path" >&2; exit 1; }
done

# Debian versions must start with a digit: v0.2.0 -> 0.2.0.
DEB_VERSION="${VERSION#v}"
ARCH="$(dpkg --print-architecture)"
PKG="$(mktemp -d)/jamjar_${DEB_VERSION}_${ARCH}"
trap 'rm -rf "$(dirname "$PKG")"' EXIT

install -d "$PKG/opt/jamjar" "$PKG/usr/bin" "$PKG/usr/lib/vst3" \
  "$PKG/usr/share/applications" "$PKG/usr/share/icons/hicolor/256x256/apps" \
  "$PKG/DEBIAN"
install -m 0755 "$APP_DIR/JamJar" "$PKG/opt/jamjar/JamJar"
cp -R "$APP_DIR/web" "$PKG/opt/jamjar/web"
cp -R "$VST3" "$PKG/usr/lib/vst3/"
# The app finds web/ beside its real path, so launch it via its full path.
ln -s /opt/jamjar/JamJar "$PKG/usr/bin/jamjar"
install -m 0644 "$REPO/assets/JamJarIcon-256.png" \
  "$PKG/usr/share/icons/hicolor/256x256/apps/jamjar.png"

cat > "$PKG/usr/share/applications/jamjar.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=JamJar
Comment=Jam online over NINJAM, Jamulus, SonoBus and JamJar rooms
Exec=/opt/jamjar/JamJar
Icon=jamjar
Terminal=false
Categories=AudioVideo;Audio;Music;
EOF

INSTALLED_KB="$(du -sk "$PKG" | cut -f1)"
cat > "$PKG/DEBIAN/control" <<EOF
Package: jamjar
Version: $DEB_VERSION
Section: sound
Priority: optional
Architecture: $ARCH
Installed-Size: $INSTALLED_KB
Maintainer: JamJar <noreply@users.noreply.github.com>
Depends: libc6 (>= 2.35), libstdc++6 (>= 12), libasound2t64 | libasound2, libgtk-3-0t64 | libgtk-3-0, libwebkit2gtk-4.1-0, libcurl4t64 | libcurl4, libssl3t64 | libssl3, libfreetype6, libfontconfig1
Description: Online jamming app with VST3 plugin
 JamJar joins NINJAM, Jamulus, SonoBus and JamJar rooms from one app.
 This package installs the standalone app and the JamJar VST3 plugin.
EOF

mkdir -p "$OUT_DIR"
dpkg-deb --root-owner-group --build "$PKG" "$OUT_DIR/JamJar-${DEB_VERSION}-linux-x64.deb"
echo "built $OUT_DIR/JamJar-${DEB_VERSION}-linux-x64.deb"
