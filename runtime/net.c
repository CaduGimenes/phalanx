/* Online co-op (experimental): the lockstep client of the relay in server/. The protocol is docs/ONLINE.md (version 2).
 *
 * Both computers run the same two-player game (co-op is forced on). At the start of game frame N each one samples its own controller,
 * sends it for frame N + 3 (the fixed input delay), and waits until it holds both players' inputs for N; the game's reads of ports 0 and
 * 1 during that frame return those two inputs. If the game is deterministic the two simulations stay identical; each computer sends a
 * hash of some game state with its inputs and the relay reports the first frame where they differ (DESYNC).
 *
 * A thread receives packets and repeats the unacknowledged window (the game thread stalls in net_frame while it waits). */
#include "net.h"
#include "rt.h"
#include "input.h"
#include "paths.h"
#include "sha.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define close_sock closesocket
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>
#include <poll.h>
#include <fcntl.h>
typedef int sock_t;
#define close_sock close
#endif

/* ---- the game's data hashed for the desync check ---- */
#define CHARMGR_CHARS 0x30ef48u          /* the character array: player 1 is character 0, player 2 character 1 */
#define CHAR_SIZE     0xf50u
#define CH_POS        0x20u              /*   position, 3 floats */
#define CH_HEALTH     0x3aau             /*   int16 */

/* ---- protocol ---- */
#define VERSION   2
#define DELAY     3
#define WINDOW    16
#define BLOB      32
enum { P_JOIN = 1, P_PING, P_LEAVE, P_INPUT, P_READY, P_STATE = 0x81, P_REJECT, P_INPUTS, P_DESYNC, P_CLOSED, P_PEER_WAITING, P_START };

#define RING 256                         /* frames kept: far more than the window */
static struct {
    sock_t s;
    struct sockaddr_storage addr; int addrlen;
    char room[33];
    uint8_t build[32], token[16];
    int have_token, slot, players, started, closed;
    uint32_t frame;                      /* the game frame running now */
    uint32_t local_next;                 /* the next frame this computer has no input for yet (DELAY at first) */
    uint32_t relay_ack;                  /* the relay holds this computer's inputs below this frame */
    uint32_t ack;                        /* this computer holds both players' inputs below this frame */
    uint8_t blob[RING][2][BLOB];
    uint32_t have[RING][2];              /* frame + 1 of the blob in that slot */
    uint32_t hash_frame; uint64_t hash; int hash_ok;
    uint32_t desync_frame; int desynced;
    double wait_ms, max_wait_ms; uint32_t waits;
    pthread_mutex_t m; pthread_cond_t cv;
} n = { .m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
static int on = -1;
static PadState cur[2];

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }
static int header(uint8_t *p, int type) {
    memcpy(p, "PHLX", 4); p[4] = VERSION; p[5] = (uint8_t)type;
    if (type == P_JOIN) return 6;
    memcpy(p + 6, n.token, 16);
    return 22;
}
static void send_pkt(const uint8_t *p, int len) { sendto(n.s, (const char *)p, len, 0, (struct sockaddr *)&n.addr, n.addrlen); }

static void pack(const PadState *s, uint8_t *b) {
    memset(b, 0, BLOB);
    b[0] = (uint8_t)s->buttons; b[1] = (uint8_t)(s->buttons >> 8);
    memcpy(b + 2, s->analog, 8);
    int16_t v[4] = { s->lx, s->ly, s->rx, s->ry };
    for (int i = 0; i < 4; i++) { b[10 + 2 * i] = (uint8_t)v[i]; b[11 + 2 * i] = (uint8_t)((uint16_t)v[i] >> 8); }
}
static void unpack(const uint8_t *b, PadState *s) {
    memset(s, 0, sizeof *s);
    s->buttons = (uint16_t)(b[0] | b[1] << 8);
    memcpy(s->analog, b + 2, 8);
    int16_t *v[4] = { &s->lx, &s->ly, &s->rx, &s->ry };
    for (int i = 0; i < 4; i++) *v[i] = (int16_t)(b[10 + 2 * i] | b[11 + 2 * i] << 8);
}
static int held(uint32_t f, int slot) { return f < DELAY || n.have[f % RING][slot] == f + 1; }

/* INPUT: this computer's unacknowledged inputs (at most WINDOW from the relay's ack) and the latest hash. Lock held. */
static void send_input(void) {
    uint8_t p[44 + BLOB * WINDOW];
    int o = header(p, P_INPUT);
    uint32_t first = n.relay_ack, count = n.local_next > first ? n.local_next - first : 0;
    if (count > WINDOW) count = WINDOW;
    put32(p + o, n.ack); put32(p + o + 4, first); p[o + 8] = (uint8_t)count; p[o + 9] = (uint8_t)(n.hash_ok ? 1 : 0);
    put32(p + o + 10, n.hash_frame); put64(p + o + 14, n.hash);
    for (uint32_t i = 0; i < count; i++) memcpy(p + 44 + BLOB * i, n.blob[(first + i) % RING][n.slot], BLOB);
    send_pkt(p, 44 + BLOB * (int)count);
}

static const char *reject_why(int r) {
    static const char *why[] = { "?", "version mismatch: update the game", "room full", "bad room name", "not in a room",
                                 "this address is in another room", "the relay has too many rooms", "unknown session",
                                 "the other player runs a different build or disc", "save too large" };
    return r > 0 && r < (int)(sizeof why / sizeof *why) ? why[r] : "?";
}
static void handle(const uint8_t *p, int len) {
    if (len < 6 || memcmp(p, "PHLX", 4)) return;
    int type = p[5];
    if (type == P_REJECT && len == 7) {
        fprintf(stderr, "stw: online: the relay refused: %s\n", reject_why(p[6]));
        if (p[6] == 7) n.have_token = 0;                  /* rejoin */
        else if (!n.started) n.closed = 1;
        return;
    }
    if (p[4] != VERSION) return;
    switch (type) {
    case P_STATE:
        if (len != 26) return;
        if (!n.have_token || n.slot != p[6] || n.players != p[7])
            fprintf(stderr, "stw: online: in room \"%s\" as %s, %d player%s\n", n.room, p[6] ? "player 2" : "player 1 (host)", p[7], p[7] > 1 ? "s" : "");
        n.slot = p[6]; n.players = p[7];
        memcpy(n.token, p + 10, 16); n.have_token = 1;
        break;
    case P_START:
        if (len != 38) return;
        if (!n.started) fprintf(stderr, "stw: online: START\n");
        n.started = 1;
        break;
    case P_INPUTS: {
        if (len < 15) return;
        uint32_t ack = get32(p + 6), first = get32(p + 10), count = p[14];
        if (len != 15 + 64 * (int)count) return;
        if (ack > n.relay_ack && ack <= n.local_next) n.relay_ack = ack;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t f = first + i;
            if (f + RING <= n.local_next || f < n.ack) continue;   /* old */
            for (int s = 0; s < 2; s++) {
                if (s == n.slot) continue;                     /* our own: we have it */
                memcpy(n.blob[f % RING][s], p + 15 + 64 * i + 32 * s, BLOB);
                n.have[f % RING][s] = f + 1;
            }
        }
        while (held(n.ack, 0) && held(n.ack, 1) && n.ack < n.local_next) n.ack++;
        break;
    }
    case P_DESYNC:
        if (len != 26) return;
        if (!n.desynced || get32(p + 6) < n.desync_frame) {
            n.desynced = 1; n.desync_frame = get32(p + 6);
            fprintf(stderr, "stw: online: DESYNC at frame %u (player 1 %016llx, player 2 %016llx)\n", n.desync_frame,
                    (unsigned long long)get64(p + 10), (unsigned long long)get64(p + 18));
        }
        break;
    case P_CLOSED:
        fprintf(stderr, "stw: online: the room closed (%s)\n", len == 7 && p[6] == 1 ? "the other player left" : "the other player timed out");
        n.closed = 1;
        break;
    case P_PEER_WAITING:
        if (len == 11) fprintf(stderr, "stw: online: waiting for the other player (%u ms left)\n", get32(p + 7));
        break;
    }
    pthread_cond_broadcast(&n.cv);
}

static void *net_thread(void *arg) {
    (void)arg;
    double last_send = 0;
    for (;;) {
        uint8_t p[2048];
#ifdef _WIN32
        fd_set rs; FD_ZERO(&rs); FD_SET(n.s, &rs);
        struct timeval tv = { 0, 5000 };
        int r = select(0, &rs, NULL, NULL, &tv);
#else
        struct pollfd pf = { n.s, POLLIN, 0 };
        int r = poll(&pf, 1, 5);
#endif
        pthread_mutex_lock(&n.m);
        if (r > 0) {
            int len;
            while ((len = (int)recv(n.s, (char *)p, sizeof p, 0)) > 0) handle(p, len);
        }
        double t = now_ms();
        if (!n.closed && t - last_send >= (n.started ? 30 : 100)) {     /* repeats: JOIN, READY, the input window */
            last_send = t;
            int o;
            if (!n.have_token) {
                o = header(p, P_JOIN);
                memcpy(p + o, n.build, 32); p[o + 32] = (uint8_t)strlen(n.room); memcpy(p + o + 33, n.room, strlen(n.room));
                send_pkt(p, o + 33 + (int)strlen(n.room));
            } else if (!n.started) {
                if (n.players == 2) { o = header(p, P_READY); memset(p + o, 0, 32); send_pkt(p, o + 32); }
                else { o = header(p, P_PING); send_pkt(p, o); }
            } else send_input();
        }
        pthread_mutex_unlock(&n.m);
    }
    return NULL;
}

int net_enabled(void) {
    if (on < 0) {
        StwSettings s = stw_settings_get();
        on = getenv("STW_ONLINE") ? *getenv("STW_ONLINE") != 0 && strcmp(getenv("STW_ONLINE"), "0") : s.online;
    }
    return on;
}

void net_start(void) {
    StwSettings s = stw_settings_get();
    char server[128];
    snprintf(server, sizeof server, "%s", getenv("STW_ONLINE") ? getenv("STW_ONLINE") : s.online_server);
    snprintf(n.room, sizeof n.room, "%s", getenv("STW_ROOM") ? getenv("STW_ROOM") : s.online_room[0] ? s.online_room : "phalanx");
    char *colon = strrchr(server, ':');
    const char *port = colon ? colon + 1 : "27015";
    if (colon) *colon = 0;
#ifdef _WIN32
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
#endif
    struct addrinfo hints = { 0 }, *ai;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(server[0] ? server : "127.0.0.1", port, &hints, &ai)) { fprintf(stderr, "stw: online: cannot find the relay %s\n", server); on = 0; return; }
    memcpy(&n.addr, ai->ai_addr, ai->ai_addrlen); n.addrlen = (int)ai->ai_addrlen;
    n.s = socket(ai->ai_family, SOCK_DGRAM, 0);
    freeaddrinfo(ai);
#ifdef _WIN32
    u_long nb = 1; ioctlsocket(n.s, FIONBIO, &nb);
#else
    fcntl(n.s, F_SETFL, fcntl(n.s, F_GETFL) | O_NONBLOCK);
#endif
    char id[256];                               /* build ID: this runtime build and the disc it runs */
    snprintf(id, sizeof id, "phalanx-online-1 %s %s", stw_build_id(), stw_supported_xbe_hash());
    stw_sha256(id, strlen(id), n.build);
    n.local_next = n.ack = n.relay_ack = DELAY;
    fprintf(stderr, "stw: online: joining room \"%s\" at %s:%s\n", n.room, server[0] ? server : "127.0.0.1", port);
    pthread_t th;
    pthread_create(&th, NULL, net_thread, NULL);
    pthread_detach(th);
    pthread_mutex_lock(&n.m);
    while (!n.started && !n.closed) pthread_cond_wait(&n.cv, &n.m);
    pthread_mutex_unlock(&n.m);
    if (n.closed) { fprintf(stderr, "stw: online: could not start; playing offline\n"); on = 0; }
}

static uint64_t state_hash(void) {            /* FNV-1a over both players' positions and health */
    uint64_t h = 1469598103934665603ull;
    uint32_t chars = LD32(CHARMGR_CHARS);
    if (!chars) return h;
    for (int i = 0; i < 2; i++) {
        uint32_t ch = chars + CHAR_SIZE * (uint32_t)i;
        uint8_t b[14];
        memcpy(b, G + ch + CH_POS, 12); memcpy(b + 12, G + ch + CH_HEALTH, 2);
        for (int k = 0; k < 14; k++) { h ^= b[k]; h *= 1099511628211ull; }
    }
    return h;
}

void net_frame(void) {
    if (on <= 0 || n.closed) return;
    PadState mine; memset(&mine, 0, sizeof mine);
    xapi_local_pad(&mine);
    uint64_t h = state_hash();
    pthread_mutex_lock(&n.m);
    if (n.frame) { n.hash_frame = n.frame - 1; n.hash = h; n.hash_ok = 1; }   /* the state after the previous frame */
    uint32_t f = n.local_next++;                   /* = frame + DELAY */
    pack(&mine, n.blob[f % RING][n.slot]);
    n.have[f % RING][n.slot] = f + 1;
    send_input();
    double t0 = now_ms();
    while (!(held(n.frame, 0) && held(n.frame, 1)) && !n.closed) {
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 2000000; if (dl.tv_nsec >= 1000000000) { dl.tv_sec++; dl.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&n.cv, &n.m, &dl);
    }
    double w = now_ms() - t0;
    if (w > 0.5) { n.wait_ms += w; n.waits++; if (w > n.max_wait_ms) n.max_wait_ms = w; }
    for (int s = 0; s < 2; s++) {
        if (n.frame < DELAY) memset(&cur[s], 0, sizeof cur[s]);
        else unpack(n.blob[n.frame % RING][s], &cur[s]);
    }
    if (n.frame % 600 == 0 && n.frame)
        fprintf(stderr, "stw: online: frame %u, waited %u times (%.1f ms total, longest %.1f ms) in the last 600 frames%s\n", n.frame, n.waits, n.wait_ms,
                n.max_wait_ms, n.desynced ? ", desynced" : "");
    if (n.frame % 600 == 0) { n.waits = 0; n.wait_ms = n.max_wait_ms = 0; }
    n.frame++;
    pthread_mutex_unlock(&n.m);
}

int net_pad(int port, PadState *p) {
    if (on <= 0 || port > 1) return 0;
    *p = cur[port];
    return 1;
}
