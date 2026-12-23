#!/bin/bash
# Builds build/dist/Phalanx-<version>-linux-x86_64.AppImage from the folder scripts/package_linux.sh staged (build/dist/<name>/):
# the same files, plus AppRun, a .desktop file and the icon. recomplauncher.json is at its root, where RecompLauncher reads it.
#
# RecompLauncher never runs an AppImage: it unpacks it and starts AppRun from a plain folder, without APPIMAGE set. So AppRun only
# starts the program next to it; the program finds its files from its own folder and its libraries through RUNPATH $ORIGIN/lib.
#
#   scripts/package_appimage.sh              version = $VERSION, else the VERSION file; tools from scripts/fetch_appimagetool.sh
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${VERSION:-$(tr -d '[:space:]' < VERSION)}"
ARCH="${ARCH:-$(uname -m)}"
BUILD="${BUILD:-build}"
NAME="Phalanx-$VERSION-linux-$ARCH"
DIST="$BUILD/dist"
STAGE="$DIST/$NAME"
[ -x "$STAGE/phalanx" ] || { echo "ERROR: $STAGE/phalanx is missing: run scripts/package_linux.sh first" >&2; exit 1; }
TOOLS=$(scripts/fetch_appimagetool.sh)

APPDIR="$BUILD/appimage/$NAME.AppDir"
rm -rf "$APPDIR" "$DIST/$NAME.AppImage"
mkdir -p "$(dirname "$APPDIR")"
cp -a "$STAGE" "$APPDIR"
cat > "$APPDIR/AppRun" <<'RUN'
#!/bin/sh
# The program and everything it reads are next to this file (unpacked by RecompLauncher, or mounted by the AppImage runtime).
here=$(dirname "$(readlink -f "$0")")
exec "$here/phalanx" "$@"
RUN
chmod 755 "$APPDIR/AppRun"
cat > "$APPDIR/phalanx.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Phalanx
Comment=Spartan: Total Warrior, recompiled from your own disc
Exec=phalanx
Icon=phalanx
Categories=Game;ActionGame;
Terminal=false
DESKTOP
cp assets/icon.png "$APPDIR/phalanx.png"
ln -sf phalanx.png "$APPDIR/.DirIcon"

# appimagetool is an AppImage itself: extract-and-run needs no FUSE (CI runners and containers have none)
APPIMAGE_EXTRACT_AND_RUN=1 ARCH="$ARCH" "$TOOLS/appimagetool-$ARCH.AppImage" --no-appstream --runtime-file "$TOOLS/runtime-$ARCH" \
  "$APPDIR" "$DIST/$NAME.AppImage"
scripts/check_no_game_data.sh "$DIST/$NAME.AppImage"
echo
echo "built: $DIST/$NAME.AppImage"
