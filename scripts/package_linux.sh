#!/bin/bash
# Builds the game-free Linux release: build/dist/Phalanx-<version>-linux-<arch>.tar.gz.
#
# The package holds the runtime only (make build/stw-app) plus what its first run needs to prepare the game from the user's own
# disc: the translator (tools/), the runtime sources/headers/data it compiles against, the XbSymbolDatabase signatures and a capstone
# wheel. Nothing derived from the game is in it; scripts/check_no_game_data.sh checks the archive.
#
#   scripts/package_linux.sh                 version = $VERSION, else the VERSION file
#   VERSION=1.2.3 scripts/package_linux.sh
#   BUNDLE_LIBS="libSDL3.so.0" scripts/package_linux.sh
#                                            the portable package (the release): copies these shared libraries, as the program
#                                            resolves them now, into lib/ and points the program at it (RUNPATH $ORIGIN/lib)
#   LICENSES_DIR=<dir>                       copied into the package as licenses/ (the licences of bundled and statically
#                                            linked libraries; scripts/build_linux_deps.sh writes them to <prefix>/share/licenses)
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${VERSION:-$(tr -d '[:space:]' < VERSION)}"
ARCH="${ARCH:-$(uname -m)}"
BUILD="${BUILD:-build}"
PY="${PYTHON:-python3}"
NAME="Phalanx-$VERSION-linux-$ARCH"
DIST="$BUILD/dist"
STAGE="$DIST/$NAME"

echo "== runtime (no game-derived code)"
make BUILD="$BUILD" "$BUILD/stw-app"

echo "== signature database (third party, bundled with its license; pinned commit)"
scripts/fetch_oovpa.sh

echo "== capstone wheel (the translator's only dependency; installed offline on first run)"
mkdir -p "$BUILD/vendor"
if ! ls "$BUILD"/vendor/capstone-*.whl >/dev/null 2>&1; then
  tmpv=$(mktemp -d)
  "$PY" -m venv "$tmpv"
  # capstone's wheels are tagged py3-none-<platform> (it loads its library with ctypes), so one wheel fits every Python 3
  "$tmpv/bin/python" -m pip download --quiet --no-deps --only-binary=:all: --platform "manylinux2014_$ARCH" \
    -d "$BUILD/vendor" "capstone>=5.0"
  rm -rf "$tmpv"
fi

echo "== stage"
rm -rf "$STAGE" "$DIST/$NAME.tar.gz"
mkdir -p "$STAGE/vendor"
install -m 755 "$BUILD/stw-app" "$STAGE/phalanx"
if [ -n "${BUNDLE_LIBS:-}" ]; then
  mkdir -p "$STAGE/lib"
  for so in $BUNDLE_LIBS; do
    # as the build linked it: the link searched $LIBRARY_PATH too (scripts/build_linux_deps.sh env sets it)
    path=$(LD_LIBRARY_PATH="${LIBRARY_PATH:+$LIBRARY_PATH:}${LD_LIBRARY_PATH:-}" ldd "$BUILD/stw-app" | awk -v so="$so" '$1 == so && $3 ~ /^\// { print $3 }')
    [ -n "$path" ] || { echo "ERROR: $BUILD/stw-app does not link $so" >&2; exit 1; }
    install -m 644 "$(readlink -f "$path")" "$STAGE/lib/$so"
  done
  patchelf --set-rpath '$ORIGIN/lib' "$STAGE/phalanx"
  # nothing may still resolve to the build machine's copy
  if LD_LIBRARY_PATH= ldd "$STAGE/phalanx" | grep -F -e "$(printf '%s\n' $BUNDLE_LIBS)" | grep -v -F "$STAGE/lib/"; then
    echo "ERROR: a bundled library does not resolve to lib/" >&2; exit 1
  fi
fi
cp "$BUILD"/vendor/capstone-*.whl "$STAGE/vendor/"
# the runtime finds tools/ next to the program (SDL_GetBasePath, runtime/paths.c)
cp -R tools "$STAGE/tools"
cp -R runtime "$STAGE/runtime"
find "$STAGE" \( -name __pycache__ -o -name '*.pyc' -o -name harness.c -o -name .DS_Store \) -prune -exec rm -rf {} +
cp LICENSE THIRD_PARTY.md README.md "$STAGE/"
cp recomplauncher.json "$STAGE/"                    # RecompLauncher reads it next to the program
if [ -n "${LICENSES_DIR:-}" ]; then cp -R "$LICENSES_DIR" "$STAGE/licenses"; fi
# the cache key of what the first run builds: changes whenever the runtime or the translator changes
BUILD_ID=$( (cd "$STAGE" && find tools runtime -type f | LC_ALL=C sort | xargs sha256sum | sha256sum | cut -c1-12) )
echo "$BUILD_ID" > "$STAGE/build_id.txt"
echo "$VERSION" > "$STAGE/VERSION"

echo "== archive"
# reproducible: fixed order, owner and timestamps (the commit time when building from git)
MTIME="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || date +%s)}"
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$MTIME" -C "$DIST" -cf - "$NAME" | gzip -n -9 > "$DIST/$NAME.tar.gz"
scripts/check_no_game_data.sh "$DIST/$NAME.tar.gz"
echo
echo "built: $DIST/$NAME.tar.gz"
