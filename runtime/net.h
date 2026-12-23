/* Online co-op (experimental): lockstep of both players' inputs through the relay in server/ (protocol: docs/ONLINE.md).
 * Both computers run the same two-player game. Each game frame both apply the same pair of controller states, which they exchange
 * through the relay: this computer's controller drives the player of its slot (host = player 1, guest = player 2). */
#ifndef STW_NET_H
#define STW_NET_H
#include "pad.h"
int net_enabled(void);                   /* STW_ONLINE=host:port (and STW_ROOM), else the launcher's online settings */
void net_start(void);                    /* joins the room and waits for the other player (before the guest starts) */
void net_frame(void);                    /* at the start of every game frame: waits until both players' inputs for it are here */
int net_pad(int port, PadState *p);      /* while online, ports 0 and 1: this frame's input of that player (1); else 0 */
void xapi_local_pad(PadState *p);        /* xapi.c: this computer's controller (and STW_SCRIPT) */
#endif
