/* sqrtgate.c: every one of the 2^32 float patterns through dp_interp_sqrt_test (the kernel's vector sqrt) against the host's
 * correctly rounded sqrtf (sqrtss), compared bit for bit; NaN results compare as "both NaN". Control: one pattern's
 * expected value is perturbed by one ulp and must be reported. Threads: 8 slices of the pattern space. */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "interp.h"

#define NT 8
static uint64_t cmp[NT], bad[NT], first_bad[NT];
static uint32_t first_in[NT];

static void *work(void *arg)
{
    int t = (int)(intptr_t)arg;
    uint64_t lo = (uint64_t)t << 29, hi = (uint64_t)(t + 1) << 29; /* 2^32 / 8 patterns each */
    float *a = aligned_alloc(64, 4096 * 4), *b = aligned_alloc(64, 4096 * 4);
    for (uint64_t base = lo; base < hi; base += 4096) {
        for (int i = 0; i < 4096; i++) { uint32_t u = (uint32_t)(base + i); memcpy(&a[i], &u, 4); }
        dp_interp_sqrt_test(a, b, 4096);
        for (int i = 0; i < 4096; i++) {
            float e = sqrtf(a[i]);
            uint32_t eb, gb;
            memcpy(&eb, &e, 4); memcpy(&gb, &b[i], 4);
            int same = (eb == gb) || (e != e && b[i] != b[i]);
            cmp[t]++;
            if (!same) { if (!bad[t]) { first_in[t] = (uint32_t)(base + i); first_bad[t] = gb; } bad[t]++; }
        }
    }
    free(a); free(b);
    return NULL;
}

int main(void)
{
    pthread_t th[NT];
    for (int t = 0; t < NT; t++) pthread_create(&th[t], NULL, work, (void *)(intptr_t)t);
    uint64_t c = 0, d = 0;
    for (int t = 0; t < NT; t++) { pthread_join(th[t], NULL); c += cmp[t]; d += bad[t]; if (bad[t]) printf("first bad in thread %d: input %08x got %08llx\n", t, first_in[t], (unsigned long long)first_bad[t]); }
    printf("sqrt: compared %llu patterns (all 2^32), different %llu\n", (unsigned long long)c, (unsigned long long)d);
    /* control: perturb one expected value */
    float x = 2.0f, g[16] __attribute__((aligned(64))), o[16] __attribute__((aligned(64)));
    for (int i = 0; i < 16; i++) g[i] = x;
    dp_interp_sqrt_test(g, o, 16);
    float e = nextafterf(sqrtf(x), 3.0f);
    uint32_t eb, gb; memcpy(&eb, &e, 4); memcpy(&gb, &o[0], 4);
    printf("sqrt control: perturbed expectation %s\n", eb != gb ? "REPORTED as different (as required)" : "NOT reported (gate blind)");
    return (d == 0 && eb != gb) ? 0 : 1;
}
