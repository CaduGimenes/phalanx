/* Two-player co-op (experimental): a second player character, driven by the second controller, in a split screen. */
#ifndef STW_COOP_H
#define STW_COOP_H
#include "rt.h"
int coop_enabled(void);                   /* STW_COOP=1 / 0, else the launcher's "Two players" setting */
void coop_enter(CPU *c, uint32_t fn);     /* every guest function entry while co-op is on (rt_trace_fn = RT_TRACE_HOOKS) */
int coop_menu_open(void);                 /* the pause menu (or a screen opened from it) is up */
#endif
