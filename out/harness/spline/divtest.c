/* divtest.c: the kernel's division (div_hermite of src/card/dp/spline.c) against the machine's own
 * correctly rounded division, for the operand range the table rules of spline.h allow:
 * a = 0 or 2^-149 <= a < b, 2^-60 <= b <= 2^61. Counts pairs compared and pairs different. */
#include "../../../src/card/dp/spline.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static uint64_t s[2] = { 0x9E3779B97F4A7C15ull, 0xD1B54A32D192ED03ull };
static uint64_t rnd(void) { uint64_t a = s[0], b = s[1]; s[0] = b; a ^= a << 23; s[1] = a ^ b ^ (a >> 18) ^ (b >> 5); return s[1] + b; }
static float bits2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t f2bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* one operand pair by class; b in range, a in [0, b) */
static void pair(int cls, float *a, float *b)
{
    uint64_t r = rnd();
    uint32_t mb = (uint32_t)(r & 0x7FFFFF), eb = 127 - 60 + (uint32_t)((r >> 24) % 122); /* 2^-60 .. 2^61 */
    if ((r >> 40 & 7) == 0) mb = 0x7FFFFF;
    if ((r >> 43 & 7) == 0) mb = 0;
    *b = bits2f((eb << 23) | mb);
    uint32_t ea, ma = (uint32_t)(rnd() & 0x7FFFFF);
    switch (cls) {
    case 0: ea = eb - (uint32_t)(rnd() % 30); break;                 /* near b */
    case 1: ea = 1 + (uint32_t)(rnd() % (eb)); break;                /* any normal exponent below b's */
    case 2: { /* tiny and denormal dividends, and -0 */
        if ((rnd() & 15) == 0) { *a = bits2f(0x80000000u); return; }
        uint32_t k = (uint32_t)(rnd() % 60); ea = k; if (ea == 0) { *a = bits2f(ma ? ma : 1); return; } break; }
    default: { /* a = nextdown(b), b/2, b/2 +- ulp: ties and edge */
        uint32_t u = f2bits(*b); uint32_t pick = (uint32_t)(rnd() % 5);
        *a = bits2f(pick == 0 ? u - 1 : pick == 1 ? u - 0x00800000u + (uint32_t)(rnd() % 3) - 1 : pick == 2 ? (u & 0x7F800000u) - 0x00800000u : pick == 3 ? 0u : 1u + (uint32_t)(rnd() % 8));
        if (*a >= *b) *a = bits2f(f2bits(*b) - 1);
        return; }
    }
    *a = bits2f((ea << 23) | ma);
    if (*a >= *b) *a = bits2f(f2bits(*b) - 1);
}

int main(int argc, char **argv)
{
    long long rounds = argc > 1 ? atoll(argv[1]) : 1000000;
    int control = argc > 2;
    long long cmp = 0, bad = 0, badtiny = 0, tinyc = 0, denorm = 0;
    float A[16] __attribute__((aligned(64))), B[16] __attribute__((aligned(64))), Q[16] __attribute__((aligned(64)));
    for (long long it = 0; it < rounds; it++) {
        int cls = (int)(it & 3);
        for (int l = 0; l < 16; l++) { pair(cls, &A[l], &B[l]); }
        v16f a = *(v16f *)A, b = *(v16f *)B;
        v16f q = div_hermite(a, b, (kmask)(v16i){ -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 });
        *(v16f *)Q = q;
        for (int l = 0; l < 16; l++) {
            volatile float ref = A[l] / B[l];
            float got = Q[l];
            if (control && it == 5 && l == 3) got = bits2f(f2bits(got) + 1);
            cmp++;
            int tiny = A[l] != 0 && fabsf(A[l]) < 0x1p-100f;
            tinyc += tiny;
            denorm += fabsf(ref) < 0x1p-126f && ref != 0;
            if (f2bits(ref) != f2bits(got)) {
                bad++; badtiny += tiny;
                if ((f2bits(B[l]) & 0x7FFFFF) != 0x7FFFFF && bad < 100000000) { static int shown; if (shown++ < 8) printf("NONALLONES "); } if (bad <= 5) printf("DIFF a=%a b=%a game/machine=%a kernel=%a\n", (double)A[l], (double)B[l], (double)ref, (double)got);
            }
        }
    }
    printf("divtest: compared %lld, different %lld (tiny-dividend lanes %lld, of them different %lld; denormal quotients %lld)\n", cmp, bad, tinyc, badtiny, denorm);
    return bad != 0;
}
