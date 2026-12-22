#!/bin/bash
# Builds the libraries the portable Linux package needs, from pinned sources, into a private prefix:
#   SDL 3 (shared: libSDL3.so.0 ships inside the package, next to the program) and
#   glslang + SPIRV-Tools (static: linked into the program, so the package needs no glslang/SPIRV shared library).
# Used where the distribution has no SDL 3 package (Ubuntu 24.04, the release build environment). The build machine needs cmake,
# ninja, a C/C++ compiler, python3 and the development headers of SDL's desktop backends (X11, Wayland, PulseAudio, PipeWire,
# ALSA, ...): see the apt-get line in .github/workflows/ci.yml. SDL loads all of those at run time (dlopen), so the user's
# system only needs the ones it actually uses.
#
#   scripts/build_linux_deps.sh            build into $DEPS_PREFIX (default ~/.cache/phalanx-deps/<versions>) unless already there
#   scripts/build_linux_deps.sh env        print NAME=value lines that point the build at the prefix (for $GITHUB_ENV, or
#                                          `set -a; eval "$(scripts/build_linux_deps.sh env)"; set +a` in a shell)
#   scripts/build_linux_deps.sh prefix     print the prefix (the licences of what it built are in <prefix>/share/licenses)
set -euo pipefail

SDL_TAG=release-3.4.22                 # pinned: libsdl-org/SDL
KHRONOS_TAG=vulkan-sdk-1.4.370.0       # pinned: glslang, SPIRV-Tools and SPIRV-Headers from the same Vulkan SDK release

DEPS_PREFIX="${DEPS_PREFIX:-$HOME/.cache/phalanx-deps/sdl-${SDL_TAG#release-}_khronos-${KHRONOS_TAG#vulkan-sdk-}}"

case "${1:-build}" in
  prefix) echo "$DEPS_PREFIX"; exit 0 ;;
  env)
    echo "PKG_CONFIG_PATH=$DEPS_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    echo "LIBRARY_PATH=$DEPS_PREFIX/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"      # the Makefile links glslang with bare -l flags
    echo "CPATH=$DEPS_PREFIX/include${CPATH:+:$CPATH}"
    echo "PATH=$DEPS_PREFIX/bin:$PATH"                                     # glslangValidator for make check-shaders
    exit 0 ;;
  build) ;;
  *) sed -n '2,13p' "$0"; exit 2 ;;
esac

if [ -f "$DEPS_PREFIX/.complete" ]; then echo "deps already built in $DEPS_PREFIX"; exit 0; fi

JOBS="${JOBS:-$(nproc)}"
src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT
rm -rf "$DEPS_PREFIX"

fetch() {  # $1: repo, $2: tag, $3: dir
  git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$2" "https://github.com/$1.git" "$3"
}
cmake_build() {  # $1: source dir, rest: cmake options
  local s="$1"; shift
  cmake -S "$s" -B "$s/_build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
        -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
  cmake --build "$s/_build" -j "$JOBS"
  cmake --install "$s/_build"
}

echo "== SDL $SDL_TAG (shared)"
fetch libsdl-org/SDL "$SDL_TAG" "$src/SDL"
# Every backend a desktop may need, each loaded at run time (SDL's *_SHARED defaults): the build fails here rather than
# producing a library that silently lacks Wayland or PipeWire.
cmake_build "$src/SDL" -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL_TESTS=OFF \
  -DSDL_X11=ON -DSDL_WAYLAND=ON -DSDL_WAYLAND_LIBDECOR=ON -DSDL_KMSDRM=ON -DSDL_VULKAN=ON -DSDL_OPENGL=ON \
  -DSDL_PULSEAUDIO=ON -DSDL_PIPEWIRE=ON -DSDL_ALSA=ON -DSDL_JACK=OFF -DSDL_SNDIO=OFF \
  -DSDL_HIDAPI=ON -DSDL_DBUS=ON -DSDL_IBUS=ON -DSDL_LIBUDEV=ON \
  -DSDL_DEPS_SHARED=ON -DSDL_RPATH=OFF

echo "== SPIRV-Headers, SPIRV-Tools, glslang $KHRONOS_TAG (static)"
fetch KhronosGroup/SPIRV-Headers "$KHRONOS_TAG" "$src/SPIRV-Headers"
cmake_build "$src/SPIRV-Headers" -DSPIRV_HEADERS_ENABLE_TESTS=OFF
fetch KhronosGroup/SPIRV-Tools "$KHRONOS_TAG" "$src/SPIRV-Tools"
cmake_build "$src/SPIRV-Tools" -DSPIRV-Headers_SOURCE_DIR="$src/SPIRV-Headers" -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF \
  -DSPIRV_TOOLS_BUILD_STATIC=ON -DSPIRV_SKIP_EXECUTABLES=ON -DBUILD_SHARED_LIBS=OFF
fetch KhronosGroup/glslang "$KHRONOS_TAG" "$src/glslang"
cmake_build "$src/glslang" -DBUILD_SHARED_LIBS=OFF -DENABLE_OPT=ON -DALLOW_EXTERNAL_SPIRV_TOOLS=ON \
  -DCMAKE_PREFIX_PATH="$DEPS_PREFIX" -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_BINARIES=ON -DENABLE_HLSL=OFF
# only static glslang/SPIRV libraries may remain, so the program cannot pick up a shared one by accident
rm -f "$DEPS_PREFIX"/lib/libSPIRV*.so* "$DEPS_PREFIX"/lib/libglslang*.so*

# their licences travel with the package (BSD-3-Clause and Apache-2.0 require it for binaries; SDL's zlib licence does not, but it is polite)
for d in SPIRV-Headers SPIRV-Tools glslang; do                 # SDL installs its own (share/licenses/SDL3)
  mkdir -p "$DEPS_PREFIX/share/licenses/$d"
  cp -R "$src/$d"/LICENSE* "$DEPS_PREFIX/share/licenses/$d/"
done

touch "$DEPS_PREFIX/.complete"
echo "ok: deps in $DEPS_PREFIX"
