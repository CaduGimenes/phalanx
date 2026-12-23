#!/bin/bash
# Checks a release AppImage the way RecompLauncher uses it: unpacked (it never runs or mounts the image), started from its AppRun
# in another folder without APPIMAGE set. recomplauncher.json must be at its root, the program must find its libraries, and the
# windowless setup step must answer (a folder without the game is refused with RecompLauncher's wrong-input line).
#
#   scripts/check_appimage.sh build/dist/Phalanx-<version>-linux-x86_64.AppImage
set -euo pipefail
img=$(readlink -f "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
(cd "$tmp" && "$img" --appimage-extract >/dev/null)
root="$tmp/squashfs-root"
for f in AppRun phalanx recomplauncher.json phalanx.desktop VERSION build_id.txt tools runtime vendor; do
  [ -e "$root/$f" ] || { echo "ERROR: $f is missing from the AppImage" >&2; exit 1; }
done
python3 -c 'import json, sys; json.load(open(sys.argv[1]))' "$root/recomplauncher.json"
if ldd "$root/phalanx" | grep -q 'not found'; then ldd "$root/phalanx" | grep 'not found' >&2; echo "ERROR: unresolved libraries" >&2; exit 1; fi
mkdir -p "$tmp/data" "$tmp/nogame" "$tmp/elsewhere"
out=$(cd "$tmp/elsewhere" && env -u APPIMAGE APPDIR="$root" STW_HOME="$tmp/data" STW_GAME="$tmp/nogame" "$root/AppRun" --prepare 2>&1 || true)
echo "$out"
echo "$out" | grep -q '^wrong-input game ' || { echo "ERROR: AppRun --prepare did not answer as expected" >&2; exit 1; }
echo "ok: $1 runs unpacked"
