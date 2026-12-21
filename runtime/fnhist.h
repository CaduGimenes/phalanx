/* Function histogram (STW_FNTRACE=hist): how often every guest function runs, per time window, with the pad input of every port on the same
 * time line. Written to <data dir>/fnhist.log (STW_FNHIST=<file> overrides; STW_FNHIST_MS=<ms> sets the window, default 500).
 * tools/fnhist.py compares windows ("standing" vs "attacking") to find the code behind an action: the player, the camera, allies. */
#ifndef STW_FNHIST_H
#define STW_FNHIST_H
#include <stdint.h>
void fnhist_start(void);                        /* opens the log and starts the writer thread */
void fnhist_hit(uint32_t fn);                   /* a guest function entry (from rt_trace_enter) */
void fnhist_event(const char *fmt, ...);        /* a time-stamped event line (pad changes, callers) */
#endif
