/* arith_proof.c: the correctly rounded division and square root of arith_knc.h against the host's IEEE
 * binary32 division and square root, through the kernels dp_arith_div, dp_arith_reciprocal and
 * dp_arith_sqrt (host build). Every estimate mode of arith.c is run: exact, +2 ulp, -2 ulp, random in
 * -2..2, random +-2, +1, -1. A NaN matches any NaN. Prints, per class and mode, the count compared,
 * the count different, and a control (the same run with one reference value perturbed must differ).
 * Exit status 0 only if every class of every mode has 0 different and the control is seen. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arith.h"

extern int arith_est_mode;
extern uint32_t arith_est_seed;

#define BATCH 8192
static float A[BATCH] __attribute__((aligned(64))), B[BATCH] __attribute__((aligned(64))), O[BATCH] __attribute__((aligned(64)));
static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rs ^= rs >> 12; rs ^= rs << 25; rs ^= rs >> 27; return rs * 0x2545F4914F6CDD1Dull; }
static float fb(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t bf(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static int same(float x, float y) { return bf(x) == bf(y) || (x != x && y != y); }

static long total, bad, nanpay, nsub, novf;
static const char *cls;

static struct dp_vol vol(void)
{
    struct dp_vol v;
    memset(&v, 0, sizeof v);
    v.sx = BATCH; v.sy = 1; v.sz = 1; v.stepx = v.stepy = v.stepz = 1; v.n = BATCH; v.npad = BATCH;
    return v;
}
static float ref_div(float a, float b) { volatile float x = a, y = b; return x / y; }
static float ref_rcp(float a, float b) { (void)b; volatile float x = a; return 1.0f / x; }
static float ref_sqrt(float a, float b) { (void)b; volatile float x = a; return sqrtf(x); }

static void run(int op, float (*ref)(float, float), long *firstbad)
{
    struct dp_vol v = vol();
    const float *in[2] = { A, B };
    struct dp_arith_div p = { 0 };
    if (op == 0) dp_arith_div(&v, &p, in, O);
    else if (op == 1) dp_arith_reciprocal(&v, &p, in, O);
    else dp_arith_sqrt(&v, &p, in, O);
    for (int i = 0; i < BATCH; i++) {
        float r = ref(A[i], B[i]);
        { uint32_t rb = bf(r) & 0x7FFFFFFFu; if (rb != 0 && rb < 0x00800000u) nsub++; if (rb == 0x7F800000u && (bf(A[i]) & 0x7FFFFFFFu) < 0x7F800000u && (bf(B[i]) & 0x7FFFFFFFu) < 0x7F800000u) novf++; }
        total++;
        if (!same(O[i], r)) {
            if (bad == 0 && firstbad) { *firstbad = i; fprintf(stderr, "  first different [%s]: a %08x b %08x kernel %08x ieee %08x\n", cls, bf(A[i]), bf(B[i]), bf(O[i]), bf(r)); }
            bad++;
        } else if (O[i] != O[i] && bf(O[i]) != bf(r)) nanpay++;
    }
}

/* operand generators */
static float g_bits(void) { return fb((uint32_t)rnd()); }
static float g_normal(int lo, int hi) { uint32_t e = (uint32_t)(127 + lo + (int)(rnd() % (uint64_t)(hi - lo + 1))); return fb(((uint32_t)rnd() & 0x807FFFFFu) | (e << 23)); }
static float g_denorm(void) { return fb((uint32_t)rnd() & 0x807FFFFFu); }
static float g_special(void)
{
    static const uint32_t S[] = { 0, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00000u, 0x7F800001u, 1, 0x80000001u,
        0x007FFFFFu, 0x00800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F800000u, 0xBF800000u, 0x3F7FFFFFu, 0x3F800001u, 0x40000000u, 0x40400000u,
        0x3F000000u, 0x00400000u, 0x007FFFFEu, 0x00FFFFFFu, 0x01000000u, 0x7F000000u, 0x7E800000u, 0x40800000u, 0x4B800000u };
    return fb(S[rnd() % (sizeof S / sizeof S[0])]);
}
static float g_mant_edge(void)
{
    static const uint32_t M[] = { 0, 1, 2, 3, 0x7FFFFF, 0x7FFFFE, 0x7FFFFD, 0x400000, 0x3FFFFF, 0x400001, 0x555555, 0x2AAAAA, 0x6AAAAA, 0x0AAAAA };
    uint32_t e = (uint32_t)(127 + (int)(rnd() % 40) - 20);
    return fb(((uint32_t)rnd() & 0x80000000u) | (e << 23) | M[rnd() % (sizeof M / sizeof M[0])]);
}
static float neighbour(float x) { return fb(bf(x) + (uint32_t)((int)(rnd() % 5) - 2)); }

typedef void (*gen2)(int i);
static void gdiv_bits(int i) { A[i] = g_bits(); B[i] = g_bits(); }
static void gdiv_norm(int i) { A[i] = g_normal(-30, 30); B[i] = g_normal(-30, 30); }
static void gdiv_wide(int i) { A[i] = g_normal(-120, 120); B[i] = g_normal(-120, 120); }
static void gdiv_under(int i) { int ea = -126 + (int)(rnd() % 60); A[i] = g_normal(ea, ea); B[i] = g_normal(-10, 40); }       /* quotient near and below 2^-126 */
static void gdiv_under2(int i) { A[i] = (rnd() & 1) ? g_denorm() : g_normal(-126, -100); B[i] = (rnd() & 3) ? g_normal(0, 24) : g_normal(-3, 3); }
static void gdiv_denorm(int i) { A[i] = g_denorm(); B[i] = (rnd() & 1) ? g_denorm() : g_normal(-2, 2); }
static void gdiv_over(int i) { A[i] = g_normal(90, 127); B[i] = g_normal(-127, -60); }
static void gdiv_over2(int i) { A[i] = g_normal(100, 127); B[i] = g_normal(-5, 5); }
static void gdiv_edge(int i) { A[i] = g_mant_edge(); B[i] = g_mant_edge(); }
static void gdiv_special(int i) { A[i] = (rnd() & 1) ? g_special() : g_normal(-4, 4); B[i] = (rnd() & 1) ? g_special() : g_normal(-4, 4); }
static void gdiv_mixed(int i)
{
    switch (rnd() % 6) { case 0: gdiv_bits(i); break; case 1: gdiv_norm(i); break; case 2: gdiv_special(i); break; case 3: gdiv_denorm(i); break; case 4: gdiv_edge(i); break; default: gdiv_wide(i); }
}
/* a = RN(q * b) for a q near a simple value: the quotient a / b lands within an ulp of q, on or near a float and often near a half way point */
static void gdiv_exactish(int i)
{
    float b = g_normal(-20, 20), q = (rnd() & 1) ? g_normal(-5, 5) : fb((uint32_t)(rnd() & 0x807FFFFFu) | 0x3F800000u);
    A[i] = neighbour(q * b); B[i] = b;
}
static void gdiv_halfway(int i) /* b with few mantissa bits, a with 24: quotients with long expansions and exact ones */
{
    float b = fb((((uint32_t)rnd() & 0x80000000u)) | ((uint32_t)(127 + (int)(rnd() % 30) - 15) << 23) | (((uint32_t)rnd() & 0x7u) << 20));
    float a = fb((((uint32_t)rnd() & 0x80000000u)) | ((uint32_t)(127 + (int)(rnd() % 30) - 15) << 23) | ((uint32_t)rnd() & 0x7FFFFFu));
    A[i] = a; B[i] = b;
}
static void gdiv_pow2(int i) { A[i] = g_normal(-60, 60); B[i] = fb(((uint32_t)rnd() & 0x80000000u) | ((uint32_t)(127 + (int)(rnd() % 120) - 60) << 23)); }

static void gsq_bits(int i) { A[i] = g_bits(); B[i] = 0; }
static void gsq_norm(int i) { A[i] = fb(bf(g_normal(-126, 127)) & 0x7FFFFFFFu); B[i] = 0; }
static void gsq_den(int i) { A[i] = fb(bf(g_denorm()) & 0x7FFFFFFFu); B[i] = 0; }
static void gsq_special(int i) { A[i] = g_special(); B[i] = 0; }
static void gsq_square(int i) { float s = fb(bf(g_normal(-60, 60)) & 0x7FFFFFFFu); A[i] = neighbour(s * s); B[i] = 0; }
static void gsq_edge(int i) { A[i] = fb(bf(g_mant_edge()) & 0x7FFFFFFFu); B[i] = 0; }
static void gsq_den_sq(int i) { A[i] = fb((uint32_t)(rnd() % 2000u)); B[i] = 0; }

static int fail;
static void cls_run(const char *name, int op, float (*ref)(float, float), void (*gen)(int), long n)
{
    cls = name;
    total = bad = nanpay = nsub = novf = 0;
    long fb0 = -1;
    for (long done = 0; done < n; done += BATCH) {
        for (int i = 0; i < BATCH; i++) gen(i);
        run(op, ref, &fb0);
    }
    printf("  %-14s compared %10ld  different %ld  (NaN payload only %ld; denormal results %ld, overflow to inf %ld)\n", name, total, bad, nanpay, nsub, novf);
    if (bad) fail = 1;
}

static void mode_run(int mode, long n)
{
    arith_est_mode = mode;
    arith_est_seed = 0x1234567u * (uint32_t)(mode + 1);
    printf("estimate mode %d\n", mode);
    printf(" division a / b\n");
    cls_run("bits", 0, ref_div, gdiv_bits, n);
    cls_run("normal 2^+-30", 0, ref_div, gdiv_norm, n);
    cls_run("normal 2^+-120", 0, ref_div, gdiv_wide, n);
    cls_run("underflow edge", 0, ref_div, gdiv_under, n);
    cls_run("underflow wide", 0, ref_div, gdiv_under2, n);
    cls_run("denormal", 0, ref_div, gdiv_denorm, n);
    cls_run("overflow edge", 0, ref_div, gdiv_over, n);
    cls_run("overflow near 1", 0, ref_div, gdiv_over2, n);
    cls_run("mantissa edge", 0, ref_div, gdiv_edge, n);
    cls_run("special", 0, ref_div, gdiv_special, n);
    cls_run("mixed", 0, ref_div, gdiv_mixed, n);
    cls_run("near exact", 0, ref_div, gdiv_exactish, n);
    cls_run("few-bit divisor", 0, ref_div, gdiv_halfway, n);
    cls_run("power of two b", 0, ref_div, gdiv_pow2, n);
    printf(" reciprocal 1 / x (b ignored: a = 1)\n");
    {
        /* reciprocal uses only in[0]; the reference is 1 / A */
        cls_run("bits", 1, ref_rcp, gdiv_bits, n);
        cls_run("denormal", 1, ref_rcp, gdiv_denorm, n);
        cls_run("wide", 1, ref_rcp, gdiv_wide, n);
        cls_run("mantissa edge", 1, ref_rcp, gdiv_edge, n);
    }
    printf(" square root\n");
    cls_run("bits", 2, ref_sqrt, gsq_bits, n);
    cls_run("normal", 2, ref_sqrt, gsq_norm, n);
    cls_run("denormal", 2, ref_sqrt, gsq_den, n);
    cls_run("special", 2, ref_sqrt, gsq_special, n);
    cls_run("near square", 2, ref_sqrt, gsq_square, n);
    cls_run("mantissa edge", 2, ref_sqrt, gsq_edge, n);
    cls_run("tiny denormal", 2, ref_sqrt, gsq_den_sq, n);
    /* exhaustive over [1, 4): every float whose square root has a mantissa that matters, both exponent parities */
    cls = "exhaustive [1,4)";
    total = bad = nanpay = nsub = novf = 0;
    long fb0 = -1;
    for (uint32_t b = 0x3F800000u; b < 0x40800000u;) {
        for (int i = 0; i < BATCH; i++) { A[i] = fb(b < 0x40800000u ? b : 0x3F800000u); B[i] = 0; b++; }
        run(2, ref_sqrt, &fb0);
    }
    printf("  %-14s compared %10ld  different %ld\n", "exhaustive[1,4)", total, bad);
    if (bad) fail = 1;
    /* exhaustive over every denormal and the first normal binades */
    total = bad = 0;
    for (uint32_t b = 0; b < 0x01000000u;) {
        for (int i = 0; i < BATCH; i++) { A[i] = fb(b < 0x01000000u ? b : 0); B[i] = 0; b++; }
        run(2, ref_sqrt, &fb0);
    }
    printf("  %-14s compared %10ld  different %ld\n", "exh. [0,2^-125)", total, bad);
    if (bad) fail = 1;
}

/* the control: the kernel result with one lane flipped must be reported by the same comparison */
static void control(void)
{
    struct dp_vol v = vol();
    const float *in[2] = { A, B };
    struct dp_arith_div p = { 0 };
    arith_est_mode = 0;
    for (int i = 0; i < BATCH; i++) { A[i] = g_normal(-5, 5); B[i] = g_normal(-5, 5); }
    dp_arith_div(&v, &p, in, O);
    int seen = 0;
    for (int i = 0; i < BATCH; i++) {
        float r = ref_div(A[i], B[i]);
        if (i == 1234) r = fb(bf(r) ^ 1u);   /* one reference value perturbed */
        if (!same(O[i], r)) seen++;
    }
    printf("control: one reference value perturbed, differences reported %d (want 1)\n", seen);
    if (seen != 1) fail = 1;
}

/* every one of the 2^32 bit patterns through the reciprocal kernel and the square root kernel (a = 1 / x, sqrt) */
static void exhaustive_all(int mode)
{
    arith_est_mode = mode;
    arith_est_seed = 0x777u * (uint32_t)(mode + 1);
    long tr = 0, br = 0, ts = 0, bs = 0;
    cls = "all 2^32";
    long fbd = -1;
    for (uint64_t b = 0; b < 0x100000000ull;) {
        for (int i = 0; i < BATCH; i++) { A[i] = fb((uint32_t)b); B[i] = 0; b++; }
        total = bad = 0; run(1, ref_rcp, &fbd); tr += total; br += bad;
        total = bad = 0; run(2, ref_sqrt, &fbd); ts += total; bs += bad;
    }
    printf("estimate mode %d, all 2^32 patterns: reciprocal compared %ld different %ld; sqrt compared %ld different %ld\n", mode, tr, br, ts, bs);
    if (br || bs) fail = 1;
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "all") == 0) { for (int a = 2; a < argc; a++) exhaustive_all(atoi(argv[a])); control(); printf(fail ? "RESULT FAIL\n" : "RESULT PASS\n"); return fail; }
    long n = argc > 1 ? atol(argv[1]) : 10485760;   /* per class per mode */
    int mlo = argc > 2 ? atoi(argv[2]) : 0, mhi = argc > 3 ? atoi(argv[3]) : 6;
    for (int m = mlo; m <= mhi; m++) mode_run(m, n);
    control();
    printf(fail ? "RESULT FAIL\n" : "RESULT PASS\n");
    return fail;
}
