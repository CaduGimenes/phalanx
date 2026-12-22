/* SDL_GPU renderer for the NV2A model (Vulkan on Linux and Windows, Metal on macOS).
 *
 * Render targets: every colour surface the game draws to is a GPU texture at the internal resolution ("hi") plus a 1x texture ("view")
 * that mirrors the surface's guest memory. Unlike Metal on unified memory, a GPU texture cannot alias guest RAM, so the two meet through
 * explicit copies: the CPU's pixels are uploaded into the view when the CPU wrote the surface ("stale"), and the view is downloaded into
 * guest RAM when the CPU may look at it (gpu_sync, snapshots of render-target memory as textures, dumps): a "resolve". At the console's own
 * scale (gscale 4) hi and view are the same texture.
 *
 * Submission: draws to the same targets are recorded into one deferred pass (state, uniforms, vertex data in a CPU staging area); the pass is
 * encoded when the target changes, when an operation that must be ordered after it comes along (clears, copies, uploads into a target), or
 * at a flush. SDL_GPU orders the work in a command buffer and between command buffers submitted in order. Every submission gets a fence; a
 * small thread waits for them in order and releases the guest fences (BACK_END_WRITE_SEMAPHORE_RELEASE) whose work is done. */
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpu.h"
#include "rt.h"
#include "input.h"
#include "paths.h"
#include "shader.h"
#include "display.h"
#include "nv2a.h"
#include "coop.h"

#define PHYS_RAM 0x10000000u

/* Internal resolution, as in the Metal renderer: draws go to the hi texture, post-process passes sample it, the presenter shows it. */
static int gscale = 9;                                      /* internal scale in quarters: 4 = 1x (480 lines), 6 = 720p, 9 = 1080p, 12 = 1440p, 18 = 2160p */
static const int res_quarters[5] = { 4, 6, 9, 12, 18 };
#define SCL(x) ((((x) * gscale) + 2) / 4)

static int q_bloomhq;
static int gmsaa = 1;

static SDL_GPUDevice *dev;
static SDL_GPUTextureFormat depth_fmt;
#define COLOR_FMT SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM      /* the NV2A's A8R8G8B8 surfaces, byte for byte */
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- a small uint64 -> pointer map ---- */
typedef struct { uint64_t *k; void **v; size_t n, cap; } Map;
static size_t map_slot(const Map *m, uint64_t k) { size_t i = (size_t)(k * 0x9E3779B97F4A7C15ull >> 20) & (m->cap - 1); while (m->k[i] && m->k[i] != k) i = (i + 1) & (m->cap - 1); return i; }
static void *map_get(const Map *m, uint64_t k) { if (!m->cap) return NULL; if (!k) k = 1; size_t i = map_slot(m, k); return m->k[i] ? m->v[i] : NULL; }
static void map_put(Map *m, uint64_t k, void *v) {
    if (!k) k = 1;
    if ((m->n + 1) * 2 > m->cap) {
        Map o = *m;
        m->cap = o.cap ? o.cap * 2 : 256; m->n = 0;
        m->k = calloc(m->cap, sizeof *m->k); m->v = calloc(m->cap, sizeof *m->v);
        for (size_t i = 0; i < o.cap; i++) if (o.k[i]) { size_t j = map_slot(m, o.k[i]); m->k[j] = o.k[i]; m->v[j] = o.v[i]; m->n++; }
        free(o.k); free(o.v);
    }
    size_t i = map_slot(m, k);
    if (!m->k[i]) { m->k[i] = k; m->n++; }
    m->v[i] = v;
}
typedef void (*MapFree)(void *);
static void map_clear(Map *m, MapFree f) {
    for (size_t i = 0; i < m->cap; i++) if (m->k[i]) { if (f && m->v[i]) f(m->v[i]); m->k[i] = 0; m->v[i] = NULL; }
    m->n = 0;
}

static Map pso_cache, vs_cache, fs_cache, depth_cache, tex_cache, sampler_cache, view_cache;
typedef struct { SDL_GPUTexture *tex; uint64_t hash; size_t bytes; uint32_t seen; } TexEnt;   /* seen: nv2a_frames() + 1 of the last hash check */

static uint64_t h64(const void *p, size_t n, uint64_t h) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 1099511628211ull; h ^= h >> 29; }
    for (; n; n--, b++) h = (h ^ *b) * 1099511628211ull;
    return h;
}
static uint64_t hash_mem(const uint8_t *p, size_t n) {
    uint64_t h0 = 1469598103934665603ull, h1 = h0 ^ 0x9E3779B97F4A7C15ull, h2 = h0 ^ 0xC2B2AE3D27D4EB4Full, h3 = h0 ^ 0x165667B19E3779F9ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t a, b, c, d;
        memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); memcpy(&c, p + i + 16, 8); memcpy(&d, p + i + 24, 8);
        h0 = (h0 ^ a) * 1099511628211ull; h1 = (h1 ^ b) * 1099511628211ull; h2 = (h2 ^ c) * 1099511628211ull; h3 = (h3 ^ d) * 1099511628211ull;
        h0 ^= h0 >> 29; h1 ^= h1 >> 29; h2 ^= h2 >> 29; h3 ^= h3 >> 29;
    }
    return h64(p + i, n - i, h0 ^ (h1 * 31) ^ (h2 * 131) ^ (h3 * 1031));
}
static uint64_t h64w(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull * 0x9E3779B97F4A7C15ull + (v >> 17); }

/* Textures released while recorded work may still name them: dropped once that work has been encoded. */
static SDL_GPUTexture **grave;
static int ngrave, capgrave;
static void bury(SDL_GPUTexture *t) {
    if (!t) return;
    if (ngrave == capgrave) { capgrave = capgrave ? capgrave * 2 : 64; grave = realloc(grave, capgrave * sizeof *grave); }
    grave[ngrave++] = t;
}
static void release_grave(void) { for (int i = 0; i < ngrave; i++) SDL_ReleaseGPUTexture(dev, grave[i]); ngrave = 0; }

/* ---- device ---- */
SDL_GPUDevice *stw_gpu_device(void) {
    pthread_mutex_lock(&dev_lock);
    if (!dev) {
        int debug = getenv("STW_GPUDEBUG") != NULL;
        dev = SDL_CreateGPUDevice(stw_shader_formats(), debug, getenv("STW_GPUDRIVER"));
        if (!dev) fprintf(stderr, "stw: no usable GPU (%s)\n", SDL_GetError());
        else fprintf(stderr, "stw: GPU driver %s\n", SDL_GetGPUDeviceDriver(dev));
    }
    pthread_mutex_unlock(&dev_lock);
    return dev;
}

/* ---- submission state (gpu_lock) ---- */
static SDL_GPUCommandBuffer *cb;
static int draws_in_cb;
static uint64_t cb_seq;                                     /* sequence number of the open command buffer */
static int cb_has_fence;

/* Fences of the guest, and of our own submissions. */
typedef struct { uint64_t seq; uint32_t addr, value; } Fence;
static Fence fences[4096];
static int nfences;
static pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;
static uint64_t submitted_seq, completed_seq;               /* guarded by fence_lock */
typedef struct { SDL_GPUFence *f; uint64_t seq; } Sub;
static Sub subq[1024];
static int subq_head, subq_tail;                            /* ring, guarded by fence_lock */
static pthread_cond_t subq_cv = PTHREAD_COND_INITIALIZER;
static void fence_drain_locked(uint64_t upto) {
    int i = 0;
    for (; i < nfences && fences[i].seq <= upto; i++) __atomic_store_n((uint32_t *)(G + fences[i].addr), fences[i].value, __ATOMIC_RELEASE);
    memmove(fences, fences + i, (size_t)(nfences - i) * sizeof *fences);
    nfences -= i;
}
static void *fence_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&fence_lock);
        while (subq_head == subq_tail) pthread_cond_wait(&subq_cv, &fence_lock);
        Sub s = subq[subq_head];
        pthread_mutex_unlock(&fence_lock);
        if (s.f) { SDL_WaitForGPUFences(dev, true, &s.f, 1); SDL_ReleaseGPUFence(dev, s.f); }
        pthread_mutex_lock(&fence_lock);
        subq_head = (subq_head + 1) % 1024;
        if (s.seq > completed_seq) completed_seq = s.seq;
        fence_drain_locked(completed_seq);
        pthread_cond_broadcast(&done_cv);
        pthread_mutex_unlock(&fence_lock);
    }
    return NULL;
}

/* ---- render targets ---- */
typedef struct { uint32_t addr, pitch, w, h; SDL_GPUTexture *view, *hi, *ms; int written, dirty, stale, scale, ms_stale; } Target;
static Target targets[64];
static int ntargets;

/* Downloads of 1x views into guest memory, applied once the command buffer holding them has completed. */
typedef struct { SDL_GPUTransferBuffer *tb; uint32_t addr, pitch, w, h; uint64_t seq; } Download;
static Download downloads[128];
static int ndownloads;

/* ---- utility pipelines ---- */
static SDL_GPUGraphicsPipeline *util_copy, *util_fill, *util_copy_ms;
static int util_ms_count;
static SDL_GPUShader *util_vs, *util_fs_copy, *util_fs_fill;
static SDL_GPUSampler *lin_clamp;
static SDL_GPUTexture *white_tex;
static SDL_GPUBuffer *vbuf;                                 /* vertices and indices of a pass (storage + index usage) */
static SDL_GPUTransferBuffer *vtb;
#define VRING_SIZE (64u << 20)
static uint8_t *vstage;                                    /* CPU staging of the current pass's vertex data */
static size_t vring_off;

static const char *UTIL_VS =
    "#version 450\n"
    "layout(location = 0) out vec2 uv;\n"
    "void main() { vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); uv = vec2(p.x, 1.0 - p.y); }\n";
static const char *UTIL_FS_COPY =
    "#version 450\n"
    "layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n"
    "layout(set = 2, binding = 0) uniform sampler2D t;\n"
    "void main() { o = texture(t, uv); }\n";
static const char *UTIL_FS_FILL =
    "#version 450\n"
    "layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n"
    "layout(std140, set = 3, binding = 0) uniform Fill { vec4 c; };\n"
    "void main() { o = c; }\n";

static SDL_GPUGraphicsPipeline *util_pipeline(SDL_GPUShader *fs, int samples) {
    SDL_GPUColorTargetDescription ct = { .format = COLOR_FMT };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader = util_vs, .fragment_shader = fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .rasterizer_state = { .fill_mode = SDL_GPU_FILLMODE_FILL, .cull_mode = SDL_GPU_CULLMODE_NONE },
        .multisample_state = { .sample_count = samples == 4 ? SDL_GPU_SAMPLECOUNT_4 : samples == 2 ? SDL_GPU_SAMPLECOUNT_2 : SDL_GPU_SAMPLECOUNT_1 },
        .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1 },
    };
    return SDL_CreateGPUGraphicsPipeline(dev, &pi);
}
static SDL_GPUSampleCount sample_count(int n) { return n >= 4 ? SDL_GPU_SAMPLECOUNT_4 : n >= 2 ? SDL_GPU_SAMPLECOUNT_2 : SDL_GPU_SAMPLECOUNT_1; }
static void make_ms_pso(void) {
    if (gmsaa <= 1 || util_ms_count == gmsaa) return;
    if (util_copy_ms) SDL_ReleaseGPUGraphicsPipeline(dev, util_copy_ms);
    util_copy_ms = util_pipeline(util_fs_copy, gmsaa);
    if (!util_copy_ms) { fprintf(stderr, "stw: MSAA unavailable (%s)\n", SDL_GetError()); gmsaa = 1; return; }
    util_ms_count = gmsaa;
}

static SDL_GPUTexture *new_tex(uint32_t w, uint32_t h, SDL_GPUTextureFormat f, SDL_GPUTextureUsageFlags usage, int levels, int samples) {
    SDL_GPUTextureCreateInfo ti = { .type = SDL_GPU_TEXTURETYPE_2D, .format = f, .usage = usage, .width = w ? w : 1, .height = h ? h : 1,
                                    .layer_count_or_depth = 1, .num_levels = levels ? levels : 1, .sample_count = sample_count(samples) };
    return SDL_CreateGPUTexture(dev, &ti);
}

static int gpu_ready(void) {
    if (vbuf) return 1;
    if (!stw_gpu_device()) return 0;
    if (SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        depth_fmt = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    else depth_fmt = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    if (getenv("STW_RES")) { int v = atoi(getenv("STW_RES")); if (v >= 0 && v <= 4) gscale = res_quarters[v]; }
    else if (getenv("STW_SCALE")) { int v = atoi(getenv("STW_SCALE")); if (v >= 1 && v <= 4) gscale = 4 * v; }
    {
        StwSettings qs = stw_settings_get();
        q_bloomhq = getenv("STW_BLOOMHQ") ? atoi(getenv("STW_BLOOMHQ")) != 0 : qs.bloom_hq;
        int aa = getenv("STW_AA") ? atoi(getenv("STW_AA")) : qs.aa;
        gmsaa = aa == 2 ? 2 : aa == 3 ? 4 : 1;
        if (getenv("STW_MSAA")) gmsaa = atoi(getenv("STW_MSAA")) >= 4 ? 4 : atoi(getenv("STW_MSAA")) >= 2 ? 2 : 1;
        if (gmsaa > 1 && (!SDL_GPUTextureSupportsSampleCount(dev, COLOR_FMT, sample_count(gmsaa)) || !SDL_GPUTextureSupportsSampleCount(dev, depth_fmt, sample_count(gmsaa)))) gmsaa = 1;
    }
    util_vs = stw_shader_create(dev, UTIL_VS, SDL_GPU_SHADERSTAGE_VERTEX, (StwShaderRes){ 0 }, "utility vertex");
    util_fs_copy = stw_shader_create(dev, UTIL_FS_COPY, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .samplers = 1 }, "utility copy");
    util_fs_fill = stw_shader_create(dev, UTIL_FS_FILL, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .uniform_buffers = 1 }, "utility fill");
    if (!util_vs || !util_fs_copy || !util_fs_fill) { fprintf(stderr, "stw: utility shaders failed\n"); exit(1); }
    util_copy = util_pipeline(util_fs_copy, 1);
    util_fill = util_pipeline(util_fs_fill, 1);
    if (!util_copy || !util_fill) { fprintf(stderr, "stw: utility pipeline failed: %s\n", SDL_GetError()); exit(1); }
    make_ms_pso();
    SDL_GPUSamplerCreateInfo si = { .min_filter = SDL_GPU_FILTER_LINEAR, .mag_filter = SDL_GPU_FILTER_LINEAR, .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
                                    .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE };
    lin_clamp = SDL_CreateGPUSampler(dev, &si);
    white_tex = new_tex(1, 1, COLOR_FMT, SDL_GPU_TEXTUREUSAGE_SAMPLER, 1, 1);
    {
        SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = 4 };
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tci);
        uint32_t *p = SDL_MapGPUTransferBuffer(dev, tb, false); *p = 0xFFFFFFFFu; SDL_UnmapGPUTransferBuffer(dev, tb);
        SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = tb };
        SDL_GPUTextureRegion dst = { .texture = white_tex, .w = 1, .h = 1, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_SubmitGPUCommandBuffer(c);
        SDL_ReleaseGPUTransferBuffer(dev, tb);
    }
    SDL_GPUBufferCreateInfo bi = { .usage = SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = VRING_SIZE };
    SDL_GPUTransferBufferCreateInfo vti = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = VRING_SIZE };
    vstage = malloc(VRING_SIZE);
    vtb = SDL_CreateGPUTransferBuffer(dev, &vti);
    SDL_GPUBuffer *vb = SDL_CreateGPUBuffer(dev, &bi);
    if (!vb || !vtb || !vstage) { fprintf(stderr, "stw: cannot allocate the vertex buffer: %s\n", SDL_GetError()); exit(1); }
    pthread_t th;
    pthread_create(&th, NULL, fence_thread, NULL);
    pthread_detach(th);
    vbuf = vb;                                              /* last: gpu_ready() is true from here on */
    return 1;
}

static SDL_GPUCommandBuffer *open_cb(void) {
    if (!cb) { cb = SDL_AcquireGPUCommandBuffer(dev); cb_seq = submitted_seq + 1; cb_has_fence = 0; }
    return cb;
}

/* ---- the deferred pass ---- */
typedef struct { uint32_t mask, stride, base, pad; float cur[16][4]; } VInfo;
typedef struct {
    SDL_GPUGraphicsPipeline *pso;
    SDL_Rect sc;
    uint8_t sref;
    SDL_FColor bc;
    SDL_GPUTexture *tex[4];
    SDL_GPUSampler *smp[4];
    uint32_t ioff, nidx;
    float consts[192 * 4];
    float surf[12];
    VInfo vk;
    PshConsts k;
} DrawRec;
static struct { int open; SDL_GPUTexture *color, *resolve, *depth; } pass;
static DrawRec *recs;
static int nrecs, caprecs;

static void end_encoder(void) {                            /* encode the recorded pass into the command buffer */
    if (!pass.open) { release_grave(); return; }
    pass.open = 0;
    if (nrecs) {
        open_cb();
        void *p = SDL_MapGPUTransferBuffer(dev, vtb, true);
        memcpy(p, vstage, vring_off);
        SDL_UnmapGPUTransferBuffer(dev, vtb);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cb);
        SDL_GPUTransferBufferLocation src = { .transfer_buffer = vtb };
        SDL_GPUBufferRegion dst = { .buffer = vbuf, .size = (Uint32)vring_off };
        SDL_UploadToGPUBuffer(cp, &src, &dst, true);
        SDL_EndGPUCopyPass(cp);
        SDL_GPUColorTargetInfo ct = { .texture = pass.color, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
        if (pass.resolve) { ct.resolve_texture = pass.resolve; ct.store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE; }
        SDL_GPUDepthStencilTargetInfo dt = { .texture = pass.depth, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE,
                                             .stencil_load_op = SDL_GPU_LOADOP_LOAD, .stencil_store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ct, 1, pass.depth ? &dt : NULL);
        SDL_GPUGraphicsPipeline *bound = NULL;
        for (int i = 0; i < nrecs; i++) {
            DrawRec *r = &recs[i];
            if (r->pso != bound) { SDL_BindGPUGraphicsPipeline(rp, r->pso); SDL_BindGPUVertexStorageBuffers(rp, 0, &vbuf, 1); bound = r->pso; }
            SDL_SetGPUScissor(rp, &r->sc);
            SDL_SetGPUStencilReference(rp, r->sref);
            SDL_SetGPUBlendConstants(rp, r->bc);
            SDL_GPUBufferBinding ib = { .buffer = vbuf, .offset = r->ioff };
            SDL_BindGPUIndexBuffer(rp, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            SDL_GPUTextureSamplerBinding tb[8];
            for (int t = 0; t < 4; t++) { tb[t] = (SDL_GPUTextureSamplerBinding){ r->tex[t], r->smp[t] }; tb[4 + t] = (SDL_GPUTextureSamplerBinding){ r->tex[t], lin_clamp }; }
            SDL_BindGPUFragmentSamplers(rp, 0, tb, 8);
            SDL_PushGPUVertexUniformData(cb, 0, r->consts, sizeof r->consts);
            SDL_PushGPUVertexUniformData(cb, 1, r->surf, sizeof r->surf);
            SDL_PushGPUVertexUniformData(cb, 2, &r->vk, sizeof r->vk);
            SDL_PushGPUFragmentUniformData(cb, 0, &r->k, sizeof r->k);
            SDL_DrawGPUIndexedPrimitives(rp, r->nidx, 1, 0, 0, 0);
        }
        SDL_EndGPURenderPass(rp);
        draws_in_cb += nrecs;
    }
    nrecs = 0;
    vring_off = 0;
    pass.color = pass.resolve = pass.depth = NULL;
    release_grave();
}

/* Submit the open command buffer; optionally wait until everything submitted so far has completed. */
uint64_t gpu_wait_n[8], gpu_wait_ns[8];                  /* STW_FPS statistics: count and time of CPU waits on the GPU, by reason */
static void apply_downloads(uint64_t upto) {
    int j = 0;
    for (int i = 0; i < ndownloads; i++) {
        Download *d = &downloads[i];
        if (d->seq > upto) { downloads[j++] = *d; continue; }
        const uint8_t *p = SDL_MapGPUTransferBuffer(dev, d->tb, false);
        if (p) {
            for (uint32_t y = 0; y < d->h; y++) memcpy(G + d->addr + (size_t)y * d->pitch, p + (size_t)y * d->w * 4, (size_t)d->w * 4);
            SDL_UnmapGPUTransferBuffer(dev, d->tb);
        }
        SDL_ReleaseGPUTransferBuffer(dev, d->tb);
    }
    ndownloads = j;
}
static void flush_locked(int wait) {
    end_encoder();
    if (cb) {
        SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
        if (!f) fprintf(stderr, "stw: GPU submission failed: %s\n", SDL_GetError());
        pthread_mutex_lock(&fence_lock);
        submitted_seq = cb_seq;
        while ((subq_tail + 1) % 1024 == subq_head) pthread_cond_wait(&done_cv, &fence_lock);
        subq[subq_tail] = (Sub){ f, cb_seq };
        subq_tail = (subq_tail + 1) % 1024;
        pthread_cond_signal(&subq_cv);
        pthread_mutex_unlock(&fence_lock);
        cb = NULL; draws_in_cb = 0;
    }
    if (wait) {
        pthread_mutex_lock(&fence_lock);
        uint64_t want = submitted_seq;
        while (completed_seq < want) pthread_cond_wait(&done_cv, &fence_lock);
        fence_drain_locked(UINT64_MAX);
        pthread_mutex_unlock(&fence_lock);
        apply_downloads(want);
        for (int i = 0; i < ntargets; i++) targets[i].written = 0;
    }
}
static void resolve_all(void);
static void wait_gpu_ex(int why, int resolve) {
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    if (resolve) resolve_all();                             /* the CPU is about to look at guest memory: bring it up to date */
    flush_locked(1);
    clock_gettime(CLOCK_MONOTONIC, &b);
    gpu_wait_n[why]++; gpu_wait_ns[why] += (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ull + (b.tv_nsec - a.tv_nsec);
}
static void wait_gpu(int why) { wait_gpu_ex(why, why == 1 || why == 2); }

void gpu_fence(uint32_t addr, uint32_t value) {
    static int defer = -1;
    if (defer < 0) defer = getenv("STW_SYNCFENCE") == NULL;
    pthread_mutex_lock(&gpu_lock);
    if (!defer) { wait_gpu(0); __atomic_store_n((uint32_t *)(G + addr), value, __ATOMIC_RELEASE); pthread_mutex_unlock(&gpu_lock); return; }
    pthread_mutex_lock(&fence_lock);
    int idle = !pass.open && !cb && completed_seq >= submitted_seq;
    if (!vbuf || idle) {                                     /* nothing in flight: store now, after earlier fences */
        fence_drain_locked(UINT64_MAX);
        __atomic_store_n((uint32_t *)(G + addr), value, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&fence_lock);
    } else {
        int full = nfences >= 4096;
        pthread_mutex_unlock(&fence_lock);
        if (full) wait_gpu(0);
        open_cb();
        pthread_mutex_lock(&fence_lock);
        if (nfences < 4096) fences[nfences++] = (Fence){ cb_seq, addr, value };
        pthread_mutex_unlock(&fence_lock);
        cb_has_fence = 1;
        flush_locked(0);                                    /* submit now so the fence resolves as soon as the GPU gets there */
    }
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_wait_idle(void);
void gpu_sync_fences(void) {
    pthread_mutex_lock(&fence_lock);
    int pend = nfences > 0;
    pthread_mutex_unlock(&fence_lock);
    if (pend) gpu_wait_idle();
}
void gpu_sync(void) {
    if (!vbuf) return;
    pthread_mutex_lock(&gpu_lock);
    wait_gpu(1);
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_wait_idle(void) {
    if (!vbuf) return;
    pthread_mutex_lock(&gpu_lock);
    wait_gpu_ex(1, 0);
    pthread_mutex_unlock(&gpu_lock);
}

/* ---- render targets ---- */
static Target *find_target(uint32_t addr) {
    for (int i = 0; i < ntargets; i++) if (targets[i].addr == addr) return &targets[i];
    return NULL;
}
static SDL_GPUTexture *make_hi(uint32_t w, uint32_t h) {
    return new_tex(SCL(w), SCL(h), COLOR_FMT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, 1, 1);
}
/* Full-surface pass dst = src (linear filtered): upsample 1x -> hi, or downsample hi -> 1x. */
static void encode_copy(SDL_GPUTexture *src, SDL_GPUTexture *dst) {
    end_encoder();
    open_cb();
    SDL_GPUColorTargetInfo ct = { .texture = dst, .load_op = SDL_GPU_LOADOP_DONT_CARE, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ct, 1, NULL);
    SDL_BindGPUGraphicsPipeline(rp, util_copy);
    SDL_GPUTextureSamplerBinding b = { src, lin_clamp };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    draws_in_cb++;
}
/* Guest memory -> the 1x view (the CPU wrote the surface). */
static void upload_view(Target *tg) {
    end_encoder();
    open_cb();
    uint32_t w = tg->w, h = tg->h;
    SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = w * h * 4 };
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tci);
    if (!tb) return;
    uint8_t *p = SDL_MapGPUTransferBuffer(dev, tb, false);
    for (uint32_t y = 0; y < h; y++) memcpy(p + (size_t)y * w * 4, G + tg->addr + (size_t)y * tg->pitch, (size_t)w * 4);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cb);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = tb, .pixels_per_row = w, .rows_per_layer = h };
    SDL_GPUTextureRegion dst = { .texture = tg->view, .w = w, .h = h, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);
    SDL_ReleaseGPUTransferBuffer(dev, tb);                  /* freed by SDL once the upload has run */
}
/* The 1x view -> guest memory, applied after the next wait. */
static void download_view(Target *tg) {
    if (ndownloads >= 128) return;
    end_encoder();
    open_cb();
    uint32_t w = tg->w, h = tg->h;
    SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = w * h * 4 };
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tci);
    if (!tb) return;
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cb);
    SDL_GPUTextureRegion src = { .texture = tg->view, .w = w, .h = h, .d = 1 };
    SDL_GPUTextureTransferInfo dst = { .transfer_buffer = tb, .pixels_per_row = w, .rows_per_layer = h };
    SDL_DownloadFromGPUTexture(cp, &src, &dst);
    SDL_EndGPUCopyPass(cp);
    downloads[ndownloads++] = (Download){ tb, tg->addr, tg->pitch, w, h, cb_seq };
}
static void resolve_target(Target *tg) {
    if (!tg->dirty || !tg->hi) return;
    if (tg->hi != tg->view) encode_copy(tg->hi, tg->view);
    download_view(tg);
    tg->dirty = 0; tg->written = 1;
}
static void resolve_all(void) { for (int i = 0; i < ntargets; i++) resolve_target(&targets[i]); }

static SDL_GPUTexture *color_target(const GpuDraw *d) {
    Target *tg = find_target(d->color_addr);
    if (tg && tg->view && tg->pitch == d->color_pitch && tg->w == d->width && tg->h == d->height && tg->scale == gscale) {
        if (tg->stale) {                                                     /* the CPU wrote the 1x memory */
            upload_view(tg);
            if (tg->hi != tg->view) encode_copy(tg->view, tg->hi);
            tg->ms_stale = 1;
        }
        tg->stale = 0;
        return tg->hi;
    }
    if (tg) resolve_target(tg);                                      /* a different surface takes over this address: keep the old content in memory */
    uint64_t k = h64w(h64w(h64w(h64w(1, d->color_addr), d->color_pitch), d->width), d->height);
    SDL_GPUTexture *t = map_get(&view_cache, k);
    if (!t) {
        t = new_tex(d->width, d->height, COLOR_FMT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, 1, 1);
        if (!t) return NULL;
        map_put(&view_cache, k, t);
    }
    if (!tg && ntargets < 64) tg = &targets[ntargets++];
    if (tg) {
        if (tg->hi && tg->hi != tg->view) bury(tg->hi);
        if (tg->ms) bury(tg->ms);
        tg->addr = d->color_addr; tg->pitch = d->color_pitch; tg->w = d->width; tg->h = d->height; tg->view = t; tg->hi = t; tg->ms = NULL;
        tg->ms_stale = 1; tg->written = 0; tg->dirty = 0; tg->stale = 0; tg->scale = gscale;
        upload_view(tg);                                             /* start from whatever the 1x memory holds */
        if (gscale > 4) {
            SDL_GPUTexture *hi = make_hi(d->width, d->height);
            if (!hi) return NULL;
            encode_copy(t, hi);
            tg->hi = hi;
        }
        return tg->hi;
    }
    return t;
}
static inline int ms_on(uint32_t w, uint32_t h) { return gmsaa > 1 && w >= 640 && h >= 480; }
static SDL_GPUTexture *depth_target(uint32_t addr, uint32_t w, uint32_t h, int create) {
    int ms = ms_on(w, h);
    w = SCL(w); h = SCL(h);
    uint64_t key = h64w(h64w(h64w(h64w(2, addr), w), h), ms ? gmsaa : 1);
    SDL_GPUTexture *t = map_get(&depth_cache, key);
    if (!t && create) {
        t = new_tex(w, h, depth_fmt, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, 1, ms ? gmsaa : 1);
        map_put(&depth_cache, key, t);
    }
    return t;
}
static SDL_GPUTexture *ensure_ms(Target *tg) {
    if (!tg->ms) {
        tg->ms = new_tex(SCL(tg->w), SCL(tg->h), COLOR_FMT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, 1, gmsaa);
        if (!tg->ms) return NULL;
        if (getenv("STW_MSDEBUG")) fprintf(stderr, "[msaa] target %#x %ux%u -> %ux%u x%d\n", tg->addr, tg->w, tg->h, SCL(tg->w), SCL(tg->h), gmsaa);
        tg->ms_stale = 1;
    }
    if (tg->ms_stale) {
        end_encoder();
        open_cb();
        SDL_GPUColorTargetInfo ct = { .texture = tg->ms, .load_op = SDL_GPU_LOADOP_DONT_CARE, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ct, 1, NULL);
        SDL_BindGPUGraphicsPipeline(rp, util_copy_ms);
        SDL_GPUTextureSamplerBinding b = { tg->hi, lin_clamp };
        SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
        SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
        SDL_EndGPURenderPass(rp);
        draws_in_cb++;
        tg->ms_stale = 0;
    }
    return tg->ms;
}

void gpu_clear_depth(uint32_t zeta_addr, uint32_t width, uint32_t height, float depth, uint32_t stencil, int mask) {
    if (!mask || !gpu_ready()) return;
    pthread_mutex_lock(&gpu_lock);
    SDL_GPUTexture *dt = depth_target(zeta_addr, width, height, 1);
    if (dt) {
        end_encoder();
        open_cb();
        SDL_GPUDepthStencilTargetInfo di = { .texture = dt, .clear_depth = depth, .load_op = (mask & 1) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD,
                                             .store_op = SDL_GPU_STOREOP_STORE, .stencil_load_op = (mask & 2) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD,
                                             .stencil_store_op = SDL_GPU_STOREOP_STORE, .clear_stencil = (Uint8)stencil };
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cb, NULL, 0, &di));
        draws_in_cb++;
    }
    pthread_mutex_unlock(&gpu_lock);
}

int gpu_clear_color(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t argb) {
    if (!gpu_ready() || !width || !height || !pitch) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    GpuDraw tmp; memset(&tmp, 0, sizeof tmp);
    tmp.color_addr = addr; tmp.color_pitch = pitch; tmp.width = width; tmp.height = height;
    SDL_GPUTexture *ct = color_target(&tmp);
    if (ct) {
        end_encoder();
        open_cb();
        SDL_GPUColorTargetInfo ci = { .texture = ct, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE,
                                      .clear_color = { ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, (argb >> 24) / 255.f } };
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cb, &ci, 1, NULL));
        draws_in_cb++;
        Target *tg = find_target(addr);
        if (tg) { tg->dirty = 1; tg->ms_stale = 1; }
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}

int gpu_clear_color_rect(uint32_t addr, uint32_t pitch, uint32_t width, uint32_t height, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t argb) {
    if (!gpu_ready() || !width || !height || !pitch || x1 < x0 || y1 < y0) return 0;
    pthread_mutex_lock(&gpu_lock);
    int ok = 0;
    GpuDraw tmp; memset(&tmp, 0, sizeof tmp);
    tmp.color_addr = addr; tmp.color_pitch = pitch; tmp.width = width; tmp.height = height;
    SDL_GPUTexture *ct = color_target(&tmp);
    if (ct) {
        end_encoder();
        open_cb();
        SDL_GPUColorTargetInfo ci = { .texture = ct, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cb, &ci, 1, NULL);
        SDL_BindGPUGraphicsPipeline(rp, util_fill);
        if (x1 >= width) x1 = width - 1;
        if (y1 >= height) y1 = height - 1;
        SDL_Rect sr = { (int)SCL(x0), (int)SCL(y0), (int)(SCL(x1 + 1) - SCL(x0)), (int)(SCL(y1 + 1) - SCL(y0)) };
        SDL_SetGPUScissor(rp, &sr);
        float c[4] = { ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f, (argb >> 24) / 255.f };
        SDL_PushGPUFragmentUniformData(cb, 0, c, sizeof c);
        SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
        SDL_EndGPURenderPass(rp);
        draws_in_cb++;
        Target *tg = find_target(addr);
        if (tg) { tg->dirty = 1; tg->ms_stale = 1; }
        ok = 1;
    }
    pthread_mutex_unlock(&gpu_lock);
    return ok;
}
void gpu_cpu_wrote(uint32_t addr, uint32_t bytes) {
    pthread_mutex_lock(&gpu_lock);
    for (int i = 0; i < ntargets; i++)
        if (addr < targets[i].addr + targets[i].pitch * targets[i].h && targets[i].addr < addr + bytes) { targets[i].stale = 1; targets[i].dirty = 0; }
    pthread_mutex_unlock(&gpu_lock);
}

static void release_tex(void *t) { SDL_ReleaseGPUTexture(dev, t); }
void gpu_set_msaa(int n) {
    if (!gpu_ready()) return;
    int c = n >= 4 ? 4 : n >= 2 ? 2 : 1;
    pthread_mutex_lock(&gpu_lock);
    if (c != gmsaa && (c == 1 || (SDL_GPUTextureSupportsSampleCount(dev, COLOR_FMT, sample_count(c)) && SDL_GPUTextureSupportsSampleCount(dev, depth_fmt, sample_count(c))))) {
        wait_gpu(1);
        gmsaa = c;
        for (int i = 0; i < ntargets; i++) { if (targets[i].ms) SDL_ReleaseGPUTexture(dev, targets[i].ms); targets[i].ms = NULL; targets[i].ms_stale = 1; }
        map_clear(&depth_cache, release_tex);
        make_ms_pso();
    }
    pthread_mutex_unlock(&gpu_lock);
}
void gpu_set_bloomhq(int on) { q_bloomhq = on; }
int gpu_res(void) { for (int i = 0; i < 5; i++) if (res_quarters[i] == gscale) return i; return 2; }
void gpu_set_res(int idx) {
    if (idx < 0 || idx > 4 || !gpu_ready()) return;
    int s = res_quarters[idx];
    pthread_mutex_lock(&gpu_lock);
    if (s != gscale) {
        wait_gpu(1);
        for (int i = 0; i < ntargets; i++) {
            if (targets[i].hi && targets[i].hi != targets[i].view) SDL_ReleaseGPUTexture(dev, targets[i].hi);
            if (targets[i].ms) SDL_ReleaseGPUTexture(dev, targets[i].ms);
            targets[i].hi = NULL; targets[i].ms = NULL; targets[i].scale = 0; targets[i].dirty = 0;
        }
        map_clear(&depth_cache, release_tex);
        gscale = s;
    }
    pthread_mutex_unlock(&gpu_lock);
}

void *gpu_scanout_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t *tw, uint32_t *th) {
    void *r = NULL;
    pthread_mutex_lock(&gpu_lock);
    Target *tg = find_target(addr);
    if (tg && tg->hi && tg->scale == gscale && tg->w == w && tg->h == h && !tg->stale && (tg->hi != tg->view || gscale == 4)) {
        r = tg->hi;
        *tw = SCL(w); *th = SCL(h);
    }
    pthread_mutex_unlock(&gpu_lock);
    return r;
}
void *gpu_read_hi(uint32_t addr, uint32_t *tw, uint32_t *th) {
    void *out = NULL;
    pthread_mutex_lock(&gpu_lock);
    Target *tg = find_target(addr);
    if (tg && tg->hi) {
        uint32_t w = SCL(tg->w), h = SCL(tg->h);
        end_encoder();
        open_cb();
        SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = w * h * 4 };
        SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tci);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cb);
        SDL_GPUTextureRegion src = { .texture = tg->hi, .w = w, .h = h, .d = 1 };
        SDL_GPUTextureTransferInfo dst = { .transfer_buffer = tb, .pixels_per_row = w, .rows_per_layer = h };
        SDL_DownloadFromGPUTexture(cp, &src, &dst);
        SDL_EndGPUCopyPass(cp);
        wait_gpu_ex(1, 0);
        const void *p = SDL_MapGPUTransferBuffer(dev, tb, false);
        out = malloc((size_t)w * h * 4);
        if (out && p) memcpy(out, p, (size_t)w * h * 4);
        SDL_UnmapGPUTransferBuffer(dev, tb);
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        *tw = w; *th = h;
    }
    pthread_mutex_unlock(&gpu_lock);
    return out;
}

/* ---- textures ---- */
static uint32_t deposit(uint32_t v, uint32_t mask) {
    uint32_t r = 0;
    for (uint32_t bit = 1; mask; mask &= mask - 1, bit <<= 1) if (v & bit) r |= mask & -mask;
    return r;
}
static void swizzle_masks(uint32_t w, uint32_t h, uint32_t *mx, uint32_t *my) {
    uint32_t x = 0, y = 0, bit = 1, mb = 1;
    int done;
    do {
        done = 1;
        if (bit < w) { x |= mb; mb <<= 1; done = 0; }
        if (bit < h) { y |= mb; mb <<= 1; done = 0; }
        bit <<= 1;
    } while (!done);
    *mx = x; *my = y;
}
static uint32_t pack(uint32_t a, uint32_t r, uint32_t g, uint32_t b) { return a << 24 | r << 16 | g << 8 | b; }
static uint32_t c565(uint16_t v) { return pack(255, ((v >> 11) & 31) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31); }

static void dxt_color_block(const uint8_t *b, uint32_t out[16], int dxt1) {
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint32_t p[4], a = c565(c0), c = c565(c1);
    p[0] = a; p[1] = c;
    int r0 = (a >> 16) & 255, g0 = (a >> 8) & 255, b0 = a & 255, r1 = (c >> 16) & 255, g1 = (c >> 8) & 255, b1 = c & 255;
    if (!dxt1 || c0 > c1) {
        p[2] = pack(255, (2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3);
        p[3] = pack(255, (r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3);
    } else { p[2] = pack(255, (r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2); p[3] = 0; }
    uint32_t bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) out[i] = p[(bits >> (2 * i)) & 3];
}
static int tex_bpp(uint32_t col) {
    switch (col) {
    case 0x06: case 0x07: case 0x12: case 0x1E: case 0x3A: case 0x3B: case 0x3C: case 0x3F: case 0x40: case 0x41: return 4;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1C: case 0x1D: case 0x1A: case 0x20: case 0x17: case 0x28: case 0x29: return 2;
    case 0x00: case 0x01: case 0x13: case 0x19: case 0x1B: case 0x1F: return 1;
    default: return 0;
    }
}
static size_t level_bytes(uint32_t col, uint32_t w, uint32_t h) {
    if (col == 0x0C || col == 0x0E || col == 0x0F) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * (col == 0x0C ? 8 : 16);
    return (size_t)w * h * tex_bpp(col);
}
static uint32_t *decode_level(const GpuTex *t, uint32_t addr, uint32_t w, uint32_t h) {
    uint32_t col = t->format;
    if (!w || !h || w > 4096 || h > 4096) return NULL;
    uint32_t *out = malloc((size_t)w * h * 4);
    const uint8_t *src = G + addr;
    int dxt = col == 0x0C || col == 0x0E || col == 0x0F;
    if (dxt) {
        uint32_t bs = col == 0x0C ? 8 : 16;
        for (uint32_t by = 0; by < (h + 3) / 4; by++)
            for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                const uint8_t *b = src + (size_t)(by * ((w + 3) / 4) + bx) * bs;
                uint32_t px[16];
                dxt_color_block(b + (bs == 16 ? 8 : 0), px, col == 0x0C);
                for (int i = 0; i < 16; i++) {
                    uint32_t a = 255;
                    if (col == 0x0E) { uint8_t n = (b[i / 2] >> ((i & 1) * 4)) & 15; a = n * 17; }
                    else if (col == 0x0F) {
                        uint8_t a0 = b[0], a1 = b[1], al[8];
                        al[0] = a0; al[1] = a1;
                        if (a0 > a1) for (int k = 1; k < 7; k++) al[k + 1] = ((7 - k) * a0 + k * a1) / 7;
                        else { for (int k = 1; k < 5; k++) al[k + 1] = ((5 - k) * a0 + k * a1) / 5; al[6] = 0; al[7] = 255; }
                        uint64_t bits = 0;
                        for (int k = 0; k < 6; k++) bits |= (uint64_t)b[2 + k] << (8 * k);
                        a = al[(bits >> (3 * i)) & 7];
                    }
                    uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h) out[y * w + x] = (px[i] & 0x00FFFFFFu) | (col == 0x0C ? (px[i] & 0xFF000000u) : a << 24);
                }
            }
        return out;
    }
    int bpp = tex_bpp(col);
    if (!bpp) { static uint32_t seen; if (!(seen & (1u << (col & 31)))) { seen |= 1u << (col & 31); fprintf(stderr, "stw: texture format %#x not decoded yet\n", col); } free(out); return NULL; }
    uint32_t mx = 0, my = 0;
    if (t->swizzled) swizzle_masks(w, h, &mx, &my);
    uint32_t pitch = t->pitch ? t->pitch : w * bpp;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = t->swizzled ? src + (size_t)(deposit(x, mx) + deposit(y, my)) * bpp : src + (size_t)y * pitch + (size_t)x * bpp;
            uint32_t v = 0;
            switch (col) {
            case 0x06: case 0x12: memcpy(&v, p, 4); break;
            case 0x07: case 0x1E: memcpy(&v, p, 4); v |= 0xFF000000u; break;
            case 0x3A: case 0x3F: v = pack(p[3], p[0], p[1], p[2]); break;
            case 0x3B: case 0x40: v = pack(p[0], p[1], p[2], p[3]); break;
            case 0x3C: case 0x41: v = pack(p[0], p[3], p[2], p[1]); break;
            case 0x05: case 0x11: { uint16_t s; memcpy(&s, p, 2); v = c565(s); } break;
            case 0x02: case 0x10: { uint16_t s; memcpy(&s, p, 2); v = pack((s >> 15) * 255, ((s >> 10) & 31) * 255 / 31, ((s >> 5) & 31) * 255 / 31, (s & 31) * 255 / 31); } break;
            case 0x03: case 0x1C: { uint16_t s; memcpy(&s, p, 2); v = pack(255, ((s >> 10) & 31) * 255 / 31, ((s >> 5) & 31) * 255 / 31, (s & 31) * 255 / 31); } break;
            case 0x04: case 0x1D: { uint16_t s; memcpy(&s, p, 2); v = pack(((s >> 12) & 15) * 17, ((s >> 8) & 15) * 17, ((s >> 4) & 15) * 17, (s & 15) * 17); } break;
            case 0x00: case 0x13: v = pack(255, p[0], p[0], p[0]); break;
            case 0x19: case 0x1F: v = pack(p[0], 255, 255, 255); break;
            case 0x01: case 0x1B: v = pack(p[0], p[0], p[0], p[0]); break;
            case 0x1A: case 0x20: v = pack(p[1], p[0], p[0], p[0]); break;
            case 0x17: case 0x28: v = pack(p[1], p[0], p[1], p[0]); break;
            case 0x29: v = pack(p[1], p[1], p[0], p[0]); break;
            }
            out[y * w + x] = v;
        }
    return out;
}

/* Aliasing: a texture that is exactly a render target is sampled from that target's hi texture (no CPU copy; the GPU orders the work).
 * X8R8G8B8 and R8G8B8A8 reads of an A8R8G8B8 target get their channels fixed in the shader (tex_flags.w), as Metal did with swizzled views. */
static SDL_GPUTexture *cur_ct;
static int tex_swz;                                         /* swizzle mode of the last get_texture() */
static SDL_GPUTexture *target_texture(const GpuTex *t) {
    int linear32 = t->format == 0x12 || t->format == 0x1E || t->format == 0x41;
    if (!linear32) return NULL;
    Target *tg = find_target(t->addr);
    if (!tg || !tg->hi || tg->pitch != t->pitch || tg->w != t->width || tg->h != t->height || tg->scale != gscale) return NULL;
    if (tg->hi == cur_ct) return NULL;                      /* feedback loop: fall back to a CPU snapshot */
    if (tg->stale) return NULL;                             /* the CPU's pixels are newer: read guest memory instead */
    tex_swz = t->format == 0x1E ? 1 : t->format == 0x41 ? 2 : 0;
    return tg->hi;
}
static size_t tex_src_bytes(const GpuTex *t, uint32_t nlev) {
    uint32_t w = t->width, h = t->height;
    int dxt = t->format == 0x0C || t->format == 0x0E || t->format == 0x0F;
    size_t bytes = 0;
    if (!t->swizzled && !dxt) bytes = t->pitch ? (size_t)t->pitch * h : level_bytes(t->format, w, h);
    else for (uint32_t l = 0, lw = w, lh = h; l < nlev; l++, lw = lw > 1 ? lw >> 1 : 1, lh = lh > 1 ? lh >> 1 : 1) bytes += level_bytes(t->format, lw, lh);
    if (!bytes) bytes = (size_t)w * h * 4;
    return bytes > (1u << 24) ? (1u << 24) : bytes;
}
static void upload_level(SDL_GPUCopyPass *cp, SDL_GPUTexture *tex, uint32_t level, const uint32_t *px, uint32_t w, uint32_t h) {
    SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = w * h * 4 };
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &tci);
    if (!tb) return;
    void *p = SDL_MapGPUTransferBuffer(dev, tb, false);
    memcpy(p, px, (size_t)w * h * 4);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = tb, .pixels_per_row = w, .rows_per_layer = h };
    SDL_GPUTextureRegion dst = { .texture = tex, .mip_level = level, .w = w, .h = h, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_ReleaseGPUTransferBuffer(dev, tb);
}
static int tex_was_alias;
static const GpuDraw *dbg_d;
static SDL_GPUTexture *get_texture(const GpuTex *t) {
    tex_was_alias = 0;
    tex_swz = 0;
    if (!t->enabled) return white_tex;
    SDL_GPUTexture *alias = target_texture(t);
    if (alias) { tex_was_alias = 1; return alias; }
    uint32_t w = t->width, h = t->height;
    int snap = 0;
    for (int i = 0; i < ntargets; i++)                     /* a snapshot of render-target memory: bring guest memory up to date first */
        if ((targets[i].written || targets[i].dirty) && t->addr < targets[i].addr + targets[i].pitch * targets[i].h && targets[i].addr < t->addr + w * h * 4) {
            static int tw = -1; if (tw < 0) tw = getenv("STW_TEXWAIT") != NULL;
            if (tw) fprintf(stderr, "[texwait] prog=%#x color=%#x blend=%d depth=%d verts=%u tex fmt=%#x %ux%u pitch=%#x @%#x vs target @%#x %ux%u pitch=%#x\n", dbg_d->psh.stage_program, dbg_d->color_addr, dbg_d->blend_enable, dbg_d->depth_enable, dbg_d->nverts, t->format, w, h, t->pitch, t->addr, targets[i].addr, targets[i].w, targets[i].h, targets[i].pitch);
            wait_gpu(2);
            snap = 1;
            break;
        }
    uint32_t nlev = 1;
    if ((t->swizzled || t->format == 0x0C || t->format == 0x0E || t->format == 0x0F) && t->mip_levels > 1 && !t->cube) {
        uint32_t maxl = 1, m = w > h ? w : h;
        while (m > 1) { m >>= 1; maxl++; }
        nlev = t->mip_levels < maxl ? t->mip_levels : maxl;
    }
    size_t bytes = tex_src_bytes(t, nlev);
    uint64_t key = h64w(h64w(h64w(h64w(4, t->addr), t->format), (uint64_t)w << 16 | h), t->pitch);
    TexEnt *ent = map_get(&tex_cache, key);
    /* Hashing the whole texture for every draw that binds it is costly (thousands of draws a frame): a texture is checked once a frame.
     * A snapshot of render-target memory can change between draws of the same frame, so it is always checked. */
    uint32_t now = nv2a_frames() + 1;
    if (ent && !snap && ent->seen == now && ent->bytes == bytes) return ent->tex;
    uint64_t hash = hash_mem(G + t->addr, bytes);
    if (ent && ent->hash == hash && ent->bytes == bytes) { ent->seen = now; return ent->tex; }
    uint32_t *px = decode_level(t, t->addr, w, h);
    if (!px) return white_tex;
    if (getenv("STW_DUMPTEX") && t->format == strtoul(getenv("STW_DUMPTEX"), NULL, 16)) {
        char name[128];
        snprintf(name, sizeof name, "/tmp/tex_%x_%x.ppm", t->format, t->addr);
        FILE *f = fopen(name, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            for (uint32_t i = 0; i < w * h; i++) { fputc((px[i] >> 16) & 255, f); fputc((px[i] >> 8) & 255, f); fputc(px[i] & 255, f); }
            fclose(f);
        }
    }
    if (getenv("STW_TEXTRACE"))
        fprintf(stderr, "[tex] decode fmt=%#x %ux%u pitch=%#x @%#x: src bytes %02x %02x %02x %02x -> %08x\n", t->format, w, h, t->pitch, t->addr,
                G[t->addr], G[t->addr + 1], G[t->addr + 2], G[t->addr + 3], px[0]);
    SDL_GPUTexture *tex = new_tex(w, h, COLOR_FMT, SDL_GPU_TEXTUREUSAGE_SAMPLER, (int)nlev, 1);
    if (!tex) { free(px); return white_tex; }
    open_cb();                                             /* uploads go ahead of the pass that samples them (no render pass is open while recording) */
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cb);
    upload_level(cp, tex, 0, px, w, h);
    free(px);
    uint32_t lw = w, lh = h; uint32_t addr = t->addr + (uint32_t)level_bytes(t->format, w, h);
    for (uint32_t l = 1; l < nlev; l++) {
        lw = lw > 1 ? lw >> 1 : 1; lh = lh > 1 ? lh >> 1 : 1;
        uint32_t *lp = decode_level(t, addr, lw, lh);
        if (lp) { upload_level(cp, tex, l, lp, lw, lh); free(lp); }
        addr += (uint32_t)level_bytes(t->format, lw, lh);
    }
    SDL_EndGPUCopyPass(cp);
    if (!ent) { ent = calloc(1, sizeof *ent); map_put(&tex_cache, key, ent); }
    else bury(ent->tex);
    ent->tex = tex; ent->hash = hash; ent->bytes = bytes; ent->seen = now;
    return tex;
}

static SDL_GPUSamplerAddressMode addr_mode(uint32_t m) {
    switch (m) { case 2: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT; case 3: case 4: case 5: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;   /* 4: border (SDL_GPU has none) */
                 default: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT; }
}
static SDL_GPUSampler *get_sampler(const GpuTex *t) {
    uint32_t mn = (t->filter >> 16) & 0xFF, mg = (t->filter >> 24) & 0xF, u = t->address & 0xF, v = (t->address >> 8) & 0xF;
    uint32_t mips = t->swizzled || t->format == 0x0C || t->format == 0x0E || t->format == 0x0F ? t->mip_levels : 1;
    uint64_t key = (uint64_t)mn << 48 | (uint64_t)mg << 32 | (uint64_t)u << 16 | v | (uint64_t)(mips > 1) << 40;
    SDL_GPUSampler *s = map_get(&sampler_cache, key);
    if (s) return s;
    SDL_GPUSamplerCreateInfo d = {0};
    d.min_filter = (mn == 1 || mn == 3 || mn == 5) ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    int mipmapped = mips > 1 && mn >= 3;
    d.mipmap_mode = (mn == 5 || mn == 6) ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    d.mag_filter = (mg == 1) ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    d.address_mode_u = addr_mode(u); d.address_mode_v = addr_mode(v); d.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    d.min_lod = 0; d.max_lod = mipmapped ? 1000.f : 0.f;   /* not mip-mapped: level 0 only */
    static int aniso = -1;
    if (aniso < 0) aniso = getenv("STW_ANISO") ? atoi(getenv("STW_ANISO")) : 8;
    if (aniso > 1 && mipmapped && d.min_filter == SDL_GPU_FILTER_LINEAR && d.mag_filter == SDL_GPU_FILTER_LINEAR) {
        d.enable_anisotropy = true; d.max_anisotropy = (float)(aniso > 16 ? 16 : aniso);
    }
    s = SDL_CreateGPUSampler(dev, &d);
    map_put(&sampler_cache, key, s);
    return s;
}

/* ---- pipeline state ---- */
static SDL_GPUBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 0: return SDL_GPU_BLENDFACTOR_ZERO; case 1: return SDL_GPU_BLENDFACTOR_ONE;
    case 0x300: return SDL_GPU_BLENDFACTOR_SRC_COLOR; case 0x301: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return SDL_GPU_BLENDFACTOR_SRC_ALPHA; case 0x303: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return SDL_GPU_BLENDFACTOR_DST_ALPHA; case 0x305: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return SDL_GPU_BLENDFACTOR_DST_COLOR; case 0x307: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: case 0x8003: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;              /* constant alpha: the constants are set to (a, a, a, a) */
    case 0x8002: case 0x8004: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}
static SDL_GPUCompareOp cmp_func(uint32_t f) {
    switch (f) { case 0x200: return SDL_GPU_COMPAREOP_NEVER; case 0x201: return SDL_GPU_COMPAREOP_LESS; case 0x202: return SDL_GPU_COMPAREOP_EQUAL;
                 case 0x203: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL; case 0x204: return SDL_GPU_COMPAREOP_GREATER; case 0x205: return SDL_GPU_COMPAREOP_NOT_EQUAL;
                 case 0x206: return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; default: return SDL_GPU_COMPAREOP_ALWAYS; }
}
static SDL_GPUStencilOp stencil_op(uint32_t op) {
    switch (op) { case 0x0000: return SDL_GPU_STENCILOP_ZERO; case 0x1E01: return SDL_GPU_STENCILOP_REPLACE; case 0x1E02: return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
                  case 0x1E03: return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP; case 0x150A: return SDL_GPU_STENCILOP_INVERT; case 0x8507: return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
                  case 0x8508: return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP; default: return SDL_GPU_STENCILOP_KEEP; }
}

static SDL_GPUGraphicsPipeline *get_pso(const GpuDraw *d, int ns) {
    uint64_t hv = h64w(h64(d->vsh, 136 * 4 * sizeof(uint32_t), 1469598103934665603ull), d->vsh_start);
    uint64_t hf = h64(&d->psh.control, sizeof d->psh.control, 7);
    hf = h64(d->psh.rgb_icw, sizeof d->psh.rgb_icw, hf); hf = h64(d->psh.rgb_ocw, sizeof d->psh.rgb_ocw, hf);
    hf = h64(d->psh.alpha_icw, sizeof d->psh.alpha_icw, hf); hf = h64(d->psh.alpha_ocw, sizeof d->psh.alpha_ocw, hf);
    hf = h64w(h64w(h64w(hf, d->psh.final0), d->psh.final1), d->psh.stage_program);
    hf = h64w(h64w(hf, d->psh.alpha_test), d->psh.alpha_func);
    hf = h64w(hf, d->psh.other_stage_input);
    uint64_t h = h64w(hv, hf);
    h = h64w(h, ns);
    h = h64w(h64w(h64w(h64w(h64w(h, d->blend_enable), d->blend_src), d->blend_dst), d->blend_eq), d->color_mask);
    /* state SDL_GPU bakes into pipelines (Metal set it on the encoder) */
    h = h64w(h64w(h, d->depth_enable ? d->depth_func : 0x207), d->depth_enable && d->depth_write);
    if (d->stencil_enable) {
        h = h64w(h64w(h64w(h64w(h64w(h, d->stencil_func), d->stencil_rmask), d->stencil_wmask), d->stencil_fail), d->stencil_zfail);
        h = h64w(h, d->stencil_zpass);
    }
    h = h64w(h64w(h64w(h, d->cull_enable ? d->cull_face : 0), d->front_face), d->poly_off_fill);
    if (d->poly_off_fill) { uint32_t a, b; memcpy(&a, &d->poly_off_scale, 4); memcpy(&b, &d->poly_off_bias, 4); h = h64w(h64w(h, a), b); }
    SDL_GPUGraphicsPipeline *p = map_get(&pso_cache, h);
    if (p) return p;
    SDL_GPUShader *vs = map_get(&vs_cache, hv);
    if (!vs) {
        char *src = vsh_to_glsl(d->vsh, d->vsh_start, 136);
        vs = stw_shader_create(dev, src, SDL_GPU_SHADERSTAGE_VERTEX, (StwShaderRes){ .storage_buffers = 1, .uniform_buffers = 3 }, "vertex program");
        free(src);
        if (!vs) return NULL;
        map_put(&vs_cache, hv, vs);
    }
    SDL_GPUShader *fs = map_get(&fs_cache, hf);
    if (!fs) {
        char *src = psh_to_glsl(&d->psh);
        if (getenv("STW_SHADERLOG") && d->psh.stage_program == strtoul(getenv("STW_SHADERLOG"), NULL, 16)) fprintf(stderr, "---- fragment ----\n%s\n", src);
        fs = stw_shader_create(dev, src, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .samplers = 8, .uniform_buffers = 1 }, "register combiners");
        free(src);
        if (!fs) return NULL;
        map_put(&fs_cache, hf, fs);
    }
    SDL_GPUColorTargetDescription ct = { .format = COLOR_FMT };
    SDL_GPUColorComponentFlags m = 0;
    if (d->color_mask & (1u << 16)) m |= SDL_GPU_COLORCOMPONENT_R;
    if (d->color_mask & (1u << 8)) m |= SDL_GPU_COLORCOMPONENT_G;
    if (d->color_mask & 1u) m |= SDL_GPU_COLORCOMPONENT_B;
    if (d->color_mask & (1u << 24)) m |= SDL_GPU_COLORCOMPONENT_A;
    ct.blend_state.color_write_mask = m;                   /* a zero mask really means "write no colour" (depth-only passes) */
    ct.blend_state.enable_color_write_mask = true;
    if (d->blend_enable) {
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = ct.blend_state.src_alpha_blendfactor = blend_factor(d->blend_src);
        ct.blend_state.dst_color_blendfactor = ct.blend_state.dst_alpha_blendfactor = blend_factor(d->blend_dst);
        SDL_GPUBlendOp op;
        switch (d->blend_eq) {
        case 0x800A: op = SDL_GPU_BLENDOP_SUBTRACT; break;
        case 0x800B: op = SDL_GPU_BLENDOP_REVERSE_SUBTRACT; break;
        case 0x8007: op = SDL_GPU_BLENDOP_MIN; break;
        case 0x8008: op = SDL_GPU_BLENDOP_MAX; break;
        default: op = SDL_GPU_BLENDOP_ADD; break;
        }
        ct.blend_state.color_blend_op = ct.blend_state.alpha_blend_op = op;
    }
    static int noclamp = -1;                                /* STW_NOCLAMP=1: clip at the near/far planes again */
    if (noclamp < 0) noclamp = getenv("STW_NOCLAMP") != NULL;
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader = vs, .fragment_shader = fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .rasterizer_state = {
            .fill_mode = SDL_GPU_FILLMODE_FILL,
            .cull_mode = !d->cull_enable ? SDL_GPU_CULLMODE_NONE : d->cull_face == 0x404 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK,
            .front_face = d->front_face == 0x901 ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE,
            .enable_depth_bias = d->poly_off_fill != 0,
            .depth_bias_constant_factor = d->poly_off_fill ? d->poly_off_bias : 0, .depth_bias_slope_factor = d->poly_off_fill ? d->poly_off_scale : 0,
            /* NV2A does not clip primitives against the near/far planes, it clamps depth (xemu enables GL_DEPTH_CLAMP); zfail shadow volumes rely on it */
            .enable_depth_clip = noclamp != 0,
        },
        .multisample_state = { .sample_count = sample_count(ns) },
        .depth_stencil_state = {
            .compare_op = d->depth_enable ? cmp_func(d->depth_func) : SDL_GPU_COMPAREOP_ALWAYS,
            .enable_depth_test = true, .enable_depth_write = d->depth_enable && d->depth_write,
            .enable_stencil_test = d->stencil_enable != 0,
            .compare_mask = (Uint8)d->stencil_rmask, .write_mask = (Uint8)d->stencil_wmask,
        },
        .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1, .depth_stencil_format = depth_fmt, .has_depth_stencil_target = true },
    };
    if (d->stencil_enable) {
        SDL_GPUStencilOpState so = { .fail_op = stencil_op(d->stencil_fail), .pass_op = stencil_op(d->stencil_zpass),
                                     .depth_fail_op = stencil_op(d->stencil_zfail), .compare_op = cmp_func(d->stencil_func) };
        pi.depth_stencil_state.front_stencil_state = pi.depth_stencil_state.back_stencil_state = so;
    }
    p = SDL_CreateGPUGraphicsPipeline(dev, &pi);
    if (!p) { fprintf(stderr, "stw: pipeline failed: %s\n", SDL_GetError()); return NULL; }
    map_put(&pso_cache, h, p);
    return p;
}

/* ---- widescreen (see the comment in the Metal renderer's history: the picture is anamorphic, 2D elements are squeezed by 3/4) ---- */
int gpu_widescreen(void) {
    static int w = -1;
    if (w < 0) w = getenv("STW_WIDE") ? atoi(getenv("STW_WIDE")) != 0 : stw_settings_get().widescreen;
    return w;
}
static int vsh_length(const GpuDraw *d) {
    int n = 0;
    for (int i = d->vsh_start; i < 136; i++) { n++; if (d->vsh[i * 4 + 3] & 1) break; }
    return n;
}
/* Co-op split screen: 2D elements keep to their edge of the half. The HUD draws several elements at once (health, the boss bar and
 * the compass are one draw), so the draw is cut into elements: its triangles are joined into pieces, and pieces that overlap or are
 * close along x make one element. Each vertex gets the middle of its element (in the program's input positions); the shader works
 * out where the program puts that point and squeezes the element about the left edge, the right edge or the centre. */
static float *ui_mid; static uint32_t ui_mid_cap;   /* nuniq float4: the middle of each vertex's element */
typedef struct { float lo[4], hi[4]; uint32_t root; } UiPiece;
static int ui_piece_cmp(const void *a, const void *b) { float x = ((const UiPiece *)a)->lo[0], y = ((const UiPiece *)b)->lo[0]; return (x > y) - (x < y); }
static int ui_wcmp(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static uint32_t uf_find(uint32_t *p, uint32_t x) { while (p[x] != x) x = p[x] = p[p[x]]; return x; }
static int ui_anchor(const GpuDraw *d) {
    if (!(display_game_aspect() > 0) || d->width != 640 || d->height != 480 || !(d->attr_mask & 1) || !d->nuniq || d->nuniq > 65536) return 0;
    if (d->depth_enable || vsh_length(d) > 11) return 0;
    if (coop_menu_open()) return 0;                       /* menus keep their own layout, squeezed about the centre */   /* the 2D is short programs without depth test; 3D (no w = 1 vertices to move) is not worth the work */
    static uint32_t *par, *slot, cap; static UiPiece *pc; static float *wd;
    uint32_t n = d->nuniq;
    if (n > cap) {
        cap = n; par = realloc(par, n * 4); slot = realloc(slot, n * 4); pc = realloc(pc, n * sizeof *pc); wd = realloc(wd, n * 4);
    }
    if (n > ui_mid_cap) { ui_mid_cap = n; ui_mid = realloc(ui_mid, (size_t)n * 16); }
    for (uint32_t i = 0; i < n; i++) par[i] = i;
    for (uint32_t i = 0; i + 2 < d->nverts; i += 3) {    /* triangles sharing a vertex are one piece */
        uint32_t a = uf_find(par, d->indices[i]), b = uf_find(par, d->indices[i + 1]), c = uf_find(par, d->indices[i + 2]);
        par[b] = a; par[uf_find(par, c)] = a;
    }
    uint32_t np = 0;
    for (uint32_t i = 0; i < n; i++) slot[i] = ~0u;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = uf_find(par, i);
        const float *v = d->verts + (size_t)i * d->vstride * 4;
        if (slot[r] == ~0u) { slot[r] = np; UiPiece *q = &pc[np++]; q->root = r; memcpy(q->lo, v, 16); memcpy(q->hi, v, 16); }
        UiPiece *q = &pc[slot[r]];
        for (int k = 0; k < 4; k++) { if (v[k] < q->lo[k]) q->lo[k] = v[k]; if (v[k] > q->hi[k]) q->hi[k] = v[k]; }
    }
    qsort(pc, np, sizeof *pc, ui_piece_cmp);
    for (uint32_t i = 0; i < np; i++) wd[i] = pc[i].hi[0] - pc[i].lo[0];
    qsort(wd, np, 4, ui_wcmp);
    float span = pc[np - 1].hi[0] - pc[0].lo[0];
    for (uint32_t i = 0; i < np; i++) span = fmaxf(span, pc[i].hi[0] - pc[0].lo[0]);
    float gap = fmaxf(2.f * wd[np / 2], 0.05f * span);   /* farther apart than two typical pieces (letters, parts of a bar): another element */
    for (uint32_t i = 0; i < np;) {
        uint32_t j = i + 1; float lo[4], hi[4], right = pc[i].hi[0];
        memcpy(lo, pc[i].lo, 16); memcpy(hi, pc[i].hi, 16);
        while (j < np && pc[j].lo[0] <= right + gap) {
            for (int k = 0; k < 4; k++) { lo[k] = fminf(lo[k], pc[j].lo[k]); hi[k] = fmaxf(hi[k], pc[j].hi[k]); }
            right = fmaxf(right, pc[j].hi[0]); j++;
        }
        for (uint32_t k = i; k < j; k++) slot[pc[k].root] = i;   /* the element of each piece: its first piece */
        float mid[4]; for (int k = 0; k < 4; k++) mid[k] = (lo[k] + hi[k]) / 2;
        memcpy(pc[i].lo, mid, 16);                                 /* (that piece is not read again) */
        i = j;
    }
    for (uint32_t i = 0; i < n; i++) memcpy(ui_mid + (size_t)i * 4, pc[slot[uf_find(par, i)]].lo, 16);
    return 1;
}
static float ui_squeeze(const GpuDraw *d) {
    double ar = display_game_aspect() > 0 ? display_game_aspect() : gpu_widescreen() ? 16.0 / 9.0 : 4.0 / 3.0;
    if (fabs(ar - 4.0 / 3.0) < 1e-3 || d->width != 640 || d->height != 480) return 1.f;
    if (vsh_length(d) <= 11) {                            /* a full-width quad (post-processing) is not squeezed */
        if (!(d->attr_mask & 1)) { if (d->cur[0][0] <= 1.f && d->cur[0][0] >= 639.f) return 1.f; }
        else {
            float mnx = 1e30f, mxx = -1e30f;
            const float *vp = d->verts;
            for (uint32_t i = 0; i < d->nuniq; i++, vp += (size_t)d->vstride * 4) {   /* the draw's vertices, in order: no index lookups */
                if (vp[0] < mnx) mnx = vp[0];
                if (vp[0] > mxx) mxx = vp[0];
            }
            if (mnx <= 1.f && mxx >= 639.f) return 1.f;
        }
    }
    return (float)(4.0 / 3.0 / ar);                          /* 0.75 for 16:9 */
}

static void draw_trace(const GpuDraw *d) {
    static int wtrace = -1, trace = -1;
    if (wtrace < 0) wtrace = getenv("STW_WIDETRACE") != NULL;
    if (trace < 0) trace = getenv("STW_DRAWTRACE") ? atoi(getenv("STW_DRAWTRACE")) : 0;
    if (wtrace && d->width == 640 && d->height == 480 && d->nverts >= 3) {
        uint64_t h = 1469598103934665603ull;
        int plen = 0;
        for (int i = d->vsh_start; i < 136; i++) { for (int k = 0; k < 4; k++) { h ^= d->vsh[i * 4 + k]; h *= 1099511628211ull; } plen++; if (d->vsh[i * 4 + 3] & 1) break; }
        float mnx = 1e30f, mxx = -1e30f, mny = 1e30f, mxy = -1e30f, mnw = 1e30f, mxw = -1e30f;
        for (uint32_t i = 0; i < d->nverts; i++) {
            const float *vp = d->verts + (size_t)d->indices[i] * d->vstride * 4;
            const float *p0 = (d->attr_mask & 1) ? vp : d->cur[0];
            if (p0[0] < mnx) mnx = p0[0]; if (p0[0] > mxx) mxx = p0[0];
            if (p0[1] < mny) mny = p0[1]; if (p0[1] > mxy) mxy = p0[1];
            if (p0[3] < mnw) mnw = p0[3]; if (p0[3] > mxw) mxw = p0[3];
        }
        fprintf(stderr, "[wide] tgt=%#x vsh=%016llx@%d len=%d nv=%u z=%u/%u bl=%u v0x=[%g,%g] y=[%g,%g] w=[%g,%g] tex0=%d cull=%u st=%u\n", d->color_addr, (unsigned long long)h, d->vsh_start, plen, d->nverts,
                d->depth_enable, d->depth_write, d->blend_enable, mnx, mxx, mny, mxy, mnw, mxw, d->tex[0].enabled, d->cull_enable, d->stencil_enable);
    }
    if (trace > 1) {
        fprintf(stderr, "[draw+] verts=%u stages=%u ctl=%#x prog=%#x tex:", d->nverts, d->psh.control & 0xFF, d->psh.control, d->psh.stage_program);
        for (int i = 0; i < 4; i++) fprintf(stderr, " [%d en=%d f=%#x %ux%u @%#x]", i, d->tex[i].enabled, d->tex[i].format, d->tex[i].width, d->tex[i].height, d->tex[i].addr);
        fprintf(stderr, " cull=%u/%#x/%#x st=%u/%#x/%#x/%#x/%#x/%#x/%#x/%#x depth=%u/%#x blend=%u/%#x/%#x atest=%u cmask=%#x dwrite=%u eq=%#x\n", d->cull_enable, d->cull_face, d->front_face, d->stencil_enable, d->stencil_func, d->stencil_ref, d->stencil_rmask, d->stencil_wmask, d->stencil_fail, d->stencil_zfail, d->stencil_zpass, d->depth_enable, d->depth_func, d->blend_enable, d->blend_src, d->blend_dst, d->psh.alpha_test, d->color_mask, d->depth_write, d->blend_eq);
    }
    if (trace >= 1) fprintf(stderr, "[draw] fmt=%#x clip=(%u,%u) color=%#x pitch=%#x %ux%u zeta=%#x verts=%u tex0=%d(%#x %ux%u @%#x) depth=%u blend=%u\n", d->surface_format, d->clip_x, d->clip_y, d->color_addr, d->color_pitch, d->width, d->height, d->zeta_addr, d->nverts, d->tex[0].enabled, d->tex[0].format, d->tex[0].width, d->tex[0].height, d->tex[0].addr, d->depth_enable, d->blend_enable);
}

void gpu_draw(const GpuDraw *d) {
    draw_trace(d);
    if (!gpu_ready() || !d->width || !d->height || !d->color_pitch) return;
    static int nobloom = -1, nodepth = -1;
    if (nobloom < 0) nobloom = getenv("STW_NOBLOOM") != NULL;
    if (nodepth < 0) nodepth = getenv("STW_NODEPTH") != NULL;
    if (nobloom && !d->depth_enable && d->blend_enable && d->blend_src == 1 && d->blend_dst == 1) return;
    if (d->cull_enable && d->cull_face == 0x408) return;     /* FRONT_AND_BACK: nothing is drawn */
    GpuDraw dcopy;
    if (nodepth) { dcopy = *d; dcopy.depth_enable = 0; d = &dcopy; }
    pthread_mutex_lock(&gpu_lock);
    int ns = ms_on(d->width, d->height) ? gmsaa : 1;
    SDL_GPUGraphicsPipeline *pso = get_pso(d, ns);
    SDL_GPUTexture *ct = color_target(d);
    SDL_GPUTexture *dt = depth_target(d->zeta_addr, d->width, d->height, 1);
    float sq = ui_squeeze(d);
    int anchor = sq != 1.f && ui_anchor(d);
    size_t vlen = ((size_t)d->nuniq * d->vstride * 16 + 15) & ~(size_t)15, ilen = ((size_t)d->nverts * 4 + 15) & ~(size_t)15;
    size_t alen = anchor ? (size_t)d->nuniq * 16 : 0;
    if (!pso || !ct || !dt || vlen + ilen + alen + 256 > VRING_SIZE) { pthread_mutex_unlock(&gpu_lock); return; }

    /* textures first: aliasing a target and snapshots may encode the pass so far */
    DrawRec r;
    memset(&r.k, 0, sizeof r.k);
    dbg_d = d; cur_ct = ct;
    for (int i = 0; i < 4; i++) {
        int mode = (d->psh.stage_program >> (i * 5)) & 0x1F;
        int use = d->tex[i].enabled && mode != 0 && mode != 4;
        r.k.tex_size[i][0] = (float)d->tex[i].width; r.k.tex_size[i][1] = (float)d->tex[i].height;
        r.k.tex_flags[i][0] = d->tex[i].normalized; r.k.tex_flags[i][1] = use;
        r.tex[i] = use ? get_texture(&d->tex[i]) : white_tex;
        r.smp[i] = get_sampler(&d->tex[i]);
        r.k.tex_flags[i][2] = (use && tex_was_alias && q_bloomhq && gscale > 4 && d->width > d->tex[i].width && d->tex[i].width <= 320) ? 1 : 0;
        r.k.tex_flags[i][3] = use ? (uint32_t)tex_swz : 0;
    }
    /* sampling a target written earlier in the pass being recorded needs that pass encoded first */
    if (pass.open) for (int i = 0; i < 4; i++) if (r.tex[i] == pass.color || r.tex[i] == pass.resolve) { end_encoder(); break; }
    if (vring_off + vlen + ilen + alen + 256 > VRING_SIZE) end_encoder();

    SDL_GPUTexture *ctex = ct, *rtex = NULL;
    if (ns > 1) {
        Target *tgm = find_target(d->color_addr);
        if (!pass.open || pass.resolve != ct) {
            SDL_GPUTexture *m = tgm && tgm->hi == ct ? ensure_ms(tgm) : NULL;
            if (!m) { fprintf(stderr, "stw: MSAA target unavailable, turning MSAA off\n"); gmsaa = 1; map_clear(&depth_cache, release_tex); pthread_mutex_unlock(&gpu_lock); return; }
            ctex = m; rtex = ct;
        } else { ctex = pass.color; rtex = ct; }
    }
    if (!pass.open || pass.color != ctex || pass.depth != dt) {
        end_encoder();
        pass.open = 1; pass.color = ctex; pass.resolve = rtex; pass.depth = dt;
    }
    Target *tg = find_target(d->color_addr);
    if (tg) tg->dirty = 1;

    if (nrecs == caprecs) { caprecs = caprecs ? caprecs * 2 : 512; recs = realloc(recs, (size_t)caprecs * sizeof *recs); }
    r.pso = pso;
    {   /* window coordinates are absolute; only the clip rectangle may be written */
        uint32_t cw = d->clip_w ? d->clip_w : d->width, ch = d->clip_h ? d->clip_h : d->height;
        uint32_t sx = d->clip_x, sy = d->clip_y, sw = cw, sh = ch;
        if (sx > d->width) sx = d->width;
        if (sy > d->height) sy = d->height;
        if (sx + sw > d->width) sw = d->width - sx;
        if (sy + sh > d->height) sh = d->height - sy;
        uint32_t ex = SCL(sx + sw), ey = SCL(sy + sh);
        r.sc = (SDL_Rect){ (int)SCL(sx), (int)SCL(sy), (int)(ex - SCL(sx)), (int)(ey - SCL(sy)) };
    }
    r.sref = (uint8_t)d->stencil_ref;
    {
        float a = (d->blend_color >> 24) / 255.f, rr = ((d->blend_color >> 16) & 255) / 255.f, g = ((d->blend_color >> 8) & 255) / 255.f, b = (d->blend_color & 255) / 255.f;
        int const_alpha = d->blend_src == 0x8003 || d->blend_src == 0x8004 || d->blend_dst == 0x8003 || d->blend_dst == 0x8004;
        r.bc = const_alpha ? (SDL_FColor){ a, a, a, a } : (SDL_FColor){ rr, g, b, a };
    }
    uint32_t aamode = (d->surface_format >> 12) & 0xF;
    size_t voff = vring_off, ioff = vring_off + vlen, aoff = ioff + ilen;
    float surf[12] = { (float)d->width, (float)d->height, d->clip_min, d->clip_max, aamode >= 1 ? 2.f : 1.f, aamode >= 2 ? 2.f : 1.f, sq, (float)anchor,
                       (float)(aoff / 16), 0, 0, 0 };   /* anchor: where the middles of the elements are, in float4 units */
    memcpy(r.surf, surf, sizeof surf);
    memcpy(vstage + voff, d->verts, (size_t)d->nuniq * d->vstride * 16);
    memcpy(vstage + ioff, d->indices, (size_t)d->nverts * 4);
    if (alen) memcpy(vstage + aoff, ui_mid, alen);
    vring_off = (aoff + alen + 255) & ~(size_t)255;
    r.vk.mask = d->attr_mask; r.vk.stride = d->vstride; r.vk.base = (uint32_t)(voff / 16); r.vk.pad = 0;
    memcpy(r.vk.cur, d->cur, sizeof r.vk.cur);
    memcpy(r.consts, d->consts, sizeof r.consts);
    for (int i = 0; i < 9; i++) {
        uint32_t w0 = i < 8 ? d->psh.factor0[i] : d->psh.final_factor0, w1 = i < 8 ? d->psh.factor1[i] : d->psh.final_factor1;
        r.k.c0[i][0] = ((w0 >> 16) & 255) / 255.f; r.k.c0[i][1] = ((w0 >> 8) & 255) / 255.f; r.k.c0[i][2] = (w0 & 255) / 255.f; r.k.c0[i][3] = (w0 >> 24) / 255.f;
        r.k.c1[i][0] = ((w1 >> 16) & 255) / 255.f; r.k.c1[i][1] = ((w1 >> 8) & 255) / 255.f; r.k.c1[i][2] = (w1 & 255) / 255.f; r.k.c1[i][3] = (w1 >> 24) / 255.f;
    }
    { uint32_t f = d->psh.fog_color;
      r.k.fog[0] = (f & 255) / 255.f; r.k.fog[1] = ((f >> 8) & 255) / 255.f; r.k.fog[2] = ((f >> 16) & 255) / 255.f; r.k.fog[3] = (f >> 24) / 255.f; }
    r.k.alpha_ref = d->psh.alpha_ref;
    for (int i = 0; i < 4; i++) {
        const uint32_t *w = d->psh.bump_mat[i];
        uint32_t m[4] = { w[0], w[1], w[3], w[2] };
        memcpy(r.k.bump_mat[i], m, 16);
        memcpy(&r.k.bump_scale[i][0], &d->psh.bump_scale[i], 4);
        memcpy(&r.k.bump_offset[i][0], &d->psh.bump_offset[i], 4);
    }
    r.ioff = (uint32_t)ioff; r.nidx = d->nverts;
    recs[nrecs++] = r;
    if (draws_in_cb + nrecs >= 400) flush_locked(0);        /* keep the GPU fed without waiting */
    pthread_mutex_unlock(&gpu_lock);
}
