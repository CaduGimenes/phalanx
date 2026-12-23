/* GLSL -> SPIR-V (glslang) -> SDL_GPUShader. See shader.h. */
#include "shader.h"
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

SDL_GPUShaderFormat stw_shader_formats(void) {
    return SDL_GPU_SHADERFORMAT_SPIRV;
}

static void dump_source(const char *what, const char *src) {
    fprintf(stderr, "---- %s ----\n", what);
    int line = 1;
    for (const char *p = src; *p;) {
        const char *e = strchr(p, '\n');
        int n = e ? (int)(e - p) : (int)strlen(p);
        fprintf(stderr, "%4d  %.*s\n", line++, n, p);
        if (!e) break;
        p = e + 1;
    }
}

/* Returns malloc'd SPIR-V words, or NULL. Caller holds `lock` (glslang's process state is shared). */
static uint32_t *to_spirv(const char *glsl, glslang_stage_t stage, size_t *nwords, const char *what) {
    static int inited;
    if (!inited) { glslang_initialize_process(); inited = 1; }
    glslang_input_t in = {
        .language = GLSLANG_SOURCE_GLSL, .stage = stage, .client = GLSLANG_CLIENT_VULKAN, .client_version = GLSLANG_TARGET_VULKAN_1_0,
        .target_language = GLSLANG_TARGET_SPV, .target_language_version = GLSLANG_TARGET_SPV_1_0, .code = glsl,
        .default_version = 450, .default_profile = GLSLANG_NO_PROFILE, .messages = GLSLANG_MSG_DEFAULT_BIT,
        .resource = glslang_default_resource(),
    };
    glslang_shader_t *sh = glslang_shader_create(&in);
    uint32_t *out = NULL;
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        fprintf(stderr, "stw: %s shader does not compile:\n%s%s\n", what, glslang_shader_get_info_log(sh), glslang_shader_get_info_debug_log(sh));
        if (getenv("STW_DUMPSHADER")) dump_source(what, glsl);
        glslang_shader_delete(sh);
        return NULL;
    }
    glslang_program_t *pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        fprintf(stderr, "stw: %s shader does not link:\n%s\n", what, glslang_program_get_info_log(pr));
        if (getenv("STW_DUMPSHADER")) dump_source(what, glsl);
    } else {
        glslang_program_SPIRV_generate(pr, stage);
        *nwords = glslang_program_SPIRV_get_size(pr);
        out = malloc(*nwords * 4);
        if (out) glslang_program_SPIRV_get(pr, out);
    }
    glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return out;
}


SDL_GPUShader *stw_shader_create(SDL_GPUDevice *dev, const char *glsl, SDL_GPUShaderStage stage, StwShaderRes res, const char *what) {
    pthread_mutex_lock(&lock);
    size_t n = 0;
    uint32_t *spv = to_spirv(glsl, stage == SDL_GPU_SHADERSTAGE_VERTEX ? GLSLANG_STAGE_VERTEX : GLSLANG_STAGE_FRAGMENT, &n, what);
    SDL_GPUShader *sh = NULL;
    if (spv) {
        SDL_GPUShaderCreateInfo ci = {
            .stage = stage, .num_samplers = (Uint32)res.samplers, .num_storage_buffers = (Uint32)res.storage_buffers,
            .num_uniform_buffers = (Uint32)res.uniform_buffers,
        };
        ci.code = (const Uint8 *)spv; ci.code_size = n * 4; ci.entrypoint = "main"; ci.format = SDL_GPU_SHADERFORMAT_SPIRV;
        sh = SDL_CreateGPUShader(dev, &ci);
        if (!sh) fprintf(stderr, "stw: %s shader rejected by the GPU driver: %s\n", what, SDL_GetError());
        free(spv);
    }
    pthread_mutex_unlock(&lock);
    return sh;
}
