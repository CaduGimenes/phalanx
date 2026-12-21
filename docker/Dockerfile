# Linux build and headless test environment (SDL3 + SDL_GPU on Vulkan; lavapipe as the software fallback).
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
        clang lld make pkg-config git ca-certificates python3 python3-venv \
        libsdl3-dev glslang-dev glslang-tools spirv-tools libspirv-cross-c-shared-dev \
        libvulkan-dev mesa-vulkan-drivers vulkan-tools xvfb x11-apps imagemagick \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
