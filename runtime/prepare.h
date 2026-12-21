/* First-run preparation of the app: turns the user's own disc into <data dir>/lifted/<game>-<build>/lifted.<dylib|so|dll>
 * (analysis of default.xbe, x86 -> C translation, clang). Nothing derived from the game ever ships with the app.
 * The launcher (launcher.cpp) runs it on a worker thread and shows its progress. */
#ifndef STW_PREPARE_H
#define STW_PREPARE_H
#include <stddef.h>
int stw_lifted_ready(void);       /* 1 when the translated code for this game and runtime build exists (always 1 in a developer build that links it in) */
typedef void (*StwPrepLog)(const char *line, void *ctx);
typedef void (*StwPrepStep)(int index, int total, const char *title, void *ctx);
/* Runs every step on the calling thread. *cancel is polled; returns 0 on success, otherwise fills err. game_root holds default.xbe. */
int stw_prepare_game(const char *game_root, StwPrepLog log, StwPrepStep step, volatile int *cancel, void *ctx, char *err, size_t errlen);
#endif
