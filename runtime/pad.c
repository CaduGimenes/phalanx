/* Game controllers. See pad.h. Real pads come from SDL's gamepad API (Xbox, DualShock 4, DualSense, Switch Pro and everything in SDL's
 * controller database); its button names are positional, so one table covers them all. Ports are filled in connection order; the keyboard and
 * mouse always live on port 0 and are merged with the first controller (input.c). */
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "input.h"
#include "net.h"

#define MAXPADS 4

void stw_pad_defaults(StwPadCfg *c) {
    static const int def[PO_COUNT] = { PS_A, PS_B, PS_X, PS_Y, PS_LB, PS_RB, PS_LT, PS_RT, PS_MENU, PS_OPTIONS, PS_LS, PS_RS, PS_DUP, PS_DDOWN, PS_DLEFT, PS_DRIGHT };
    memcpy(c->map, def, sizeof def);
    c->dz_left = 0.05f; c->dz_right = 0.05f;         /* the OS already removes a little; the game adds its own ~0.27 on top */
    c->sens_right = 1.0f;
    c->trig_thresh = 0.35f;
    c->invert_ly = c->invert_ry = 0;
    c->swap_face = 0;
    c->rumble = 1;
    c->rumble_strength = 0.8f;
}
const char *stw_pad_src_name(int s) {
    static const char *n[PS_COUNT] = { "A (bottom button)", "B (right button)", "X (left button)", "Y (top button)", "LB (left bumper)", "RB (right bumper)",
        "LT (left trigger)", "RT (right trigger)", "Menu (Start / Options)", "View (Back / Share)", "Home (guide)", "Left stick click", "Right stick click",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "Touchpad click" };
    return s >= 0 && s < PS_COUNT ? n[s] : "(none)";
}
const char *stw_pad_out_name(int o) {
    static const char *n[PO_COUNT] = { "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger", "Start", "Back", "Left stick click",
        "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right" };
    return o >= 0 && o < PO_COUNT ? n[o] : "?";
}

/* ---- raw -> Xbox ---- */
static void stick(float x, float y, float dz, float scale, int invert_y, int16_t *ox, int16_t *oy) {
    float m = hypotf(x, y);
    if (m <= dz || m < 1e-6f) { *ox = *oy = 0; return; }
    float k = (m - dz) / (1.0f - dz) * scale;          /* dead zone removed and the rest stretched back to full range */
    if (k > 1) k = 1;
    float nx = x / m * k, ny = y / m * k * (invert_y ? -1 : 1);
    *ox = (int16_t)lrintf(nx * 32767.f);
    *oy = (int16_t)lrintf(ny * 32767.f);
}
void stw_pad_map(const PadRaw *raw, const StwPadCfg *c, PadState *o) {
    float src[PS_COUNT];
    memcpy(src, raw->src, sizeof src);
    if (c->swap_face) {                                  /* Nintendo-style labels: swap A<->B, X<->Y */
        float t = src[PS_A]; src[PS_A] = src[PS_B]; src[PS_B] = t;
        t = src[PS_X]; src[PS_X] = src[PS_Y]; src[PS_Y] = t;
    }
    memset(o, 0, sizeof *o);
    for (int out = 0; out < PO_COUNT; out++) {
        int s = c->map[out];
        float v = s >= 0 && s < PS_COUNT ? src[s] : 0;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        int is_trigger_src = s == PS_LT || s == PS_RT;
        int on = v >= (is_trigger_src ? c->trig_thresh : 0.5f);
        if (out <= PO_RT) o->analog[out] = (uint8_t)lrintf(v * 255.f);               /* A B X Y Black White LT RT are analog on the Xbox */
        else switch (out) {
            case PO_START: if (on) o->buttons |= 0x10; break;
            case PO_BACK: if (on) o->buttons |= 0x20; break;
            case PO_LTHUMB: if (on) o->buttons |= 0x40; break;
            case PO_RTHUMB: if (on) o->buttons |= 0x80; break;
            case PO_DUP: if (on) o->buttons |= 0x1; break;
            case PO_DDOWN: if (on) o->buttons |= 0x2; break;
            case PO_DLEFT: if (on) o->buttons |= 0x4; break;
            case PO_DRIGHT: if (on) o->buttons |= 0x8; break;
        }
    }
    for (int i = 0; i <= PO_RT; i++) if (o->analog[i] < 10) o->analog[i] = 0;        /* keep resting noise out of the analog buttons */
    stick(raw->lx, raw->ly, c->dz_left, 1.0f, c->invert_ly, &o->lx, &o->ly);
    stick(raw->rx, raw->ry, c->dz_right, c->sens_right, c->invert_ry, &o->rx, &o->ry);
}

/* ---- connected pads ---- */
typedef struct {
    SDL_Gamepad *gc;                /* NULL for a fake pad */
    SDL_JoystickID id;
    int fake;
    PadRaw fraw;
    char name[96];
} Slot;
static Slot slots[MAXPADS];
static int nslots;
static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;
static int started, headless;
static struct timespec t_start;

static void add_real(SDL_JoystickID id) {                 /* caller holds slot_lock */
    for (int i = 0; i < nslots; i++) if (!slots[i].fake && slots[i].id == id) return;
    if (nslots >= MAXPADS) return;
    SDL_Gamepad *g = SDL_OpenGamepad(id);
    if (!g) return;
    Slot *s = &slots[nslots++];
    memset(s, 0, sizeof *s);
    s->gc = g; s->id = id;
    snprintf(s->name, sizeof s->name, "%s", SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "Game controller");
    SDL_SetGamepadPlayerIndex(g, nslots - 1);              /* lights the pad's player LED where it has one */
    if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] connected: %s on port %d\n", s->name, nslots - 1);
}
static void add_fake(void) {
    if (nslots >= MAXPADS) return;
    Slot *s = &slots[nslots++];
    memset(s, 0, sizeof *s);
    s->fake = 1;
    snprintf(s->name, sizeof s->name, "Fake pad");
    if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] fake pad connected on port %d\n", nslots - 1);
}
static void remove_slot(int i) {
    if (slots[i].gc) { SDL_RumbleGamepad(slots[i].gc, 0, 0, 0); SDL_CloseGamepad(slots[i].gc); }
    if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] disconnected: %s (%d left)\n", slots[i].name, nslots - 1);
    memmove(slots + i, slots + i + 1, (size_t)(nslots - i - 1) * sizeof *slots);
    nslots--;
    for (int k = i; k < nslots; k++) if (slots[k].gc) SDL_SetGamepadPlayerIndex(slots[k].gc, k);
}

/* STW_FAKEPAD_SCRIPT="2:plug;5:a=1;6:a=0;8:p1.lx=0.5;9:unplug": a time line for fake pads (seconds after start). Names: a b x y lb rb lt rt menu options home ls rs
 * dup ddown dleft dright paddle1-4 touchpad (0..1) and lx ly rx ry (-1..1); "pN." selects the pad (default 0); a state stays until changed. */
typedef struct { double t; char cmd[40]; } FakeEv;
static FakeEv fev[256];
static int nfev, fnext;
static int src_by_name(const char *n) {
    static const char *names[PS_COUNT] = { "a", "b", "x", "y", "lb", "rb", "lt", "rt", "menu", "options", "home", "ls", "rs", "dup", "ddown", "dleft", "dright",
        "paddle1", "paddle2", "paddle3", "paddle4", "touchpad" };
    for (int i = 0; i < PS_COUNT; i++) if (!strcmp(n, names[i])) return i;
    return -1;
}
static void fake_apply(const char *cmd) {
    if (!strcmp(cmd, "plug")) { add_fake(); return; }
    if (!strcmp(cmd, "unplug")) {
        for (int i = nslots - 1; i >= 0; i--) if (slots[i].fake) { remove_slot(i); return; }
        return;
    }
    char b[40]; snprintf(b, sizeof b, "%s", cmd);
    char *eq = strchr(b, '=');
    if (!eq) return;
    *eq = 0;
    float v = (float)atof(eq + 1);
    int port = 0;
    char *name = b;
    if (b[0] == 'p' && b[1] >= '0' && b[1] <= '9' && b[2] == '.') { port = b[1] - '0'; name = b + 3; }
    if (port >= nslots || !slots[port].fake) return;
    PadRaw *r = &slots[port].fraw;
    if (!strcmp(name, "lx")) r->lx = v; else if (!strcmp(name, "ly")) r->ly = v;
    else if (!strcmp(name, "rx")) r->rx = v; else if (!strcmp(name, "ry")) r->ry = v;
    else { int s = src_by_name(name); if (s >= 0) r->src[s] = v; }
}
static void fake_advance(void) {                          /* caller holds slot_lock */
    if (fnext >= nfev) return;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    double now = (t.tv_sec - t_start.tv_sec) + (t.tv_nsec - t_start.tv_nsec) / 1e9;
    while (fnext < nfev && fev[fnext].t <= now) fake_apply(fev[fnext++].cmd);
}
static void parse_fake_script(const char *s) {
    for (const char *q = s; *q && nfev < 256;) {
        double at = strtod(q, (char **)&q);
        if (*q == ':') q++;
        while (*q && *q != ';') {                          /* "t:cmd,cmd" */
            char cmd[40]; int n = 0;
            while (*q && *q != ',' && *q != ';' && n < 39) cmd[n++] = *q++;
            cmd[n] = 0;
            if (n) { fev[nfev].t = at; strcpy(fev[nfev].cmd, cmd); nfev++; }
            if (*q == ',') q++;
        }
        if (*q == ';') q++;
    }
}

void stw_pad_start(void) {
    if (started) return;
    started = 1;
    headless = getenv("STW_HEADLESS") != NULL && !getenv("STW_REALPAD");
    clock_gettime(CLOCK_MONOTONIC, &t_start);
    pthread_mutex_lock(&slot_lock);
    if (!headless && SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; ids && i < n; i++) add_real(ids[i]);
        SDL_free(ids);
    }
    int nf = getenv("STW_FAKEPAD") ? atoi(getenv("STW_FAKEPAD")) : 0;
    for (int i = 0; i < nf; i++) add_fake();
    if (getenv("STW_FAKEPAD_SCRIPT")) parse_fake_script(getenv("STW_FAKEPAD_SCRIPT"));
    pthread_mutex_unlock(&slot_lock);
}
/* Hot-plug: the window's event loop hands over SDL_EVENT_GAMEPAD_ADDED / _REMOVED. */
void stw_pad_event(const void *event) {
    const SDL_Event *e = event;
    if (!started || headless) return;
    pthread_mutex_lock(&slot_lock);
    if (e->type == SDL_EVENT_GAMEPAD_ADDED) add_real(e->gdevice.which);
    else if (e->type == SDL_EVENT_GAMEPAD_REMOVED)
        for (int i = 0; i < nslots; i++) if (!slots[i].fake && slots[i].id == e->gdevice.which) { remove_slot(i); break; }
    pthread_mutex_unlock(&slot_lock);
}

static float btn(SDL_Gamepad *g, SDL_GamepadButton b) { return SDL_GetGamepadButton(g, b) ? 1.f : 0.f; }
static float ax(SDL_Gamepad *g, SDL_GamepadAxis a) { float v = SDL_GetGamepadAxis(g, a) / 32767.f; return v < -1 ? -1 : v > 1 ? 1 : v; }
static void read_gc(SDL_Gamepad *g, PadRaw *r) {
    memset(r, 0, sizeof *r);
    r->src[PS_A] = btn(g, SDL_GAMEPAD_BUTTON_SOUTH); r->src[PS_B] = btn(g, SDL_GAMEPAD_BUTTON_EAST);
    r->src[PS_X] = btn(g, SDL_GAMEPAD_BUTTON_WEST); r->src[PS_Y] = btn(g, SDL_GAMEPAD_BUTTON_NORTH);
    r->src[PS_LB] = btn(g, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER); r->src[PS_RB] = btn(g, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    r->src[PS_LT] = ax(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER); r->src[PS_RT] = ax(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    r->src[PS_MENU] = btn(g, SDL_GAMEPAD_BUTTON_START); r->src[PS_OPTIONS] = btn(g, SDL_GAMEPAD_BUTTON_BACK);
    r->src[PS_HOME] = btn(g, SDL_GAMEPAD_BUTTON_GUIDE);
    r->src[PS_LS] = btn(g, SDL_GAMEPAD_BUTTON_LEFT_STICK); r->src[PS_RS] = btn(g, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    r->src[PS_DUP] = btn(g, SDL_GAMEPAD_BUTTON_DPAD_UP); r->src[PS_DDOWN] = btn(g, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    r->src[PS_DLEFT] = btn(g, SDL_GAMEPAD_BUTTON_DPAD_LEFT); r->src[PS_DRIGHT] = btn(g, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    r->src[PS_PADDLE1] = btn(g, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1); r->src[PS_PADDLE2] = btn(g, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1);
    r->src[PS_PADDLE3] = btn(g, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2); r->src[PS_PADDLE4] = btn(g, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2);
    r->src[PS_TOUCHPAD] = btn(g, SDL_GAMEPAD_BUTTON_TOUCHPAD);
    r->lx = ax(g, SDL_GAMEPAD_AXIS_LEFTX); r->ly = -ax(g, SDL_GAMEPAD_AXIS_LEFTY);        /* SDL: down positive; PadRaw: up positive */
    r->rx = ax(g, SDL_GAMEPAD_AXIS_RIGHTX); r->ry = -ax(g, SDL_GAMEPAD_AXIS_RIGHTY);
}

int stw_pad_count(void) {
    stw_pad_start();
    pthread_mutex_lock(&slot_lock);
    fake_advance();
    int n = nslots;
    pthread_mutex_unlock(&slot_lock);
    return n;
}
int stw_pad_read(int port, PadRaw *raw) {
    stw_pad_start();
    pthread_mutex_lock(&slot_lock);
    fake_advance();
    int ok = port >= 0 && port < nslots;
    if (ok) { if (slots[port].fake) *raw = slots[port].fraw; else read_gc(slots[port].gc, raw); }
    pthread_mutex_unlock(&slot_lock);
    return ok;
}
const char *stw_pad_name(int port) {
    stw_pad_start();
    static char buf[4][96];
    if (port < 0 || port > 3) return "";
    pthread_mutex_lock(&slot_lock);
    if (port < nslots) snprintf(buf[port], sizeof buf[port], "%s", slots[port].name); else buf[port][0] = 0;
    pthread_mutex_unlock(&slot_lock);
    return buf[port];
}
unsigned stw_pad_port_mask(void) { int n = stw_pad_count(); return 1u | ((1u << n) - 1) | (getenv("STW_SCRIPT2") || net_enabled() ? 2u : 0u); }   /* STW_SCRIPT2 or online: a second controller */
int stw_pad_changes(unsigned *ins, unsigned *rem) {
    static unsigned reported;
    unsigned cur = stw_pad_port_mask();
    *ins = cur & ~reported; *rem = reported & ~cur;
    reported = cur;
    if (*ins || *rem) { if (getenv("STW_PADLOG")) fprintf(stderr, "[pad] device changes seen by the game: inserted %#x removed %#x (now %#x)\n", *ins, *rem, cur); return 1; }
    return 0;
}
int stw_pad_capture(void) {
    stw_pad_start();
    for (int p = 0; p < MAXPADS; p++) {
        PadRaw r;
        if (!stw_pad_read(p, &r)) break;
        for (int s = 0; s < PS_COUNT; s++) if (r.src[s] > 0.6f) return s;
    }
    return -1;
}

/* ---- rumble ---- */
/* Xbox motor speeds -> SDL's low / high frequency motors. Each call restarts the effect; a rumble the game never switches off ends after 15 s. */
void stw_pad_rumble(int port, unsigned left, unsigned right) {
    stw_pad_start();
    StwPadCfg c = stw_settings_get().pad;
    float l = c.rumble ? left / 65535.f * c.rumble_strength : 0, r = c.rumble ? right / 65535.f * c.rumble_strength : 0;
    pthread_mutex_lock(&slot_lock);
    Slot *s = port >= 0 && port < nslots ? &slots[port] : NULL;
    if (getenv("STW_RUMBLETRACE")) fprintf(stderr, "[rumble] port %d left %u right %u -> %.2f / %.2f%s\n", port, left, right, l, r, s ? (s->fake ? " (fake pad)" : "") : " (no pad)");
    if (s && s->gc) SDL_RumbleGamepad(s->gc, (Uint16)lrintf(l * 65535.f), (Uint16)lrintf(r * 65535.f), (l > 0 || r > 0) ? 15000 : 0);
    pthread_mutex_unlock(&slot_lock);
}
