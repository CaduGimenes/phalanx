#!/bin/bash
# Installs (apt) what building the portable Linux package needs on Ubuntu 24.04: the compilers and build tools, and the
# development headers of SDL's desktop backends (X11, Wayland + libdecor, KMS/DRM, PulseAudio, PipeWire, ALSA, D-Bus, IBus,
# udev). scripts/build_linux_deps.sh then builds SDL 3 and glslang from pinned sources. Used by CI and the release workflow;
# runs apt-get through sudo unless already root.
#
# clang-20: the distribution's default clang (18) lacks #embed, which builds the window icon into the program.
set -euo pipefail
SUDO=; [ "$(id -u)" -eq 0 ] || SUDO=sudo
export DEBIAN_FRONTEND=noninteractive
$SUDO apt-get update -qq
$SUDO apt-get install -y -qq --no-install-recommends \
  clang clang-20 make cmake ninja-build pkg-config git ca-certificates python3 python3-venv patchelf \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev \
  libwayland-dev wayland-protocols libdecor-0-dev libegl-dev libgl-dev libgles-dev libdrm-dev libgbm-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev libdbus-1-dev libibus-1.0-dev libudev-dev libusb-1.0-0-dev
