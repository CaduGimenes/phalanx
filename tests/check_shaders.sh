#!/bin/sh
# Generates sample shaders with the vsh.c / psh.c translators and validates them as Vulkan GLSL (needs clang and glslangValidator).
set -e
out=$(mktemp -d)
clang -w -I runtime -o "$out/shader_gen" tests/shader_gen.c runtime/vsh.c runtime/psh.c
"$out/shader_gen" "$out"
for s in "$out"/*.vert "$out"/*.frag; do glslangValidator -V --target-env vulkan1.0 -o "$s.spv" "$s" >/dev/null || { glslangValidator -V "$s"; exit 1; }; done
echo "shaders ok ($(ls "$out"/*.spv | wc -l) checked)"
rm -rf "$out"
