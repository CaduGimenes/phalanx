#!/bin/bash
# Downloads the AppImage tools scripts/package_appimage.sh uses, pinned by version and SHA-256, into build/appimage-tools/:
#   appimagetool-x86_64.AppImage   AppImage/appimagetool 1.9.1 (MIT)
#   runtime-x86_64                 AppImage/type2-runtime 20251108 (MIT): the static runtime put in front of the image
# Prints the folder. Already downloaded files with the right hash are kept.
set -euo pipefail
cd "$(dirname "$0")/.."
DIR="${BUILD:-build}/appimage-tools"
mkdir -p "$DIR"
fetch() {   # <url> <file> <sha256>
  local url=$1 out="$DIR/$2" sum=$3
  if [ -f "$out" ] && echo "$sum  $out" | sha256sum -c --status; then return; fi
  curl -fsSL --retry 3 -o "$out.part" "$url"
  echo "$sum  $out.part" | sha256sum -c --status || { echo "ERROR: $2 does not have the pinned SHA-256" >&2; rm -f "$out.part"; exit 1; }
  mv "$out.part" "$out"
  chmod +x "$out"
}
fetch https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage appimagetool-x86_64.AppImage \
  ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
fetch https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64 runtime-x86_64 \
  2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
echo "$DIR"
