/* Two-player co-op (experimental; see docs/COOP.md).
 *
 * The game has one player. Co-op adds a second one that is a full copy of the player character (its own character, controller,
 * brain and input), not an ally, and shows the two in a split screen: each half has its own camera and HUD.
 *
 * Everything here runs at guest function entries (rt_trace_enter, rt_trace_fn = RT_TRACE_HOOKS): before the function reads its
 * registers and arguments from the CPU state, so a hook can change them, or call other guest code first. Only the functions in
 * the hook list get past one bit test.
 *
 * The addresses are those of the game's default.xbe (the PAL and USA releases share the layout; co-op was tested with the USA one).
 *
 * Split screen alternates frames: even frames show player 1's view, odd ones player 2's. While both are shown the console's vblank runs
 * at 120 Hz, so each half gets 60 pictures a second (the game times itself by the clock, so it does not run faster).
 * The GPU tags each finished frame buffer with its view (nv2a_tag_next_frame -> display_tag_buffer) and the presenter sends it to
 * that half of the window. */
#include "coop.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "display.h"
#include "input.h"
#include "nv2a.h"
#include "net.h"
#include "pad.h"

/* ---- the game's data ---- */
#define CHARMGR        0x30ef40u      /* character manager */
#define CHARMGR_CHARS  0x30ef48u      /*   its character array: player 1 is character 0, player 2 character 1 */
#define CHARMGR_KINDCTRL(kind) (CHARMGR + 0xa8u + (kind) * 4u)   /* the controller the next spawn of that kind binds to */
#define CHAR_SIZE      0xf50u
#define CH_POS_X       0x20u          /*   float */
#define CH_INPUT       0xd4u          /*   the character's input controller */
#define CH_BRAIN       0xd8u
#define CH_HIDDEN      0x20bu         /*   byte; bit 0x20: hidden */
#define CH_STATE       0x211u         /*   byte; bit 8: in the world */
#define CH_HEALTH      0x3aau         /*   int16 */
#define CH_ANIMCTRL    0x608u         /*   pointer; 0 in a fresh character */
#define CH_EFC         0xefcu         /*   4 in a fresh character */
#define INCTRL_PAD     0x2ecu         /* input controller: where it reads the pad state (input block + 0x30) */
#define INCTRL_PAD2    0x2f0u         /*   and (input block + 0xa4) */
#define PLAYER         0x3357c4u      /* the player character */
#define MODEL_POOL     0x304af0u      /* model instances: counts and bone counts of the "special" and normal ones, then their arrays */
#define BRAIN          0x317f30u      /* the player brain (a singleton) */
#define BRAIN_SIZE     0x1c0u
#define BRAIN_OWNER    0x20u
#define SPAWNER_SLOT   0x48u          /* level spawner of a player: its player slot */
#define SPAWNER_EVENTS 0x90u          /*   its registration with the level's event system */
#define SPAWNER_SIZE   0x1000u        /*   (the real size is not known: room to spare) */
#define INPUT          0x350440u      /* the input block the pad poll fills from the active pad */
#define INPUT_SIZE     0x110u
#define ACTIVE_PAD     0x2d4870u      /* the pad the poll copies into the input block */
#define PAD_SIZE       0xacu          /* one pad's state in the poll's array */
#define PAD_WAIT       0x2d4874u      /* byte: the poll waits, without drawing, until the active pad is plugged in */
#define CAMERA         0x2fbbd0u      /* the camera manager (static) */
#define CAMERA_SIZE    (0x2fc680u - CAMERA)
#define VIEW           0x350340u      /* the view values the camera update writes */
#define VIEW_SIZE      0xc0u
#define RENDER         0x350200u      /* the render state; its first word is the aspect ratio the projection is built for */
#define HUD            0x335c74u      /* the HUD object */
#define HUD_SIZE       0x20e0u
#define HUD_UPDATER    0x2fe4c0u      /* `this` of the HUD update */
#define AFTER_HUD_ECX  0x2bd200u      /* `this` of the frame step that follows the HUD update */
#define ASPECT_WORD    0x7e0f0000u    /* the runtime's 4:3 or 16:9 for the game (runtime/main.c) */

/* ---- the game's functions ---- */
#define FN_NEW            0x1b8d09u   /* operator new (size) */
#define FN_ALLOC          0x1b8e95u   /* plain allocator (size) */
#define FN_MGR_SETUP      0x8f8a0u    /* character manager setup (player slots | ..., pool size) */
#define FN_POOL_MADE      0x90150u    /* runs right after the model instance pool is made */
#define FN_MAKE_PLAYER    0xa6d50u    /* makes a character a player */
#define FN_AFTER_PLAYER   0x8df20u    /* runs right after character 0 became the player */
#define FN_SPAWN          0x119df0u   /* a level spawner spawns its character */
#define FN_RELEASE        0x8e2c0u    /* releases a character (character, 0, 0) */
#define FN_BIND           0x8ffe0u    /* a spawn binds the character to the controller of its kind (kind, ...) */
#define FN_CTRL_NEW       0x37290u    /* player controller constructor (0x500 bytes) */
#define FN_CTRL_SIZE      0x500u
#define FN_SYS_ADD        0x3a0e0u    /* registers an object with the per-frame update lists */
#define FN_SYS_CLEAR      0x39f00u    /* clears those lists (a level is unloading) */
#define FN_CTRL_UPDATE    0x309b0u    /* a player controller's update method: tells player controllers apart */
#define FN_VARIANT        0x1091c0u   /* a character picks its model variant (variant) */
#define FN_FRAME          0x10f000u   /* one frame of the game loop */
#define FN_INPUT_DONE     0x107e00u   /* runs after the frame's input pass */
#define FN_INPUT_POLL     0x1a19c0u   /* fills an input block from the active pad (this = the block) */
#define FN_PAD_POLL       0x1a1e70u   /* polls one pad (this = its state) */
#define FN_CAMERA         0x2ae40u    /* the camera update (this = CAMERA) */
#define FN_RENDER         0x19f370u   /* draws the frame (this = RENDER) */
#define FN_AFTER_RENDER   0x1a2ad0u   /* the frame is drawn */
#define FN_HUD_UPDATE     0x47cb0u
#define FN_AFTER_HUD      0x48980u
#define FN_SWAP           0x19e640u   /* presents the frame */
#define FN_PAUSE_MENU     0x19a2a0u   /* runs every frame while the pause menu (or a screen opened from it, like Options) is up, and never else */

static const uint32_t hooked[] = { FN_MGR_SETUP, FN_POOL_MADE, FN_AFTER_PLAYER, FN_SPAWN, FN_BIND, FN_SYS_CLEAR, FN_VARIANT, FN_FRAME,
                                   FN_INPUT_DONE, FN_PAD_POLL, FN_RENDER, FN_AFTER_RENDER, FN_HUD_UPDATE, FN_AFTER_HUD, FN_SWAP, FN_PAUSE_MENU };
#define MAP_SPAN 0x200000u            /* the game's code ends below 2 MB */
static uint8_t map[MAP_SPAN / 8];
static uint32_t pause_seen;           /* nv2a_frames() + 1 when the pause menu last ran (0: never) */

int coop_enabled(void) {               /* first called once the launcher is done, before the guest starts */
    static int on = -1;
    if (on < 0) {
        on = net_enabled() || (getenv("STW_COOP") ? atoi(getenv("STW_COOP")) != 0 : stw_settings_get().coop);   /* online is always two players */
        for (unsigned i = 0; on && i < sizeof hooked / sizeof *hooked; i++) map[hooked[i] >> 3] |= (uint8_t)(1u << (hooked[i] & 7));
    }
    return on;
}

static __thread int busy;             /* this thread is in a guest call made from here: its entries are not hooks */
/* Calls guest function fn (thiscall: ecx, then nargs stack arguments) on a stack below esp, and returns its eax. */
static uint32_t guest(CPU *c, uint32_t fn, uint32_t ecx, int nargs, const uint32_t *args, uint32_t esp) {
    CPU save = *c;
    c->ecx = ecx;
    c->esp = esp;
    for (int i = nargs - 1; i >= 0; i--) { c->esp -= 4; ST32(c->esp, args[i]); }
    c->esp -= 4; ST32(c->esp, 0);
    int was = busy; busy = 1; call_ind(c, fn); busy = was;
    uint32_t r = c->eax;
    *c = save;
    return r;
}
static uint32_t guest_new(CPU *c, uint32_t size) { uint32_t a[1] = { size }; return guest(c, FN_NEW, 0, 1, a, c->esp - 0x200); }
static uint32_t chars(void) { return LD32(CHARMGR_CHARS); }
static uint32_t player2(void) { return chars() ? chars() + CHAR_SIZE : 0; }
static int in_world(uint32_t ch) { return ch && (LD8(ch + CH_STATE) & 8); }
static int is_player_ctrl(uint32_t o) { return o && LD32(LD32(o + 0xc)) == FN_CTRL_UPDATE; }

/* Spawn: player 1's level spawner is copied when it runs; once player 1 is in the world, the copy spawns player 2 (slot 1). */
static uint32_t spawner, spawn_args[2];
static uint32_t ctrl;                 /* player 2's controller, registered with the update lists */
static uint32_t bind_slot, bind_old;  /* the manager's controller of player 2's kind, while player 2 spawns */
/* Input: player 2 has its own input block, filled each frame from pad 2 by a second pass of the pad poll. */
static uint32_t inblk, dummypad;      /* guest memory: the block, and a pad state the second pass polls instead of the real ones */
static int inpoll;
/* Camera and HUD: player 2's copies of the camera manager, the view values and the HUD, swapped in for its updates. */
static uint8_t cam2[CAMERA_SIZE], cam1[CAMERA_SIZE], view2[VIEW_SIZE], view1[VIEW_SIZE], input1[INPUT_SIZE];
static uint8_t hud2[HUD_SIZE], hud1[HUD_SIZE];
static int cam_ok, hud_ok;            /* the copies exist (made from player 1's the first time) */
static int frame;                     /* split-screen frames: odd ones are player 2's picture */
static int cam_restore;               /* camera 2 is in until the frame is drawn */
static int view_of_frame;             /* the view the frame being drawn shows */

static void model_pool_grow(CPU *c) {   /* one more "special" model instance, for player 2 (the pool has one per player) */
    uint32_t p = MODEL_POOL, S = LD32(p) + 1, N = LD32(p + 4), bS = LD32(p + 8), bN = LD32(p + 0xc);
    uint32_t sz = S + N, normal = bN * N, total = bS * S + normal;
    uint32_t flags = guest_new(c, sz);
    uint32_t a2[1] = { total << 6 }, a3[1] = { total << 4 };
    uint32_t m = guest(c, FN_ALLOC, 0, 1, a2, c->esp - 0x100), m2 = guest(c, FN_ALLOC, 0, 1, a3, c->esp - 0x100);
    if (!flags || !m || !m2) { fprintf(stderr, "[coop] no memory for the model instance of player 2\n"); return; }
    memset(G + flags, 0, sz); memset(G + m, 0, total << 6); memset(G + m2, 0, total << 4);
    ST32(p, S); ST32(p + 0x10, flags); ST32(p + 0x14, sz);
    ST32(p + 0x20, m); ST32(p + 0x24, m); ST32(p + 0x28, m + (normal << 6));
    ST32(p + 0x2c, m2); ST32(p + 0x30, m2); ST32(p + 0x34, m2 + (normal << 4));
}

static void spawner_copy(CPU *c) {     /* player 1's spawner is about to run: keep an untouched copy for player 2 */
    uint32_t p2 = player2();
    if (in_world(p2)) {                /* player 1 spawns again (a level does it twice): release player 2 first, it spawns again after */
        uint32_t a[3] = { p2, 0, 0 };
        guest(c, FN_RELEASE, CHARMGR, 3, a, c->esp - 0x100);
    }
    uint32_t copy = guest_new(c, SPAWNER_SIZE);
    if (!copy) return;
    memcpy(G + copy, G + c->ecx, SPAWNER_SIZE);
    ST32(copy + SPAWNER_SLOT, 1);
    ST32(copy + SPAWNER_EVENTS, 0);
    spawner = copy; spawn_args[0] = LD32(c->esp + 4); spawn_args[1] = LD32(c->esp + 8);
}

static void spawn_player2(CPU *c) {
    uint32_t sp = spawner, p1 = chars(), p2 = player2();
    spawner = 0;
    ST32(p2 + CH_ANIMCTRL, 0); ST32(p2 + CH_EFC, 4);   /* as in a fresh character: a re-spawn of player 1 freed what these pointed at */
    guest(c, FN_SPAWN, sp, 2, spawn_args, c->esp - 0x100);
    if (bind_slot) { ST32(bind_slot, bind_old); bind_slot = 0; }
    float x; uint32_t u = LD32(p2 + CH_POS_X);           /* a little to the side of player 1 */
    memcpy(&x, &u, 4); x += 4.0f; memcpy(&u, &x, 4); ST32(p2 + CH_POS_X, u);
    ST16(p2 + CH_HEALTH, LD16(p1 + CH_HEALTH));          /* only player 1's health is set from the profile */
    uint32_t b = guest_new(c, BRAIN_SIZE);               /* a brain of its own; the singleton stays player 1's */
    if (b) {
        memcpy(G + b, G + BRAIN, BRAIN_SIZE);
        ST32(b + BRAIN_OWNER, p2); ST32(p2 + CH_BRAIN, b);
        ST32(BRAIN + BRAIN_OWNER, p1);
    }
    fprintf(stderr, "[coop] player 2 is in the world\n");
}

static void bind_controller(CPU *c) {  /* (busy: player 2's spawn) bind player 2 to a controller of its own, not player 1's */
    uint32_t slot = CHARMGR_KINDCTRL(LD32(c->esp + 4)), cur = LD32(slot);
    if (!is_player_ctrl(cur)) return;
    if (!ctrl) {
        uint32_t o = guest_new(c, FN_CTRL_SIZE);
        if (!o) return;
        guest(c, FN_CTRL_NEW, o, 0, NULL, c->esp - 0x200);
        uint32_t a[1] = { o };
        guest(c, FN_SYS_ADD, 0, 1, a, c->esp - 0x200);
        ctrl = o;
    }
    bind_slot = slot; bind_old = cur; ST32(slot, ctrl);
}

static void input_player2(CPU *c) {    /* after the frame's input pass: fill player 2's input block from pad 2 */
    if (!inblk) {
        uint32_t m = guest_new(c, INPUT_SIZE + 0x10 + PAD_SIZE);
        if (!m) return;
        inblk = (m + 0xf) & ~0xfu; dummypad = inblk + INPUT_SIZE;
        memcpy(G + inblk, G + INPUT, INPUT_SIZE);
        for (uint32_t k = 0; k < INPUT_SIZE; k += 4) {   /* the block points into itself: move those pointers */
            uint32_t v = LD32(inblk + k);
            if (v >= INPUT && v < INPUT + INPUT_SIZE) ST32(inblk + k, v - INPUT + inblk);
        }
    }
    uint32_t old = LD32(ACTIVE_PAD), a[1] = { 0 };
    uint8_t wait = LD8(PAD_WAIT);
    ST32(ACTIVE_PAD, 1); inpoll = 1;
    ST8(PAD_WAIT, 0);                  /* without controller 2 the poll would wait for it forever: player 2 just stands until it is plugged in */
    guest(c, FN_INPUT_POLL, inblk, 1, a, c->esp - 0x100);
    ST8(PAD_WAIT, wait);
    inpoll = 0; ST32(ACTIVE_PAD, old);
    uint32_t p2 = player2(), pc = in_world(p2) ? LD32(p2 + CH_INPUT) : 0;
    display_set_notice(1, pc && !(stw_pad_port_mask() & 2) ? "Connect controller 2 to play as player 2" : NULL);
    if (pc && LD32(pc + INCTRL_PAD) != inblk + 0x30) { ST32(pc + INCTRL_PAD, inblk + 0x30); ST32(pc + INCTRL_PAD2, inblk + 0xa4); }
}

static void hud_player2(CPU *c) {      /* player 2's HUD state in, its update, player 1's back */
    uint32_t p1 = chars(), p2 = player2(), h = LD32(HUD), g = LD32(PLAYER), a[1] = { 0 };
    if (!in_world(p2)) return;
    memcpy(hud1, G + h, HUD_SIZE);
    if (!hud_ok) { memcpy(hud2, hud1, HUD_SIZE); hud_ok = 1; }
    memcpy(G + h, hud2, HUD_SIZE);
    ST32(CHARMGR_CHARS, p2); ST32(PLAYER, p2);           /* the update reads the player from these */
    guest(c, FN_HUD_UPDATE, HUD_UPDATER, 1, a, c->esp - 0x100);
    ST32(CHARMGR_CHARS, p1); ST32(PLAYER, g);
    memcpy(hud2, G + h, HUD_SIZE); memcpy(G + h, hud1, HUD_SIZE);
}

void kobj_set_vblank_hz(int hz);
static void render_split(CPU *c) {     /* the frame is about to be drawn: aspect ratio of a half, and player 2's camera */
    double shape = cam_ok ? display_view_shape() : 0;    /* before player 2's camera exists (menus, loading) the normal picture */
    float a; uint32_t u;
    if (shape > 0) a = (float)shape; else memcpy(&a, G + ASPECT_WORD, 4);
    memcpy(&u, &a, 4); ST32(RENDER, u);
    display_set_game_aspect(shape);
    uint32_t p1 = chars(), p2 = player2();
    int two = ctrl && inblk && in_world(p2);
    kobj_set_vblank_hz(two ? 120 : 60);  /* the halves alternate frames: twice the frames, 60 a second for each */
    if (!two) return;
    memcpy(cam1, G + CAMERA, CAMERA_SIZE); memcpy(view1, G + VIEW, VIEW_SIZE);
    if (!cam_ok) {                     /* camera 2 starts as a copy of camera 1 that follows player 2 */
        memcpy(cam2, cam1, CAMERA_SIZE); memcpy(view2, view1, VIEW_SIZE);
        for (uint32_t k = 0; k + 4 <= CAMERA_SIZE; k += 4) { uint32_t v; memcpy(&v, cam2 + k, 4); if (v == p1) memcpy(cam2 + k, &p2, 4); }
        cam_ok = 1;
    }
    memcpy(G + CAMERA, cam2, CAMERA_SIZE); memcpy(G + VIEW, view2, VIEW_SIZE);
    memcpy(input1, G + INPUT, INPUT_SIZE); memcpy(G + INPUT, G + inblk, INPUT_SIZE);   /* camera 2 turns with pad 2 */
    guest(c, FN_CAMERA, CAMERA, 0, NULL, c->esp);
    memcpy(G + inblk, G + INPUT, INPUT_SIZE); memcpy(G + INPUT, input1, INPUT_SIZE);
    memcpy(cam2, G + CAMERA, CAMERA_SIZE); memcpy(view2, G + VIEW, VIEW_SIZE);
    /* A frame's picture uses the camera that was in place while the previous frame was drawn: camera 2 stays in for this
     * frame, and the next one is player 2's picture. */
    if (++frame & 1) { cam_restore = 1; view_of_frame = 0; }
    else { memcpy(G + CAMERA, cam1, CAMERA_SIZE); memcpy(G + VIEW, view1, VIEW_SIZE); view_of_frame = 1; }
}

void coop_enter(CPU *c, uint32_t fn) {
    if (fn >= MAP_SPAN || !(map[fn >> 3] >> (fn & 7) & 1)) return;
    switch (fn) {                      /* hooks that also run inside our own guest calls */
    case FN_PAD_POLL:                  /* player 2's pass of the pad poll: the pads were polled already this frame */
        if (inpoll) { memcpy(G + dummypad, G + c->ecx, PAD_SIZE); c->ecx = dummypad; }
        return;
    case FN_VARIANT:                   /* player 2's model variant comes from freed memory: use player 1's */
        if (chars() && c->ecx == player2() && (LD32(c->esp + 4) & 0xff) > 3) ST32(c->esp + 4, 0);
        return;
    case FN_BIND:
        if (busy && !bind_slot) bind_controller(c);
        return;
    }
    if (busy) return;
    int split = display_split();
    switch (fn) {
    case FN_MGR_SETUP:                 /* two player slots */
        ST32(c->esp + 4, (LD32(c->esp + 4) & 0xffff0000u) | 2);
        break;
    case FN_POOL_MADE:
        if (c->ecx == CHARMGR_CHARS) model_pool_grow(c);
        break;
    case FN_AFTER_PLAYER:              /* character 0 became the player: character 1 too */
        if (c->ecx == CHARMGR && chars()) guest(c, FN_MAKE_PLAYER, player2(), 0, NULL, c->esp);
        break;
    case FN_SPAWN:
        if (LD32(c->ecx + SPAWNER_SLOT) == 0) spawner_copy(c);
        break;
    case FN_FRAME:
        if (spawner && in_world(LD32(PLAYER))) spawn_player2(c);
        break;
    case FN_SYS_CLEAR:                 /* a level is unloading: the next one makes new controllers and objects */
        ctrl = inblk = 0; cam_ok = hud_ok = 0;
        kobj_set_vblank_hz(60);
        display_set_notice(1, NULL);
        break;
    case FN_INPUT_DONE:
        if (ctrl) input_player2(c);
        break;
    /* The HUD update builds sprites that the whole frame shares: the frame's picture shows the update that ran last. Both run
     * every frame, player 2's last in the frames before its picture. */
    case FN_HUD_UPDATE:
        if (split && ctrl && LD32(HUD) && c->ecx == HUD_UPDATER && !(frame & 1)) hud_player2(c);
        break;
    case FN_AFTER_HUD:
        if (split && ctrl && LD32(HUD) && c->ecx == AFTER_HUD_ECX && (frame & 1)) hud_player2(c);
        break;
    case FN_RENDER:
        if (split && c->ecx == RENDER) render_split(c);
        break;
    case FN_AFTER_RENDER:              /* player 2's view is drawn: player 1's camera back */
        if (cam_restore) { memcpy(G + CAMERA, cam1, CAMERA_SIZE); memcpy(G + VIEW, view1, VIEW_SIZE); cam_restore = 0; }
        break;
    case FN_SWAP:                      /* the frame this Swap ends shows that view; online, the next frame's inputs (menus too) */
        net_frame();
        if (split) { nv2a_tag_next_frame(view_of_frame); view_of_frame = 0; }
        break;
    case FN_PAUSE_MENU:
        __atomic_store_n(&pause_seen, nv2a_frames() + 1, __ATOMIC_RELAXED);
        break;
    }
}

/* The menus keep their own layout (labels and values far apart would be pulled to opposite edges): the GPU asks this before keeping
 * HUD elements at the edges. A few frames of slack cover the frames still being drawn when the menu closes or opens. */
int coop_menu_open(void) {
    uint32_t seen = __atomic_load_n(&pause_seen, __ATOMIC_RELAXED);
    return seen && nv2a_frames() + 1 - seen <= 4;
}
