#!/bin/bash
# Creates the Python environment the build tools need (.venv) and checks the toolchain.
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "$(uname -s)" = "Darwin" ]; then
  hint="run 'xcode-select --install' first"
else
  hint="install it with your package manager"
fi
command -v clang >/dev/null || { echo "clang not found: $hint."; exit 1; }
command -v python3 >/dev/null || { echo "python3 not found: $hint."; exit 1; }
if [ ! -x .venv/bin/python ]; then python3 -m venv .venv; fi
.venv/bin/python -m pip install --quiet --upgrade pip
.venv/bin/python -m pip install --quiet -r requirements.txt
echo "ok: .venv ready ($(.venv/bin/python --version))"
