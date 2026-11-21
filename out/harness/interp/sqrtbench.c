/* sqrtbench.c: host throughput of the kernel's integer-recurrence sqrt against the plain scalar sqrtf loop, same inputs,
 * repeated and interleaved; the card has no vector sqrt instruction, so on the card the plain form is the x87 or libm path
 * that kncv.h forbids and this host figure only states what the recurrence costs where a hardware sqrt exists. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "interp.h"

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(void)
{
    enum { N = 1 << 16, REP = 200 };
    float *a = aligned_alloc(64, N * 4), *b = aligned_alloc(64, N * 4), *c = aligned_alloc(64, N * 4);
    uint32_t s = 12345;
    for (int i = 0; i < N; i++) { s = s * 1664525u + 1013904223u; uint32_t u = (s >> 9) | 0x3F800000u; u += (s & 0x3F) << 23; memcpy(&a[i], &u, 4); }
    double tk[5], tp[5];
    volatile float sink = 0;
    for (int r = 0; r < 5; r++) {
        double t0 = now();
        for (int k = 0; k < REP; k++) dp_interp_sqrt_test(a, b, N);
        tk[r] = now() - t0;
        t0 = now();
        for (int k = 0; k < REP; k++) { for (int i = 0; i < N; i++) c[i] = sqrtf(a[i]); __asm__ volatile("" ::: "memory"); }
        tp[r] = now() - t0;
        sink += b[7] + c[7];
    }
    int bad = 0;
    for (int i = 0; i < N; i++) bad += memcmp(&b[i], &c[i], 4) != 0;
    double mk = 1e300, mp = 1e300, xk = 0, xp = 0;
    for (int r = 0; r < 5; r++) { if (tk[r] < mk) mk = tk[r]; if (tk[r] > xk) xk = tk[r]; if (tp[r] < mp) mp = tp[r]; if (tp[r] > xp) xp = tp[r]; }
    double n = (double)N * REP;
    printf("host (Ryzen 7 5800X, clang -O2 AVX2-less generic x86-64): recurrence %.1f to %.1f Msqrt/s, plain sqrtf loop %.1f to %.1f Msqrt/s; outputs differing: %d\n",
           n / xk / 1e6, n / mk / 1e6, n / xp / 1e6, n / mp / 1e6, bad);
    return bad != 0;
}
