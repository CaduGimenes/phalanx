/* See fnhist.h. Counters are a flat array indexed by guest address (calloc'd: only the pages of functions that run are touched); every counter
 * that goes 0 -> 1 is listed so the writer only visits functions that ran. Log format, one record per line:
 *   W <t>                 a window ends at t seconds (since start); the lines after it are that window's counts
 *   F <addr hex> <count>  entries of one function in that window
 *   E <t> <text>          an event (pad state changes per port, callers of the input functions) */
#include "fnhist.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "paths.h"

#define SPAN 0x800000u                          /* guest code lives far below 8 MB */
static uint32_t *counts;
static uint32_t *touched, ntouched;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *out;
static struct timespec t0;
static uint64_t dropped;                        /* entries outside SPAN */

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
}

void fnhist_hit(uint32_t fn) {
    if (!counts) return;
    if (fn >= SPAN) { __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED); return; }
    if (__atomic_fetch_add(&counts[fn], 1, __ATOMIC_RELAXED) == 0) {
        pthread_mutex_lock(&lock);
        if (ntouched < SPAN) touched[ntouched++] = fn;
        pthread_mutex_unlock(&lock);
    }
}

void fnhist_event(const char *fmt, ...) {
    if (!out) return;
    char b[512];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    pthread_mutex_lock(&lock);
    fprintf(out, "E %.3f %s\n", now(), b);
    pthread_mutex_unlock(&lock);
}

static void *writer(void *arg) {
    useconds_t ms = (useconds_t)(uintptr_t)arg;
    uint32_t *list = malloc(SPAN * sizeof *list);
    for (;;) {
        usleep(ms * 1000);
        pthread_mutex_lock(&lock);
        uint32_t n = ntouched;
        for (uint32_t i = 0; i < n; i++) list[i] = touched[i];
        ntouched = 0;
        fprintf(out, "W %.3f\n", now());
        pthread_mutex_unlock(&lock);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t v = __atomic_exchange_n(&counts[list[i]], 0, __ATOMIC_RELAXED);
            if (v) fprintf(out, "F %x %u\n", list[i], v);
        }
        fflush(out);
    }
    return NULL;
}

void fnhist_start(void) {
    char path[1200];
    if (getenv("STW_FNHIST")) snprintf(path, sizeof path, "%s", getenv("STW_FNHIST"));
    else stw_path(path, sizeof path, "fnhist.log");
    out = fopen(path, "w");
    if (!out) { perror(path); return; }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    touched = malloc(SPAN * sizeof *touched);
    counts = calloc(SPAN, sizeof *counts);
    int ms = getenv("STW_FNHIST_MS") ? atoi(getenv("STW_FNHIST_MS")) : 500;
    if (ms < 50) ms = 50;
    fprintf(stderr, "stw: function histogram every %d ms -> %s\n", ms, path);
    pthread_t th;
    pthread_create(&th, NULL, writer, (void *)(uintptr_t)ms);
    pthread_detach(th);
}
