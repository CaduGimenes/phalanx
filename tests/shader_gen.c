/* Prints sample shaders from vsh.c / psh.c so they can be checked with glslangValidator (tests/check_shaders.sh). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"

static void put(uint32_t *t, int dword, int bit, int len, uint32_t v) { t[dword] |= (v & ((1u << len) - 1)) << bit; }
/* MAC op `mac` and ILU op `ilu` reading v<vin> (A), R<rb> (B) and c[cidx] (C), writing out register `oreg` (mask 0xF) and R<rr>. */
static void tok(uint32_t *t, int mac, int ilu, int vin, int oreg, int rr, int final, int a0x) {
    memset(t, 0, 16);
    put(t, 1, 25, 3, ilu); put(t, 1, 21, 4, mac); put(t, 1, 13, 8, 96 + 5); put(t, 1, 9, 4, vin);
    put(t, 1, 6, 2, 0); put(t, 1, 4, 2, 1); put(t, 1, 2, 2, 2); put(t, 1, 0, 2, 3); put(t, 2, 26, 2, 2);            /* A = v, xyzw */
    put(t, 2, 23, 2, 0); put(t, 2, 21, 2, 1); put(t, 2, 19, 2, 2); put(t, 2, 17, 2, 3); put(t, 2, 13, 4, 2); put(t, 2, 11, 2, 1);   /* B = R2 */
    put(t, 2, 8, 2, 0); put(t, 2, 6, 2, 1); put(t, 2, 4, 2, 2); put(t, 2, 2, 2, 3); put(t, 3, 28, 2, 3);             /* C = c[] */
    put(t, 3, 24, 4, 0xF); put(t, 3, 20, 4, rr); put(t, 3, 16, 4, 0x8); put(t, 3, 12, 4, 0xF); put(t, 3, 11, 1, 1);
    put(t, 3, 3, 8, oreg); put(t, 3, 2, 1, 0); put(t, 3, 1, 1, a0x); put(t, 3, 0, 1, final);
}
int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char path[512];
    uint32_t prog[136 * 4];
    memset(prog, 0, sizeof prog);
    for (int mac = 1; mac <= 13; mac++) {
        tok(&prog[(mac - 1) * 4], mac, mac % 8, mac % 16, mac % 2 ? 0 : 9 + mac % 4, mac % 12, 0, mac == 7);
        if (mac == 13) prog[(mac - 1) * 4 + 3] &= ~(0xFu << 12);     /* ARL only writes A0 (real programs never send it to an output) */
    }
    for (int ilu = 1; ilu <= 7; ilu++) tok(&prog[(12 + ilu) * 4], 0, ilu, 3, 3 + ilu % 3, 1, 0, 0);
    tok(&prog[20 * 4], 1, 0, 0, 0, 0, 1, 0);
    char *vs = vsh_to_glsl(prog, 0, 136);
    snprintf(path, sizeof path, "%s/v0.vert", dir);
    FILE *f = fopen(path, "w"); fputs(vs, f); fclose(f); free(vs);

    /* fragment: no combiner stages, then stages using every input mapping / register, bump env map, alpha test */
    for (int variant = 0; variant < 4; variant++) {
        PshState s; memset(&s, 0, sizeof s);
        if (variant >= 1) {
            s.control = 2 | (variant == 3 ? 0x1110 : 0);
            s.stage_program = variant == 2 ? (1 | 6 << 5 | 2 << 10 | 4 << 15) : (1 | 1 << 5 | 3 << 10 | 4 << 15);
            s.other_stage_input = 0;
            for (int i = 0; i < 2; i++) {
                s.rgb_icw[i] = 0x08u << 24 | (0x24u + i) << 16 | 0xC1u << 8 | 0x3Cu;
                s.alpha_icw[i] = 0x18u << 24 | 0x05u << 16 | 0x42u << 8 | 0xEDu;
                s.rgb_ocw[i] = (variant == 3 ? 0x4u : 0x3u) << 12 | 0xC << 8 | 0xD << 4 | 0x0;
                s.alpha_ocw[i] = 0x10u << 12 | 0xC << 8;
            }
            s.final0 = 0x0C0D0E0Fu; s.final1 = 0x0C0D0E00u | 0xE0;
            s.alpha_test = 1; s.alpha_func = 0x204;
        }
        char *ps = psh_to_glsl(&s);
        snprintf(path, sizeof path, "%s/p%d.frag", dir, variant);
        f = fopen(path, "w"); fputs(ps, f); fclose(f); free(ps);
    }
    return 0;
}
