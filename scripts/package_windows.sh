#!/bin/bash
# Builds the game-free Windows release: build/dist/Phalanx-<version>-windows-x86_64.zip (EXPERIMENTAL: the Windows port is in
# progress). Run it in an MSYS2 CLANG64 shell with the packages listed in docs/BUILDING.md (CI: .github/workflows/ci.yml).
#
# Same contents as scripts/package_linux.sh, plus what Windows needs:
#   phalanx.exe      the runtime alone (make build/stw-app)
#   *.dll            every non-system DLL it loads (SDL3, glslang, SPIRV-Tools, libc++, ...), copied from MSYS2
#   stw.lib          the import library of phalanx.exe: the game DLL the first run compiles links against it (runtime/prepare.c)
#   licenses/        the licences of those DLLs (from MSYS2's share/licenses)
# Nothing derived from the game is in it; scripts/check_no_game_data.sh checks the archive.
#
#   scripts/package_windows.sh               version = $VERSION, else the VERSION file
#   VERSION=1.2.3 scripts/package_windows.sh
set -euo pipefail
cd "$(dirname "$0")/.."
[ -n "${MSYSTEM_PREFIX:-}" ] || { echo "ERROR: run this in an MSYS2 CLANG64 shell" >&2; exit 1; }
VERSION="${VERSION:-$(tr -d '[:space:]' < VERSION)}"
ARCH=x86_64
BUILD="${BUILD:-build}"
PY="${PYTHON:-python3}"
NAME="Phalanx-$VERSION-windows-$ARCH"
DIST="$BUILD/dist"
STAGE="$DIST/$NAME"

echo "== runtime (no game-derived code)"
make BUILD="$BUILD" "$BUILD/stw-app"
exe="$BUILD/stw-app.exe"                              # the MinGW linker adds .exe
[ -f "$exe" ] || exe="$BUILD/stw-app"
[ -f "$BUILD/stw.def" ] || { echo "ERROR: $BUILD/stw.def missing (the Makefile's Windows EXPORT writes it)" >&2; exit 1; }

echo "== signature database (third party, bundled with its license; pinned commit)"
scripts/fetch_oovpa.sh

echo "== capstone wheel (the translator's only dependency; installed offline on first run)"
mkdir -p "$BUILD/vendor-win"
if ! ls "$BUILD"/vendor-win/capstone-*.whl >/dev/null 2>&1; then
  # for the user's Python (python.org, win_amd64), not MSYS2's: capstone's wheels are py3-none-<platform>
  "$PY" -m pip download --quiet --no-deps --only-binary=:all: --platform win_amd64 -d "$BUILD/vendor-win" "capstone>=5.0"
fi

echo "== stage"
rm -rf "$STAGE" "$DIST/$NAME.zip"
mkdir -p "$STAGE/vendor" "$STAGE/licenses"
install -m 755 "$exe" "$STAGE/phalanx.exe"
# The import library must name the module the game DLL will import from. The linker's own build/stw.lib names stw-app.exe;
# the shipped program is phalanx.exe, so make one from the same export list (DATA exports stay DATA).
llvm-dlltool -m i386:x86-64 -d "$BUILD/stw.def" -D phalanx.exe -l "$STAGE/stw.lib"

# Every DLL the program loads that is not part of Windows: they come from the MSYS2 prefix (/clang64/bin).
prefix_bin=$(cygpath -u "$MSYSTEM_PREFIX/bin")
dlls=$(ldd "$STAGE/phalanx.exe" | awk -v p="$prefix_bin/" 'index(tolower($3), tolower(p)) == 1 { print $3 }' | sort -u)
[ -n "$dlls" ] || { echo "ERROR: ldd found no MSYS2 DLLs; SDL3.dll at least is expected" >&2; ldd "$STAGE/phalanx.exe" >&2; exit 1; }
for d in $dlls; do
  install -m 644 "$d" "$STAGE/"
  pkg=$(pacman -Qqo "$d" 2>/dev/null || true)
  if [ -n "$pkg" ] && [ -d "$MSYSTEM_PREFIX/share/licenses/${pkg#mingw-w64-clang-x86_64-}" ]; then
    cp -R "$MSYSTEM_PREFIX/share/licenses/${pkg#mingw-w64-clang-x86_64-}" "$STAGE/licenses/"
  else
    echo "warning: no licence folder found for $(basename "$d") (package: ${pkg:-unknown}); check THIRD_PARTY.md" >&2
  fi
done
echo "bundled DLLs:"; for d in $dlls; do echo "  $(basename "$d")"; done
# nothing may be left that resolves only on the build machine: every DLL the program or a bundled DLL loads (ldd lists them
# recursively) is either part of Windows or in the package
loaded=$(cd "$STAGE" && for f in phalanx.exe *.dll; do ldd "$f"; done)
if grep -i 'not found' <<<"$loaded" >&2; then echo "ERROR: unresolved DLLs (above)" >&2; exit 1; fi
for b in $(awk '$2 == "=>" { print $3 }' <<<"$loaded" | grep -v -i '^/c/windows/' | sed 's|.*/||' | sort -u); do
  [ -f "$STAGE/$b" ] || { echo "ERROR: $b is needed but neither part of Windows nor bundled" >&2; exit 1; }
done

cp "$BUILD"/vendor-win/capstone-*.whl "$STAGE/vendor/"
# the runtime finds tools/ next to the program (SDL_GetBasePath, runtime/paths.c)
cp -R tools "$STAGE/tools"
cp -R runtime "$STAGE/runtime"
find "$STAGE" \( -name __pycache__ -o -name '*.pyc' -o -name harness.c -o -name .DS_Store \) -prune -exec rm -rf {} +
cp LICENSE THIRD_PARTY.md README.md "$STAGE/"
cp recomplauncher.json "$STAGE/"                    # RecompLauncher reads it next to the program
# the cache key of what the first run builds: changes whenever the runtime or the translator changes (same as package_linux.sh)
BUILD_ID=$( (cd "$STAGE" && find tools runtime -type f | LC_ALL=C sort | xargs sha256sum | sha256sum | cut -c1-12) )
echo "$BUILD_ID" > "$STAGE/build_id.txt"
echo "$VERSION" > "$STAGE/VERSION"

echo "== archive"
# one top-level folder named like the archive (the launcher's updater relies on it); fixed order and timestamps
MTIME="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || date +%s)}"
find "$STAGE" -exec touch -h -d "@$MTIME" {} +
(cd "$DIST" && find "$NAME" | LC_ALL=C sort | zip -q -X -9 -@ "$NAME.zip")
scripts/check_no_game_data.sh "$DIST/$NAME.zip"
echo
echo "built: $DIST/$NAME.zip"
