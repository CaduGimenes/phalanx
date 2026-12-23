#!/bin/bash
# Fails if anything derived from the game is tracked by git or packed into a release archive.
# The game is copyrighted: the repository and the releases carry the runtime, the tools and docs only, never the disc,
# its files, or anything generated from them (analysis/, build/, lifted.c, the generated tables, ...).
#
#   scripts/check_no_game_data.sh --tracked              check the files git tracks
#   scripts/check_no_game_data.sh FILE.tar.gz FILE.zip FILE.AppImage   check the paths inside release archives
#   scripts/check_no_game_data.sh --list < paths.txt     check a list of paths, one per line
set -euo pipefail
cd "$(dirname "$0")/.."

# Directories that only ever hold game data or output generated from it (at any depth), game file types,
# and the generated sources/tables/libraries the translator writes.
FORBIDDEN='(^|/)(game|game_disc|game_disc\.partial|analysis|build|build2|work|lifted)(/|$)'
FORBIDDEN+='|\.(iso|xbe|xiso)$'
FORBIDDEN+='|(^|/)(lifted[^/]*|functions\.json|libsyms\.json|ktable\.c|libstubs\.c|xbe_id\.h|default\.xbe)$'

check() {  # $1: label; stdin: paths
  local hits
  hits=$(grep -Ei -- "$FORBIDDEN" || true)
  if [ -n "$hits" ]; then
    echo "ERROR: $1 contains game data or files derived from it:" >&2
    echo "$hits" | sed 's/^/  /' >&2
    return 1
  fi
  echo "ok: $1 has nothing derived from the game"
}

[ $# -gt 0 ] || { sed -n '2,8p' "$0"; exit 2; }
status=0
for arg in "$@"; do
  case "$arg" in
    --tracked) git ls-files | check "git (tracked files)" || status=1 ;;
    --list)    check "path list" || status=1 ;;
    *.tar.gz|*.tgz) tar -tzf "$arg" | check "$arg" || status=1 ;;
    *.zip)     unzip -Z1 "$arg" | check "$arg" || status=1 ;;
    *.AppImage)                     # unpacked (no FUSE needed) into a scratch folder, then listed like an archive
      tmp=$(mktemp -d); abs=$(readlink -f "$arg")
      (cd "$tmp" && "$abs" --appimage-extract >/dev/null && cd squashfs-root && find . -mindepth 1 | sed 's|^\./||') | check "$arg" || status=1
      rm -rf "$tmp" ;;
    *) echo "ERROR: don't know how to list $arg" >&2; status=1 ;;
  esac
done
exit $status
