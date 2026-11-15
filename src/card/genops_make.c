/* genops_make (host): inputs and this host's IEEE answers for genops_card. Random bit patterns over
 * every exponent, with zeros, infinities, NaNs and denormals mixed in.   genops_make FILE [N] */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t s = 0x2026111418530001ull;
static uint32_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 16); }
static float pick(void)
{
    uint32_t r = rnd(), k = rnd() % 64, bits;
    if (k == 0) bits = r & 0x80000000u;                                   /* a zero */
    else if (k == 1) bits = (r & 0x80000000u) | 0x7f800000u;              /* an infinity */
    else if (k == 2) bits = r | 0x7fc00000u;                              /* a quiet NaN */
    else if (k == 3) bits = (r & 0x807fffffu) | (r & 0x007fffffu ? 0 : 1);/* a denormal */
    else if (k < 34) bits = (r & 0x807fffffu) | ((100u + rnd() % 55u) << 23); /* near 1: exponents -27..27 */
    else bits = r;                                                        /* anything */
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

int main(int argc, char **argv)
{
    long n = argc > 2 ? atol(argv[2]) : 1048576;
    FILE *f = argc > 1 ? fopen(argv[1], "wb") : NULL;
    if (!f || n <= 0 || n % 16) { fprintf(stderr, "usage: genops_make FILE [N, a multiple of 16]\n"); return 2; }
    float *a = malloc(7 * (size_t)n * 4), *b = a + n, *c = b + n, *ea = c + n, *es = ea + n, *em = es + n, *ef = em + n;
    if (!a) return 1;
    for (long i = 0; i < n; i++) {
        volatile float x = pick(), y = pick(), z = pick();
        a[i] = x; b[i] = y; c[i] = z;
        ea[i] = x + y; es[i] = x - y; em[i] = x * y; ef[i] = fmaf(x, y, z);
    }
    uint64_t head[2] = { 0x3153504f4e4547ull, (uint64_t)n }; /* "GENOPS1" */
    fwrite(head, 8, 2, f);
    fwrite(a, 4, 7 * (size_t)n, f);
    fclose(f);
    printf("genops_make: %ld cases, %zu bytes\n", n, 16 + 28 * (size_t)n);
    return 0;
}
