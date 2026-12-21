/* Host display: an SDL window presented with SDL_GPU. The main thread runs the SDL event loop and presents; the guest runs on its own
 * threads. Each vblank (display.c, on the interrupt thread) the scanout picture is copied into a "front" texture and the main thread is woken
 * to draw it to the window, through the quality filters (FXAA, sharpening) and scaled to the window with bars that keep its shape. */
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "display.h"
#include "rt.h"
#include "input.h"
#include "paths.h"
#include "gpu.h"
#include "shader.h"
#include "launcher.h"

SDL_GPUDevice *stw_gpu_device(void);

static SDL_Window *window;
static SDL_GPUDevice *dev;
static void (*guest_start)(void);
static Uint32 frame_event;
static int frame_pending;                                   /* a frame event is queued (atomic) */

static pthread_mutex_t front_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_GPUTexture *front;                              /* the latest picture, at the size it was rendered */
static uint32_t front_w, front_h, front_filters;
static SDL_GPUTransferBuffer *ptr_tb;                      /* upload buffer for pictures that come from guest memory */
static uint32_t ptr_tb_size;

static SDL_GPUGraphicsPipeline *pso_present, *pso_fxaa, *pso_cas;
static SDL_GPUSampler *smp_linear;
static SDL_GPUTexture *filt_tex[2];
static uint32_t filt_w[2], filt_h[2];
static int q_fxaa, q_sharpen;
static int show_fps;

void *display_window(void) { return window; }

static const char *VS_FULL =
    "#version 450\n"
    "layout(location = 0) out vec2 uv;\n"
    "void main() { vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); uv = vec2(p.x, 1.0 - p.y); }\n";
static const char *FS_PRESENT =
    "#version 450\n"
    "layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n"
    "layout(set = 2, binding = 0) uniform sampler2D t;\n"
    "void main() { o = vec4(texture(t, uv).rgb, 1.0); }\n";
/* FXAA (Lottes' compact edge-directed blur): follows the local edge direction and averages along it, keeping flat areas untouched */
static const char *FS_FXAA =
    "#version 450\n"
    "layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n"
    "layout(set = 2, binding = 0) uniform sampler2D t;\n"
    "float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "void main() {\n"
    "  vec2 px = 1.0 / vec2(textureSize(t, 0));\n"
    "  vec3 rgbNW = texture(t, uv + vec2(-1, -1) * px).rgb, rgbNE = texture(t, uv + vec2(1, -1) * px).rgb;\n"
    "  vec3 rgbSW = texture(t, uv + vec2(-1, 1) * px).rgb, rgbSE = texture(t, uv + vec2(1, 1) * px).rgb;\n"
    "  vec3 rgbM = texture(t, uv).rgb;\n"
    "  float lNW = lum(rgbNW), lNE = lum(rgbNE), lSW = lum(rgbSW), lSE = lum(rgbSE), lM = lum(rgbM);\n"
    "  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE))), lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));\n"
    "  if (lMax - lMin < max(0.03, lMax * 0.125)) { o = vec4(rgbM, 1.0); return; }\n"
    "  vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));\n"
    "  float dirReduce = max((lNW + lNE + lSW + lSE) * 0.25 * (1.0 / 8.0), 1.0 / 128.0);\n"
    "  float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);\n"
    "  dir = clamp(dir * rcpDirMin, -8.0, 8.0) * px;\n"
    "  vec3 rgbA = 0.5 * (texture(t, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(t, uv + dir * (2.0 / 3.0 - 0.5)).rgb);\n"
    "  vec3 rgbB = rgbA * 0.5 + 0.25 * (texture(t, uv + dir * -0.5).rgb + texture(t, uv + dir * 0.5).rgb);\n"
    "  float lB = lum(rgbB);\n"
    "  o = vec4((lB < lMin || lB > lMax) ? rgbA : rgbB, 1.0); }\n";
/* Contrast-adaptive sharpening (after AMD FidelityFX CAS): per-channel sharpen weight shrinks where the local contrast is already high */
static const char *FS_CAS =
    "#version 450\n"
    "layout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 o;\n"
    "layout(set = 2, binding = 0) uniform sampler2D t;\n"
    "layout(std140, set = 3, binding = 0) uniform P { float strength; };\n"
    "void main() {\n"
    "  ivec2 sz = textureSize(t, 0), p = ivec2(uv * vec2(sz)), mxp = sz - 1;\n"
    "  vec3 e = texelFetch(t, p, 0).rgb;\n"
    "  vec3 b = texelFetch(t, clamp(p + ivec2(0, -1), ivec2(0), mxp), 0).rgb, d = texelFetch(t, clamp(p + ivec2(-1, 0), ivec2(0), mxp), 0).rgb;\n"
    "  vec3 f = texelFetch(t, clamp(p + ivec2(1, 0), ivec2(0), mxp), 0).rgb, h = texelFetch(t, clamp(p + ivec2(0, 1), ivec2(0), mxp), 0).rgb;\n"
    "  vec3 mn = min(min(min(d, e), min(f, b)), h), mx = max(max(max(d, e), max(f, b)), h);\n"
    "  vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / max(mx, 1e-4), 0.0, 1.0));\n"
    "  vec3 w = amp * (-1.0 / mix(8.0, 5.0, strength));\n"
    "  vec3 rcpW = 1.0 / (1.0 + 4.0 * w);\n"
    "  o = vec4(clamp(((b + d + f + h) * w + e) * rcpW, 0.0, 1.0), 1.0); }\n";

static SDL_GPUGraphicsPipeline *full_pipeline(SDL_GPUShader *vs, SDL_GPUShader *fs, SDL_GPUTextureFormat fmt) {
    SDL_GPUColorTargetDescription ct = { .format = fmt };
    SDL_GPUGraphicsPipelineCreateInfo pi = {
        .vertex_shader = vs, .fragment_shader = fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .rasterizer_state = { .fill_mode = SDL_GPU_FILLMODE_FILL, .cull_mode = SDL_GPU_CULLMODE_NONE },
        .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1 },
    };
    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(dev, &pi);
    if (!p) { fprintf(stderr, "stw: presenter pipeline failed: %s\n", SDL_GetError()); exit(1); }
    return p;
}
static void setup_presenter(void) {
    SDL_GPUShader *vs = stw_shader_create(dev, VS_FULL, SDL_GPU_SHADERSTAGE_VERTEX, (StwShaderRes){ 0 }, "presenter vertex");
    SDL_GPUShader *fp = stw_shader_create(dev, FS_PRESENT, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .samplers = 1 }, "presenter");
    SDL_GPUShader *ff = stw_shader_create(dev, FS_FXAA, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .samplers = 1 }, "FXAA");
    SDL_GPUShader *fc = stw_shader_create(dev, FS_CAS, SDL_GPU_SHADERSTAGE_FRAGMENT, (StwShaderRes){ .samplers = 1, .uniform_buffers = 1 }, "sharpening");
    if (!vs || !fp || !ff || !fc) { fprintf(stderr, "stw: presenter shaders failed\n"); exit(1); }
    pso_present = full_pipeline(vs, fp, SDL_GetGPUSwapchainTextureFormat(dev, window));
    pso_fxaa = full_pipeline(vs, ff, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    pso_cas = full_pipeline(vs, fc, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    SDL_ReleaseGPUShader(dev, vs); SDL_ReleaseGPUShader(dev, fp); SDL_ReleaseGPUShader(dev, ff); SDL_ReleaseGPUShader(dev, fc);
    SDL_GPUSamplerCreateInfo si = { .min_filter = SDL_GPU_FILTER_LINEAR, .mag_filter = SDL_GPU_FILTER_LINEAR,
                                    .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE };
    smp_linear = SDL_CreateGPUSampler(dev, &si);
}
static void load_quality(void) {
    static int done;
    if (done) return;
    done = 1;
    StwSettings qs = stw_settings_get();
    int aa = getenv("STW_AA") ? atoi(getenv("STW_AA")) : qs.aa;
    q_fxaa = aa == 1;
    q_sharpen = getenv("STW_SHARPEN") ? atoi(getenv("STW_SHARPEN")) : qs.sharpen;
    if (q_sharpen < 0) q_sharpen = 0;
    if (q_sharpen > 100) q_sharpen = 100;
}

/* ---- F-keys: F1 / F2 previous / next internal resolution, F3 frame rate in the title, F10 full screen ---- */
/* The window / taskbar icon (assets/icon.bmp, 256 x 256 with alpha, made from assets/icon.png), built into the program with #embed.
 * macOS takes the app bundle's icon instead, and compilers without #embed (Apple clang today) skip it. */
static void set_window_icon(SDL_Window *w) {
#if !defined(__APPLE__) && defined(__has_embed)
#if __has_embed("../assets/icon.bmp")
    static const unsigned char bmp[] = {
#embed "../assets/icon.bmp"
    };
    SDL_Surface *s = SDL_LoadBMP_IO(SDL_IOFromConstMem(bmp, sizeof bmp), true);
    if (!s) { fprintf(stderr, "stw: window icon: %s\n", SDL_GetError()); return; }
    SDL_SetWindowIcon(w, s);
    SDL_DestroySurface(s);
#endif
#else
    (void)w;
#endif
}

static const char *base_title(void) { return "Phalanx: Spartan: Total Warrior"; }
static char flash_text[160];
static Uint64 flash_until;
static void flash_title(const char *t) {
    snprintf(flash_text, sizeof flash_text, "%s", t);
    flash_until = SDL_GetTicks() + 2000;
    SDL_SetWindowTitle(window, t);
}
static void res_text(int idx, int wide, char *out, size_t n) {
    static const int lines[5] = { 480, 720, 1080, 1440, 2160 };
    static const char *names[5] = { "Original", "720p", "1080p", "1440p", "2160p" };
    int h = lines[idx], w = wide ? (h * 16 + 4) / 9 : h * 4 / 3;
    snprintf(out, n, "%s   %d x %d", names[idx], w, h);
}
static void act_scale(int dir) {
    int s = gpu_res() + dir;
    if (s < 0) s = 0;
    if (s > 4) s = 4;
    gpu_set_res(s);
    StwSettings c = stw_settings_get(); c.scale = s; stw_settings_put(&c);
    char r[64], t[100];
    res_text(s, c.widescreen, r, sizeof r);
    snprintf(t, sizeof t, "Internal resolution %s", r);
    flash_title(t);
}
static void act_full(void) {
    int was = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    SDL_SetWindowFullscreen(window, !was);
    StwSettings c = stw_settings_get(); c.fullscreen = !was; stw_settings_put(&c);
}
static void quit_now(void) { input_set_mouselook(0); fflush(NULL); _exit(0); }      /* the guest threads and the mixer are not waited for */

static int mods_of(SDL_Keymod m) {
    return ((m & SDL_KMOD_SHIFT) ? MOD_SHIFT : 0) | ((m & SDL_KMOD_GUI) ? MOD_CMD : 0) | ((m & SDL_KMOD_CTRL) ? MOD_CTRL : 0) | ((m & SDL_KMOD_ALT) ? MOD_OPT : 0);
}
static int mouse_button(Uint8 b) { return b == SDL_BUTTON_LEFT ? 0 : b == SDL_BUTTON_RIGHT ? 1 : b == SDL_BUTTON_MIDDLE ? 2 : b == SDL_BUTTON_X1 ? 3 : 4; }

/* ---- presenting ---- */
static double present_aspect = 4.0 / 3.0;
void display_set_aspect(double a) { present_aspect = a; }
static SDL_GPUTexture *scratch(int slot, uint32_t w, uint32_t h) {
    if (!filt_tex[slot] || filt_w[slot] != w || filt_h[slot] != h) {
        if (filt_tex[slot]) SDL_ReleaseGPUTexture(dev, filt_tex[slot]);
        SDL_GPUTextureCreateInfo ti = { .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
                                        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, .width = w, .height = h,
                                        .layer_count_or_depth = 1, .num_levels = 1 };
        filt_tex[slot] = SDL_CreateGPUTexture(dev, &ti);
        filt_w[slot] = w; filt_h[slot] = h;
    }
    return filt_tex[slot];
}
static void filter_pass(SDL_GPUCommandBuffer *c, SDL_GPUGraphicsPipeline *ps, SDL_GPUTexture *src, SDL_GPUTexture *dst, float strength, int has_param) {
    SDL_GPUColorTargetInfo ct = { .texture = dst, .load_op = SDL_GPU_LOADOP_DONT_CARE, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(c, &ct, 1, NULL);
    SDL_BindGPUGraphicsPipeline(rp, ps);
    SDL_GPUTextureSamplerBinding b = { src, smp_linear };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    if (has_param) { float p[4] = { strength }; SDL_PushGPUFragmentUniformData(c, 0, p, sizeof p); }
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
}
/* Main thread: draw the front texture to the window. */
static void present_now(void) {
    load_quality();
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    if (!c) return;
    SDL_GPUTexture *sw = NULL;
    Uint32 sw_w = 0, sw_h = 0;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(c, window, &sw, &sw_w, &sw_h) || !sw) { SDL_SubmitGPUCommandBuffer(c); return; }
    pthread_mutex_lock(&front_lock);
    SDL_GPUTexture *t = front;
    uint32_t tw = front_w, th = front_h;
    int filters = front_filters;
    if (t && filters && (q_fxaa || q_sharpen)) {
        if (q_fxaa) { SDL_GPUTexture *o = scratch(0, tw, th); filter_pass(c, pso_fxaa, t, o, 0, 0); t = o; }
        if (q_sharpen) { SDL_GPUTexture *o = scratch(1, tw, th); filter_pass(c, pso_cas, t, o, q_sharpen / 100.f, 1); t = o; }
    }
    SDL_GPUColorTargetInfo ct = { .texture = sw, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE, .clear_color = { 0, 0, 0, 1 } };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(c, &ct, 1, NULL);
    if (t) {
        /* keep the picture's shape (4:3, or 16:9 in widescreen mode): bars around it in any other window shape and in full screen */
        double dw = sw_w, dh = sw_h, a = present_aspect, vw = dw, vh = dh;
        if (dw / dh > a) vw = dh * a; else vh = dw / a;
        SDL_GPUViewport vp = { (float)floor((dw - vw) / 2), (float)floor((dh - vh) / 2), (float)vw, (float)vh, 0, 1 };
        SDL_SetGPUViewport(rp, &vp);
        SDL_BindGPUGraphicsPipeline(rp, pso_present);
        SDL_GPUTextureSamplerBinding b = { t, smp_linear };
        SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
        SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    }
    SDL_EndGPURenderPass(rp);
    pthread_mutex_unlock(&front_lock);
    SDL_SubmitGPUCommandBuffer(c);
    if (show_fps) {
        static Uint64 t0; static int n;
        n++;
        Uint64 now = SDL_GetTicks();
        if (!t0) t0 = now;
        if (now - t0 >= 1000 && now >= flash_until) {
            char title[200];
            snprintf(title, sizeof title, "%s   %.1f fps", base_title(), n * 1000.0 / (double)(now - t0));
            SDL_SetWindowTitle(window, title);
            n = 0; t0 = now;
        }
    } else if (flash_until && SDL_GetTicks() >= flash_until) { flash_until = 0; SDL_SetWindowTitle(window, base_title()); }
}
static void wake_main(void) {
    if (__atomic_exchange_n(&frame_pending, 1, __ATOMIC_ACQ_REL)) return;     /* one queued frame event is enough */
    SDL_Event e = { 0 };
    e.type = frame_event;
    SDL_PushEvent(&e);
}
static void ensure_front(uint32_t w, uint32_t h) {          /* front_lock held */
    if (front && front_w == w && front_h == h) return;
    if (front) SDL_ReleaseGPUTexture(dev, front);
    SDL_GPUTextureCreateInfo ti = { .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
                                    .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, .width = w, .height = h,
                                    .layer_count_or_depth = 1, .num_levels = 1 };
    front = SDL_CreateGPUTexture(dev, &ti);
    front_w = w; front_h = h;
}
/* Vblank thread: a GPU texture (a render target's hi texture) shown as is. The renderer's work on it has been submitted (gpu_wait_idle). */
void display_present_tex(void *tex, uint32_t width, uint32_t height) {
    if (!window || !tex) return;
    pthread_mutex_lock(&front_lock);
    ensure_front(width, height);
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
    SDL_GPUTextureLocation src = { .texture = tex }, dst = { .texture = front };
    SDL_CopyGPUTextureToTexture(cp, &src, &dst, width, height, 1, true);   /* cycle: a frame still being shown keeps its copy */
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(c);
    front_filters = 1;
    pthread_mutex_unlock(&front_lock);
    wake_main();
}
/* Vblank thread: host-memory pixels (BGRA), e.g. a movie frame composed on the CPU. */
void display_present_ptr(const void *px, uint32_t pitch, uint32_t width, uint32_t height) {
    if (!window || !width || !height) return;
    pthread_mutex_lock(&front_lock);
    ensure_front(width, height);
    uint32_t need = width * height * 4;
    if (!ptr_tb || ptr_tb_size < need) {
        if (ptr_tb) SDL_ReleaseGPUTransferBuffer(dev, ptr_tb);
        SDL_GPUTransferBufferCreateInfo tci = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = need };
        ptr_tb = SDL_CreateGPUTransferBuffer(dev, &tci);
        ptr_tb_size = need;
    }
    uint8_t *p = SDL_MapGPUTransferBuffer(dev, ptr_tb, true);
    for (uint32_t y = 0; y < height; y++) memcpy(p + (size_t)y * width * 4, (const uint8_t *)px + (size_t)y * pitch, (size_t)width * 4);
    SDL_UnmapGPUTransferBuffer(dev, ptr_tb);
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = ptr_tb, .pixels_per_row = width, .rows_per_layer = height };
    SDL_GPUTextureRegion dst = { .texture = front, .w = width, .h = height, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, true);
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(c);
    front_filters = 0;
    pthread_mutex_unlock(&front_lock);
    wake_main();
}
void display_present(uint32_t fb, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format) {
    (void)format;                                    /* 32-bit X8R8G8B8 / A8R8G8B8 only for now */
    display_present_ptr(G + fb, pitch, width, height);
}

/* ---- the window and its event loop ---- */
static void handle_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        quit_now();
        break;
    case SDL_EVENT_KEY_DOWN:
        if (getenv("STW_INPUTLOG")) fprintf(stderr, "[key] down %d repeat=%d\n", e->key.scancode, e->key.repeat);
        if (e->key.repeat) break;
        input_log("key down %d", e->key.scancode);
        if (e->key.scancode == SDL_SCANCODE_F1) { act_scale(-1); break; }
        if (e->key.scancode == SDL_SCANCODE_F2) { act_scale(1); break; }
        if (e->key.scancode == SDL_SCANCODE_F3) { show_fps = !show_fps; flash_title(show_fps ? "Frame rate shown" : "Frame rate hidden"); break; }
        if (e->key.scancode == SDL_SCANCODE_F10) { act_full(); break; }
        input_mods(mods_of(e->key.mod));
        input_key((uint16_t)e->key.scancode, 1);
        break;
    case SDL_EVENT_KEY_UP:
        input_log("key up %d", e->key.scancode);
        input_mods(mods_of(e->key.mod));
        input_key((uint16_t)e->key.scancode, 0);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (!input_mouselook()) input_set_mouselook(1);           /* the mouse is captured while the window has focus */
        input_mouse_button(mouse_button(e->button.button), 1);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP: input_mouse_button(mouse_button(e->button.button), 0); break;
    case SDL_EVENT_MOUSE_MOTION: if (input_mouselook()) input_mouse_move(e->motion.xrel, e->motion.yrel); break;
    case SDL_EVENT_MOUSE_WHEEL: input_scroll(e->wheel.y * (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1)); break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: input_set_mouselook(1); break;
    case SDL_EVENT_WINDOW_FOCUS_LOST: input_set_mouselook(0); input_release_all(); break;     /* Alt+Tab / Cmd+Tab away frees the cursor */
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED: stw_pad_event(e); break;
    default:
        if (e->type == frame_event) { __atomic_store_n(&frame_pending, 0, __ATOMIC_RELEASE); present_now(); }
        break;
    }
}

void display_main_loop(void (*start_guest)(void)) {
    guest_start = start_guest;
    SDL_SetAppMetadata("Phalanx", NULL, "io.github.cadugimenes.phalanx");
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_MODE_CENTER, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) { fprintf(stderr, "stw: SDL_Init failed: %s\n", SDL_GetError()); exit(1); }
    frame_event = SDL_RegisterEvents(1);
    stw_pad_start();                                 /* pick up controllers (and their hot-plug events) from the start */
    dev = stw_gpu_device();
    if (!dev) exit(1);
    StwSettings cfg = stw_settings_get();
    int wide = cfg.widescreen || (getenv("STW_WIDE") && atoi(getenv("STW_WIDE")));
    window = SDL_CreateWindow(base_title(), wide ? 1280 : 960, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    set_window_icon(window);
    if (!window || !SDL_ClaimWindowForGPUDevice(dev, window)) { fprintf(stderr, "stw: cannot open the window: %s\n", SDL_GetError()); exit(1); }
    SDL_SetGPUAllowedFramesInFlight(dev, 2);           /* fewer frames queued ahead of the display: less input latency */
    if (stw_launcher_wanted()) {
        stw_launcher_run(window, dev);
        cfg = stw_settings_get();
        wide = cfg.widescreen || (getenv("STW_WIDE") && atoi(getenv("STW_WIDE")));
        SDL_SetWindowSize(window, wide ? 1280 : 960, 720);
    }
    setup_presenter();
    if ((!getenv("STW_RES") && !getenv("STW_SCALE"))) { char sc[8]; snprintf(sc, sizeof sc, "%d", cfg.scale); SDL_setenv_unsafe("STW_RES", sc, 1); }   /* the renderer reads it when the guest starts */
    float a = wide ? 16.f / 9.f : 4.f / 3.f;
    if (getenv("STW_WINSIZE")) {                      /* debug: "WxH" window with no aspect lock, to check the letterbox / pillarbox bars */
        int ww = 1000, wh = 720; sscanf(getenv("STW_WINSIZE"), "%dx%d", &ww, &wh);
        SDL_SetWindowSize(window, ww, wh);
    } else SDL_SetWindowAspectRatio(window, a, a);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(window);
    SDL_RaiseWindow(window);
    if (cfg.fullscreen) SDL_SetWindowFullscreen(window, true);
    input_set_mouselook(1);
    guest_start();                                   /* the window exists: start the guest */
    Uint64 quit_at = getenv("STW_QUITAFTER") ? SDL_GetTicks() + (Uint64)(atof(getenv("STW_QUITAFTER")) * 1000) : 0;
    for (;;) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 100)) {
            handle_event(&e);
            while (SDL_PollEvent(&e)) handle_event(&e);
        }
        if (quit_at && SDL_GetTicks() >= quit_at) quit_now();
    }
}
