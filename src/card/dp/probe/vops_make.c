/* vops_make (host): the inputs and this host's answers for vops_card. Random bit patterns over every
 * exponent with zeros, infinities, NaNs and denormals mixed in; integers over the whole range with
 * small values, the extremes and equal pairs mixed in. Layout: vops.h.   vops_make FILE [N] */
#include "vops.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t s = 0x2026111505300001ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

static uint32_t fbits(void)
{
    uint32_t r = (uint32_t)(rnd() >> 16), k = (uint32_t)(rnd() >> 40) % 64;
    if (k == 0) return r & 0x80000000u;                                    /* a zero */
    if (k == 1) return (r & 0x80000000u) | 0x7f800000u;                    /* an infinity */
    if (k == 2) return r | 0x7fc00000u;                                    /* a quiet NaN */
    if (k == 3) return (r & 0x807fffffu) | (r & 0x007fffffu ? 0 : 1);      /* a denormal */
    if (k < 34) return (r & 0x807fffffu) | ((100u + (uint32_t)(rnd() >> 40) % 55u) << 23); /* near 1 */
    if (k < 44) return (r & 0x807fffffu) | ((127u + (uint32_t)(rnd() >> 40) % 34u) << 23); /* 1 .. 2^33: around the int range */
    return r;
}

static uint64_t dbits(void)
{
    uint64_t r = rnd(), k = (rnd() >> 40) % 64;
    if (k == 0) return r & 0x8000000000000000ull;
    if (k == 1) return (r & 0x8000000000000000ull) | 0x7ff0000000000000ull;
    if (k == 2) return r | 0x7ff8000000000000ull;
    if (k == 3) return (r & 0x800fffffffffffffull) | (r & 0x000fffffffffffffull ? 0 : 1);
    if (k < 40) return (r & 0x800fffffffffffffull) | ((uint64_t)(990 + (rnd() >> 40) % 70) << 52);
    return r;
}

static uint32_t ibits(void)
{
    uint32_t r = (uint32_t)(rnd() >> 16), k = (uint32_t)(rnd() >> 40) % 16;
    if (k == 0) return 0;
    if (k == 1) return 0x80000000u;
    if (k == 2) return 0x7fffffffu;
    if (k == 3) return 0xffffffffu;
    if (k < 8) return (uint32_t)((int32_t)r >> 20);                        /* small, either sign */
    return r;
}

static void put(FILE *f, const void *p, size_t bytes) { if (fwrite(p, 1, bytes, f) != bytes) { perror("vops_make"); exit(1); } }

int main(int argc, char **argv)
{
    long n = argc > 2 ? atol(argv[2]) : 131072;
    FILE *f = argc > 1 ? fopen(argv[1], "wb") : NULL;
    if (!f || n <= 0 || n % 16) { fprintf(stderr, "usage: vops_make FILE [N, a multiple of 16]\n"); return 2; }
    uint32_t *ia = malloc(4 * n), *ib = malloc(4 * n), *is = malloc(4 * n), *o4 = malloc(4 * n);
    float *fx = malloc(4 * n), *fy = malloc(4 * n), *fz = malloc(4 * n);
    double *dp = malloc(8 * n), *dq = malloc(8 * n), *dr = malloc(8 * n);
    uint64_t *qu = malloc(8 * n), *qv = malloc(8 * n), *o8 = malloc(8 * n);
    if (!ia || !ib || !is || !o4 || !fx || !fy || !fz || !dp || !dq || !dr || !qu || !qv || !o8) return 1;
    for (long i = 0; i < n; i++) {
        ia[i] = ibits();
        ib[i] = (rnd() >> 40) % 8 == 0 ? ia[i] : ibits();
        is[i] = (uint32_t)(rnd() >> 40) % 32;
        uint32_t b;
        b = fbits(); memcpy(&fx[i], &b, 4);
        b = (rnd() >> 40) % 16 == 0 ? b ^ 0x80000000u : fbits(); memcpy(&fy[i], &b, 4);
        b = fbits(); memcpy(&fz[i], &b, 4);
        uint64_t d;
        d = dbits(); memcpy(&dp[i], &d, 8);
        d = dbits(); memcpy(&dq[i], &d, 8);
        d = dbits(); memcpy(&dr[i], &d, 8);
        qu[i] = rnd(); qv[i] = rnd();
    }
    uint64_t head[2] = { VOPS_MAGIC, (uint64_t)n };
    put(f, head, 16);
    const void *in[VOPS_NIN] = { ia, ib, is, fx, fy, fz, dp, dq, dr, qu, qv };
    for (int k = 0; k < VOPS_NIN; k++) put(f, in[k], (size_t)VOPS_IN_BYTES[k] * n);

#define I(name, expr) for (long i = 0; i < n; i++) { const uint32_t a = ia[i], b = ib[i], c = is[i]; (void)b; (void)c; o4[i] = (uint32_t)(expr); } put(f, o4, 4 * n);
#define F(name, expr) for (long i = 0; i < n; i++) { volatile float x = fx[i], y = fy[i], z = fz[i]; (void)y; (void)z; volatile float r = (expr); memcpy(&o4[i], (void *)&r, 4); } put(f, o4, 4 * n);
#define D(name, expr) for (long i = 0; i < n; i++) { volatile double x = dp[i], y = dq[i], z = dr[i]; (void)z; volatile double r = (expr); memcpy(&o8[i], (void *)&r, 8); } put(f, o8, 8 * n);
#define Q(name, expr) for (long i = 0; i < n; i++) { o8[i] = (expr); } put(f, o8, 8 * n);
    /* the order of VOPS in vops.h */
    I(i_add, a + b) I(i_sub, a - b) I(i_mul, a * b) I(i_and, a & b) I(i_or, a | b) I(i_xor, a ^ b)
    I(i_shl, a << c) I(i_srl, a >> c) I(i_sra, (uint32_t)((int32_t)a >> c))
    I(i_smin, (int32_t)a < (int32_t)b ? a : b) I(i_smax, (int32_t)a > (int32_t)b ? a : b) I(i_umin, a < b ? a : b) I(i_umax, a > b ? a : b)
    F(f_add, x + y) F(f_sub, x - y) F(f_mul, x * y) F(f_fma, fmaf(x, y, z)) F(f_min, fminf(x, y)) F(f_max, fmaxf(x, y))
    for (long i = 0; i < n; i++) { uint32_t b; memcpy(&b, &fx[i], 4); o4[i] = b ^ 0x80000000u; } put(f, o4, 4 * n); /* f_neg */
    for (long i = 0; i < n; i++) { uint32_t b; memcpy(&b, &fx[i], 4); o4[i] = b & 0x7fffffffu; } put(f, o4, 4 * n); /* f_abs */
    for (long i = 0; i < n; i++) { volatile float r = (float)(int32_t)ia[i]; memcpy(&o4[i], (void *)&r, 4); } put(f, o4, 4 * n); /* i2f */
    for (long i = 0; i < n; i++) { float x = fx[i]; o4[i] = (x > -2147483904.0f && x < 2147483648.0f) ? (uint32_t)(int32_t)x : 0; } put(f, o4, 4 * n); /* f2i */
    D(d_add, x + y) D(d_sub, x - y) D(d_mul, x * y) D(d_fma, fma(x, y, z))
    Q(q_and, qu[i] & qv[i]) Q(q_or, qu[i] | qv[i]) Q(q_xor, qu[i] ^ qv[i])
    if (fclose(f)) { perror("vops_make"); return 1; }
    printf("vops_make: %ld cases\n", n);
    return 0;
}
