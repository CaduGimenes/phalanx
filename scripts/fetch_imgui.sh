#!/bin/bash
# Downloads Dear ImGui (MIT, Omar Cornut) into third_party/imgui/: the launcher's and the in-game menus' UI, drawn with SDL3 + SDL_GPU.
set -euo pipefail
cd "$(dirname "$0")/.."
TAG=v1.93.1                                                  # pinned
# The tag goes in FETCHED_TAG: a file named VERSION would shadow the C++ <version> header on case-insensitive file systems (Windows, macOS).
if [ -f third_party/imgui/imgui.h ] && grep -q "$TAG" third_party/imgui/FETCHED_TAG 2>/dev/null; then echo "third_party/imgui already present"; exit 0; fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$TAG" https://github.com/ocornut/imgui.git "$tmp/imgui"
rm -rf third_party/imgui
mkdir -p third_party/imgui/backends
cp "$tmp"/imgui/*.h "$tmp"/imgui/*.cpp "$tmp/imgui/LICENSE.txt" third_party/imgui/
cp "$tmp"/imgui/backends/imgui_impl_sdl3.* "$tmp"/imgui/backends/imgui_impl_sdlgpu3* third_party/imgui/backends/
echo "$TAG" > third_party/imgui/FETCHED_TAG
echo "ok: third_party/imgui fetched (Dear ImGui $TAG)"
