/* genops_card: the card's answers for the compiler-selected float32 vector operations (genops.c)
 * against the host's (genops_make). Cases are split: both sides must agree bit for bit when no
 * denormal is involved; NaN results count as equal when both are NaN; cases with a denormal input
 * or expected result are counted apart, because the card's vector unit may flush them.
 *   genops_card FILE */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void gen_add(const float *a, const float *b, float *o, long n);
void gen_sub(const float *a, const float *b, float *o, long n);
void gen_mul(const float *a, const float *b, float *o, long n);
void gen_fma(const float *a, const float *b, const float *c, float *o, long n);

static int is_nan(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu); }
static int is_den(uint32_t x) { return !(x & 0x7f800000u) && (x & 0x007fffffu); }

static int judge(const char *name, const uint32_t *a, const uint32_t *b, const uint32_t *c, const uint32_t *got, const uint32_t *want, long n)
{
    long plain = 0, plain_bad = 0, den = 0, den_bad = 0, nan = 0, nan_bad = 0, first = -1;
    for (long i = 0; i < n; i++) {
        int d = is_den(a[i]) || is_den(b[i]) || (c && is_den(c[i])) || is_den(want[i]);
        if (is_nan(want[i])) { nan++; nan_bad += !is_nan(got[i]); continue; }
        if (d) { den++; den_bad += got[i] != want[i]; continue; }
        plain++;
        if (got[i] != want[i]) { if (first < 0) first = i; plain_bad++; }
    }
    printf("%-4s no denormal: %ld cases, wrong %ld; NaN expected: %ld, not NaN on the card %ld; denormal involved: %ld, differing %ld\n",
           name, plain, plain_bad, nan, nan_bad, den, den_bad);
    if (first >= 0) printf("     first wrong at %ld: a %08x b %08x c %08x card %08x host %08x\n", first, a[first], b[first], c ? c[first] : 0, got[first], want[first]);
    return plain_bad != 0 || nan_bad != 0;
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    uint64_t head[2];
    if (!f || fread(head, 8, 2, f) != 2 || head[0] != 0x3153504f4e4547ull) { fprintf(stderr, "usage: genops_card FILE (from genops_make)\n"); return 2; }
    long n = (long)head[1];
    float *in = NULL, *out = NULL;
    if (posix_memalign((void **)&in, 64, 7 * (size_t)n * 4) || posix_memalign((void **)&out, 64, (size_t)n * 4)) return 1;
    if (fread(in, 4, 7 * (size_t)n, f) != 7 * (size_t)n) { fprintf(stderr, "genops_card: short file\n"); return 2; }
    const float *a = in, *b = a + n, *c = b + n;
    const uint32_t *ua = (const uint32_t *)a, *ub = (const uint32_t *)b, *uc = (const uint32_t *)c, *e = (const uint32_t *)(c + n);
    int bad = 0;
    gen_add(a, b, out, n); bad |= judge("add", ua, ub, NULL, (const uint32_t *)out, e, n);
    gen_sub(a, b, out, n); bad |= judge("sub", ua, ub, NULL, (const uint32_t *)out, e + n, n);
    gen_mul(a, b, out, n); bad |= judge("mul", ua, ub, NULL, (const uint32_t *)out, e + 2 * n, n);
    gen_fma(a, b, c, out, n); bad |= judge("fma", ua, ub, uc, (const uint32_t *)out, e + 3 * n, n);
    /* the judge's control: one flipped answer in a no-denormal case must be seen */
    gen_add(a, b, out, n);
    long k = 0;
    while (k < n && (is_nan(e[k]) || is_den(ua[k]) || is_den(ub[k]) || is_den(e[k]))) k++;
    ((uint32_t *)out)[k] ^= 1;
    int seen = judge("ctl", ua, ub, NULL, (const uint32_t *)out, e, n);
    printf("control: a flipped answer %s\n", seen ? "was seen" : "was MISSED");
    puts(!bad && seen ? "PASS" : "FAIL");
    return !(!bad && seen);
}
