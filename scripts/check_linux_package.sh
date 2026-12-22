#!/bin/bash
# Checks that a portable Linux package (scripts/package_linux.sh with BUNDLE_LIBS) loads on this system without the build
# machine's libraries: every library the program needs resolves, SDL 3 comes from the package's lib/, and glslang/SPIRV-Tools
# are linked in (no shared copy needed). Run it on the build machine and on other distributions (CI runs it in Debian and
# Fedora containers). It does not need a GPU or a display: it only asks the dynamic loader.
#
#   scripts/check_linux_package.sh build/dist/Phalanx-<version>-linux-x86_64.tar.gz
set -euo pipefail
[ $# -eq 1 ] || { sed -n '2,7p' "$0"; exit 2; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tar -xzf "$1" -C "$tmp"
dirs=("$tmp"/*/)
[ ${#dirs[@]} -eq 1 ] || { echo "ERROR: $1 must hold exactly one top-level folder" >&2; exit 1; }
pkg="${dirs[0]%/}"
[ "$(basename "$pkg")" = "$(basename "$1" .tar.gz)" ] || { echo "ERROR: the top-level folder is not named like the archive" >&2; exit 1; }
[ -s "$pkg/VERSION" ] || { echo "ERROR: no VERSION file at the package root" >&2; exit 1; }

. /etc/os-release 2>/dev/null || true
echo "== ${PRETTY_NAME:-unknown system}, $(ldd --version 2>&1 | head -1)"
out=$(env -u LD_LIBRARY_PATH -u LD_PRELOAD ldd "$pkg/phalanx")
echo "$out"
status=0
if grep -q 'not found' <<<"$out"; then echo "ERROR: unresolved libraries" >&2; status=1; fi
if ! grep -Eq "libSDL3\.so\.0 => $pkg/(\./)?lib/libSDL3\.so\.0" <<<"$out"; then echo "ERROR: SDL 3 does not come from the package" >&2; status=1; fi
if grep -Eiq 'glslang|spirv' <<<"$out"; then echo "ERROR: glslang/SPIRV-Tools must be linked in, not shared" >&2; status=1; fi
[ $status -eq 0 ] && echo "ok: $(basename "$1") loads with this system's libraries plus its own lib/"
exit $status
