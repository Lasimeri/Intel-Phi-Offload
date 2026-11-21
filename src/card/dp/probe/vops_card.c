/* vops_card (card): runs the thirty vector operations of vops.c and judges each against the host's
 * answers (vops_make). Integer code only in this file: answers are compared as bit patterns.
 * Classes per kind are in vops.h. Self-check: a flipped answer of the first operation must be seen.
 *   vops_card FILE */
#include "vops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int nan4(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu); }
static int den4(uint32_t x) { return !(x & 0x7f800000u) && (x & 0x007fffffu); }
static int nan8(uint64_t x) { return (x & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (x & 0x000fffffffffffffull); }
static int den8(uint64_t x) { return !(x & 0x7ff0000000000000ull) && (x & 0x000fffffffffffffull); }

struct op { const char *name; vop_fn *fn; int kind, a, b, c; };
#define X(name, kind, a, b, c) { #name, vop_##name, kind, a, b, c },
static const struct op OPS[] = { VOPS(X) };
#undef X
enum { NOPS = sizeof OPS / sizeof OPS[0] };

/* 1 when the operation is wrong in a judged class. */
static int judge(const struct op *o, const void *in[], const void *gotv, const void *wantv, long n)
{
    const uint32_t *g4 = gotv, *w4 = wantv, *a4 = in[o->a], *b4 = o->b >= 0 ? in[o->b] : NULL, *c4 = o->c >= 0 ? in[o->c] : NULL;
    const uint64_t *g8 = gotv, *w8 = wantv, *a8 = in[o->a], *b8 = o->b >= 0 ? in[o->b] : NULL, *c8 = o->c >= 0 ? in[o->c] : NULL;
    long plain = 0, bad = 0, nan = 0, nan_bad = 0, den = 0, den_bad = 0, first = -1;
    long one_nan = 0, one_nan_other = 0, zeros = 0, zeros_neg = 0, out = 0, out_min = 0, out_zero = 0, out_else = 0;
    for (long i = 0; i < n; i++) {
        switch (o->kind) {
        case K_EXACT4: plain++; if (g4[i] != w4[i]) { bad++; if (first < 0) first = i; } break;
        case K_EXACT8: plain++; if (g8[i] != w8[i]) { bad++; if (first < 0) first = i; } break;
        case K_F32:
            if (nan4(w4[i])) { nan++; nan_bad += !nan4(g4[i]); }
            else if (den4(a4[i]) || den4(b4[i]) || (c4 && den4(c4[i])) || den4(w4[i])) { den++; den_bad += g4[i] != w4[i]; }
            else { plain++; if (g4[i] != w4[i]) { bad++; if (first < 0) first = i; } }
            break;
        case K_F64:
            if (nan8(w8[i])) { nan++; nan_bad += !nan8(g8[i]); }
            else if (den8(a8[i]) || den8(b8[i]) || (c8 && den8(c8[i])) || den8(w8[i])) { den++; den_bad += g8[i] != w8[i]; }
            else { plain++; if (g8[i] != w8[i]) { bad++; if (first < 0) first = i; } }
            break;
        case K_MM: {
            int na = nan4(a4[i]), nb = nan4(b4[i]);
            if (na && nb) { nan++; nan_bad += !nan4(g4[i]); }
            else if (na || nb) { one_nan++; one_nan_other += g4[i] == (na ? b4[i] : a4[i]); }
            else if (!(a4[i] << 1) && !(b4[i] << 1) && a4[i] != b4[i]) { zeros++; zeros_neg += g4[i] == 0x80000000u; }
            else { plain++; if (g4[i] != w4[i]) { bad++; if (first < 0) first = i; } }
            break;
        }
        case K_F2I: {
            uint32_t e = (a4[i] >> 23) & 255;
            if (nan4(a4[i]) || e >= 127 + 31) { out++; out_min += g4[i] == 0x80000000u; out_zero += g4[i] == 0; out_else += g4[i] != 0x80000000u && g4[i] != 0; }
            else { plain++; if (g4[i] != w4[i]) { bad++; if (first < 0) first = i; } }
            break;
        }
        }
    }
    printf("%-6s judged %ld, wrong %ld", o->name, plain, bad);
    if (o->kind == K_F32 || o->kind == K_F64) printf("; NaN expected %ld, not NaN %ld; denormal involved %ld, differing %ld", nan, nan_bad, den, den_bad);
    if (o->kind == K_MM) printf("; both NaN %ld, not NaN %ld; one NaN %ld, card gave the other operand %ld; zeros of unlike sign %ld, card gave -0 %ld", nan, nan_bad, one_nan, one_nan_other, zeros, zeros_neg);
    if (o->kind == K_F2I) printf("; out of range or NaN %ld: card gave 0x80000000 %ld, 0 %ld, other %ld", out, out_min, out_zero, out_else);
    printf("\n");
    if (first >= 0) {
        if (vops_out_bytes(o->kind) == 4) printf("       first wrong at %ld: a %08x b %08x card %08x host %08x\n", first, a4[first], b4 ? b4[first] : 0, g4[first], w4[first]);
        else printf("       first wrong at %ld: a %016llx b %016llx card %016llx host %016llx\n", first, (unsigned long long)a8[first], (unsigned long long)(b8 ? b8[first] : 0), (unsigned long long)g8[first], (unsigned long long)w8[first]);
    }
    return bad != 0 || nan_bad != 0;
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    uint64_t head[2];
    if (!f || fread(head, 8, 2, f) != 2 || head[0] != VOPS_MAGIC || head[1] % 16) { fprintf(stderr, "usage: vops_card FILE (from vops_make)\n"); return 2; }
    long n = (long)head[1];
    void *inbuf[VOPS_NIN], *got = NULL, *want = NULL;
    const void *in[VOPS_NIN];
    for (int k = 0; k < VOPS_NIN; k++) {
        size_t bytes = (size_t)VOPS_IN_BYTES[k] * n;
        if (posix_memalign(&inbuf[k], 64, bytes) || fread(inbuf[k], 1, bytes, f) != bytes) { fprintf(stderr, "vops_card: short file\n"); return 2; }
        in[k] = inbuf[k];
    }
    if (posix_memalign(&got, 64, 8 * (size_t)n) || posix_memalign(&want, 64, 8 * (size_t)n)) return 1;
    int wrong = 0, seen = 0;
    for (int k = 0; k < NOPS; k++) {
        const struct op *o = &OPS[k];
        size_t bytes = (size_t)vops_out_bytes(o->kind) * n;
        if (fread(want, 1, bytes, f) != bytes) { fprintf(stderr, "vops_card: short file at %s\n", o->name); return 2; }
        memset(got, 0xa5, bytes);
        o->fn(in[o->a], o->b >= 0 ? in[o->b] : NULL, o->c >= 0 ? in[o->c] : NULL, got, n);
        wrong += judge(o, in, got, want, n);
        if (k == 0) { /* the judge's own control */
            ((uint32_t *)got)[n / 2] ^= 1;
            printf("control ");
            seen = judge(o, in, got, want, n);
        }
    }
    printf("operations %d, wrong in a judged class %d, control: a flipped answer %s\n", NOPS, wrong, seen ? "was seen" : "was MISSED");
    puts(!wrong && seen ? "PASS" : "FAIL");
    return !(!wrong && seen);
}
