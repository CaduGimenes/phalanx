/* GLSL -> SPIR-V (glslang) -> SDL_GPUShader, with SPIRV-Cross for Metal. See shader.h. */
#include "shader.h"
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <spirv_cross/spirv_cross_c.h>
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

SDL_GPUShaderFormat stw_shader_formats(void) {
#ifdef __APPLE__
    return SDL_GPU_SHADERFORMAT_MSL;
#else
    return SDL_GPU_SHADERFORMAT_SPIRV;
#endif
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

#ifdef __APPLE__
/* SPIR-V -> MSL with SDL_GPU's Metal binding model: [[buffer]] = uniform buffers then storage buffers, [[texture]] / [[sampler]] = the
 * sampler slots. The GLSL side uses SDL's SPIR-V sets (vertex: 0 storage, 1 uniform; fragment: 2 samplers, 3 uniform). */
static char *to_msl(const uint32_t *words, size_t n, SDL_GPUShaderStage stage, StwShaderRes res, const char *what) {
    spvc_context ctx = NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler comp = NULL;
    spvc_compiler_options opts = NULL;
    const char *src = NULL;
    char *out = NULL;
    if (spvc_context_create(&ctx) != SPVC_SUCCESS) return NULL;
    if (spvc_context_parse_spirv(ctx, words, n, &ir) != SPVC_SUCCESS ||
        spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) != SPVC_SUCCESS) goto done;
    spvc_compiler_create_compiler_options(comp, &opts);
    spvc_compiler_options_set_uint(opts, SPVC_COMPILER_OPTION_MSL_VERSION, SPVC_MAKE_MSL_VERSION(2, 1, 0));
    spvc_compiler_install_compiler_options(comp, opts);
    SpvExecutionModel em = stage == SDL_GPU_SHADERSTAGE_VERTEX ? SpvExecutionModelVertex : SpvExecutionModelFragment;
    unsigned set_tex = stage == SDL_GPU_SHADERSTAGE_VERTEX ? 0 : 2, set_ubo = set_tex + 1;
    for (int i = 0; i < res.uniform_buffers; i++) {
        spvc_msl_resource_binding b; spvc_msl_resource_binding_init(&b);
        b.stage = em; b.desc_set = set_ubo; b.binding = i; b.msl_buffer = i;
        spvc_compiler_msl_add_resource_binding(comp, &b);
    }
    for (int i = 0; i < res.storage_buffers; i++) {
        spvc_msl_resource_binding b; spvc_msl_resource_binding_init(&b);
        b.stage = em; b.desc_set = set_tex; b.binding = res.samplers + i; b.msl_buffer = res.uniform_buffers + i;
        spvc_compiler_msl_add_resource_binding(comp, &b);
    }
    for (int i = 0; i < res.samplers; i++) {
        spvc_msl_resource_binding b; spvc_msl_resource_binding_init(&b);
        b.stage = em; b.desc_set = set_tex; b.binding = i; b.msl_texture = i; b.msl_sampler = i;
        spvc_compiler_msl_add_resource_binding(comp, &b);
    }
    if (spvc_compiler_compile(comp, &src) == SPVC_SUCCESS && src) out = strdup(src);
    else fprintf(stderr, "stw: %s shader: SPIRV-Cross failed: %s\n", what, spvc_context_get_last_error_string(ctx));
done:
    spvc_context_destroy(ctx);
    return out;
}
#endif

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
#ifdef __APPLE__
        char *msl = to_msl(spv, n, stage, res, what);
        if (msl) {
            ci.code = (const Uint8 *)msl; ci.code_size = strlen(msl); ci.entrypoint = "main0"; ci.format = SDL_GPU_SHADERFORMAT_MSL;
            sh = SDL_CreateGPUShader(dev, &ci);
            free(msl);
        }
#else
        ci.code = (const Uint8 *)spv; ci.code_size = n * 4; ci.entrypoint = "main"; ci.format = SDL_GPU_SHADERFORMAT_SPIRV;
        sh = SDL_CreateGPUShader(dev, &ci);
#endif
        if (!sh) fprintf(stderr, "stw: %s shader rejected by the GPU driver: %s\n", what, SDL_GetError());
        free(spv);
    }
    pthread_mutex_unlock(&lock);
    return sh;
}
