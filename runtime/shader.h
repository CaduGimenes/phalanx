/* Run-time shader compiler: GLSL 4.50 (what vsh.c / psh.c and the presenter generate) -> SPIR-V with glslang, then whatever the SDL_GPU
 * device takes: SPIR-V as is (Vulkan: Linux, Windows), or MSL through SPIRV-Cross (Metal: macOS). */
#ifndef STW_SHADER_H
#define STW_SHADER_H
#include <SDL3/SDL_gpu.h>

typedef struct {
    int samplers;          /* texture + sampler pairs */
    int storage_buffers;
    int uniform_buffers;
} StwShaderRes;

/* NULL on failure (the compiler's log goes to stderr, with the source when STW_DUMPSHADER is set). Safe to call from any thread. */
SDL_GPUShader *stw_shader_create(SDL_GPUDevice *dev, const char *glsl, SDL_GPUShaderStage stage, StwShaderRes res, const char *what);
SDL_GPUShaderFormat stw_shader_formats(void);          /* the formats this build can produce (for SDL_CreateGPUDevice) */
#endif
