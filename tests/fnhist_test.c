/* Synthetic check of the function histogram and tools/fnhist.py: two phases with different functions, and a pad event between them. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "fnhist.h"
void stw_path(char *out, size_t n, const char *rel) { snprintf(out, n, "/tmp/%s", rel); }
int main(void) {
    fnhist_start();
    for (int ms = 0; ms < 3000; ms += 10) {                  /* 0-3 s "standing": the frame loop and idle code */
        for (int i = 0; i < 10; i++) fnhist_hit(0x11000);
        fnhist_hit(0x22000);
        usleep(10000);
    }
    fnhist_event("pad port=0 btn=00 A=255");
    for (int ms = 0; ms < 3000; ms += 10) {                  /* 3-6 s "attacking": the same, plus the attack code, the idle code runs less often */
        for (int i = 0; i < 10; i++) fnhist_hit(0x11000);
        fnhist_hit(0x33000); fnhist_hit(0x33000);
        if (ms % 50 == 0) fnhist_hit(0x22000);
        if (ms % 20 == 0) for (int i = 0; i < 30; i++) fnhist_hit(0x11000);
        usleep(10000);
    }
    usleep(700000);
    return 0;
}
