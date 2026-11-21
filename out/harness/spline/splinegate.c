/* splinegate.c: gate of dp_spline_eval (src/card/dp/spline.c), C side. Reads the case file written by
 * SplineGate.java (the game's own answers, by sampleVolume and by sampleValue, for arbitrary coordinate
 * values), checks every params block with dp_spline_eval_check, runs the kernel and compares bits.
 *
 * Per family it prints: cases, points compared (each point against both game paths), points different
 * (bits differ and the two are not both NaN), NaN-payload-only differences (both NaN, bits differ),
 * check refusals, cases where the game's two paths disagree (volume vs value), the aliased run
 * (out = in[0]) differences, and the control: in each case one table entry of the root op is perturbed
 * and the case must then differ from the game (detected / cases). */
#include "../../../src/card/dp/spline.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fam { char name[64]; long cases, cmp, diff, nan_only, refused, paths_disagree, alias_diff, ctl_cases, ctl_detected, ctl_points_diff, ctl_second, game_nan_paths; };
static struct fam fams[32];
static int nfam; static int shown; static int g_dbg; static const float *g_x0, *g_x1;

static struct fam *family(const char *n)
{
    for (int i = 0; i < nfam; i++) if (strcmp(fams[i].name, n) == 0) return &fams[i];
    snprintf(fams[nfam].name, sizeof fams[nfam].name, "%s", n);
    return &fams[nfam++];
}

static int rd32(FILE *f, uint32_t *v) { return fread(v, 4, 1, f) == 1; }
static void *al(size_t n) { size_t m = (n + 63) & ~(size_t)63; void *p = aligned_alloc(64, m ? m : 64); if (!p) { fprintf(stderr, "oom\n"); exit(2); } memset(p, 0, m ? m : 64); return p; }
static int isnan_bits(uint32_t b) { return (b & 0x7F800000u) == 0x7F800000u && (b & 0x7FFFFFu) != 0; }

/* returns the number of points whose bits differ from exp (not both NaN); *nan counts payload-only differences */
static long run(const struct dp_spline_head *h, const void *blk, uint64_t len, const float *const *in, float *out, uint32_t n, const uint32_t *exp, long *nan)
{
    struct dp_vol v = { 0 };
    v.sx = (int32_t)n; v.sy = 1; v.sz = 1; v.stepx = v.stepy = v.stepz = 1; v.n = n; v.npad = (n + 15) & ~15u;
    (void)h; (void)len;
    dp_spline_eval(&v, blk, in, out);
    long d = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t got; memcpy(&got, &out[i], 4);
        if (got == exp[i]) continue;
        if (g_dbg && getenv("DIFFSHOW") && !isnan_bits(got) && !isnan_bits(exp[i]) && shown++ < 12) { printf("  lane %u game %08x kernel %08x  (%g vs %g) x=%a (%08x) x1=%a\n", i, exp[i], got, (double)*(float *)&exp[i], (double)out[i], (double)g_x0[i], *(const uint32_t *)&g_x0[i], (double)g_x1[i]); }
        if (isnan_bits(got) && isnan_bits(exp[i])) { if (!(*nan)++ && getenv("NANSHOW")) printf("nan-only example: lane %u game %08x kernel %08x\n", i, exp[i], got); continue; }
        d++;
    }
    return d;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: splinegate cases.bin [verbose]\n"); return 2; }
    int verbose = argc > 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    uint32_t u;
    if (!rd32(f, &u)) return 2;
    long total = 0, totdiff = 0, totctl = 0, totctlc = 0;
    for (;;) {
        uint32_t nl, fl, pl, nc, np;
        if (!rd32(f, &nl)) break;
        if (nl == 0) break;
        char name[256] = { 0 }, fam[64] = { 0 };
        if (nl > 255 || fread(name, 1, nl, f) != nl || !rd32(f, &fl) || fl > 63 || fread(fam, 1, fl, f) != fl) { fprintf(stderr, "bad case file\n"); return 2; }
        if (!rd32(f, &pl)) return 2;
        uint8_t *blk = al(pl);
        if (fread(blk, 1, pl, f) != pl || !rd32(f, &nc) || !rd32(f, &np)) return 2;
        uint32_t npad = (np + 15) & ~15u;
        float **in = calloc(nc ? nc : 1, sizeof *in);
        for (uint32_t c = 0; c < nc; c++) { in[c] = al(npad * 4); if (fread(in[c], 4, np, f) != np) return 2; }
        uint32_t *ev = al(npad * 4), *ep = al(npad * 4);
        if (fread(ev, 4, np, f) != np || fread(ep, 4, np, f) != np) return 2;
        struct fam *F = family(fam);
        F->cases++;
        long pd = 0;
        for (uint32_t i = 0; i < np; i++) pd += ev[i] != ep[i] && !(isnan_bits(ev[i]) && isnan_bits(ep[i]));
        F->paths_disagree += pd != 0;
        for (uint32_t i = 0; i < np; i++) F->game_nan_paths += ev[i] != ep[i] && isnan_bits(ev[i]) && isnan_bits(ep[i]);
        if (dp_spline_eval_check(blk, pl) != 0) { F->refused++; printf("REFUSED by dp_spline_eval_check: %s\n", name); continue; }
        const struct dp_spline_head *h = (const struct dp_spline_head *)blk;
        float *out = al(npad * 4);
        long nan1 = 0, nan2 = 0;
        if (getenv("DUMP") && strcmp(getenv("DUMP"), name) == 0) {
            const struct dp_spline_op *os = (const struct dp_spline_op *)(blk + h->ops_off);
            printf("DUMP %s: ncoord %u nops %u nslots %u root %u/%08x\n", name, h->ncoord, h->nops, h->nslots, h->root_kind, h->root_val);
            for (uint32_t k = 0; k < h->nops; k++) { const struct dp_spline_op *o = &os[k]; printf(" op %u kind %d out %d coord %d n %d\n", k, o->kind, o->out, o->coord, o->n);
                if (o->kind == 0) { printf("   const %a\n", (double)*(const float *)&o->constbits); continue; }
                for (int i = 0; i < o->n; i++) printf("   [%d] loc %a der %a%s\n", i, (double)((const float *)(blk + o->loc_off))[i], (double)((const float *)(blk + o->der_off))[i], o->kind == 1 ? "" : ""), o->kind == 1 ? printf("       val %a\n", (double)((const float *)(blk + o->val_off))[i]) : 0; }
        }
        g_dbg = 1; g_x0 = in[0]; g_x1 = nc > 1 ? in[1] : in[0]; long d1 = run(h, blk, pl, (const float *const *)in, out, np, ev, &nan1);
        long d2 = run(h, blk, pl, (const float *const *)in, out, np, ep, &nan2);
        g_dbg = 0;
        F->cmp += 2 * np; F->diff += d1 + d2; F->nan_only += nan1 + nan2;
        if (d1 + d2 && verbose) printf("DIFF %s: volume %ld value %ld of %u\n", name, d1, d2, np);
        if (strncmp(fam, "real-", 5) == 0 && verbose) printf("real %-60s ncoord %u ops %u slots %u: diff %ld, nan-payload-only %ld\n", name, nc, h->nops, h->nslots, d1 + d2, nan1 + nan2);
        /* aliased: out is input 0 */
        if (nc > 0) {
            float *save = al(npad * 4); memcpy(save, in[0], npad * 4);
            long na = 0;
            long da = run(h, blk, pl, (const float *const *)in, in[0], np, ev, &na);
            F->alias_diff += da;
            memcpy(in[0], save, npad * 4); free(save);
        }
        /* control: perturb one table entry of the root op (or the root constant), expect a difference */
        uint8_t *cb = al(pl); memcpy(cb, blk, pl);
        struct dp_spline_head *ch = (struct dp_spline_head *)cb;
        if (ch->nops == 0) {
            ch->root_val ^= 0x00400000u;
        } else {
            struct dp_spline_op *ro = (struct dp_spline_op *)(cb + ch->ops_off) + (ch->nops - 1);
            uint32_t *der = (uint32_t *)(cb + ro->der_off);
            der[0] ^= (der[0] & 0x7FFFFFFFu) ? 0x40000000u : 0x3F800000u; /* a zero slope becomes 1, any other scales by 2^128 or 2^-128 */
        }
        long nc3 = 0;
        long dc = run(ch, cb, pl, (const float *const *)in, out, np, ev, &nc3);
        F->ctl_cases++; F->ctl_detected += dc != 0; F->ctl_points_diff += dc;
        if (dc == 0 && ch->nops) { /* second try: every derivative of the root op, and the value table of a constant node */
            struct dp_spline_op *ro = (struct dp_spline_op *)(cb + ch->ops_off) + (ch->nops - 1);
            uint32_t *der = (uint32_t *)(cb + ro->der_off), *val = (uint32_t *)(cb + ro->val_off);
            for (int i = 0; i < ro->n; i++) { der[i] ^= (der[i] & 0x7FFFFFFFu) ? 0x40000000u : 0x3F800000u; if (ro->kind == DP_SPLINE_MP_CONST) val[i] ^= (val[i] & 0x7FFFFFFFu) ? 0x40000000u : 0x3F800000u; }
            dc = run(ch, cb, pl, (const float *const *)in, out, np, ev, &nc3);
            F->ctl_detected += dc != 0; F->ctl_second += dc != 0;
        }
        if (dc == 0 && verbose) { long nn = 0; for (uint32_t i = 0; i < np; i++) nn += !isnan_bits(ev[i]); printf("control NOT detected: %s (%ld of %u game outputs are not NaN) (root op n=%d)\n", name, nn, np, ch->nops ? ((struct dp_spline_op *)(cb + ch->ops_off) + (ch->nops - 1))->n : 0); }
        free(cb); free(out); free(blk); free(ev); free(ep); for (uint32_t c = 0; c < nc; c++) free(in[c]); free(in);
    }
    printf("%-26s %6s %10s %9s %9s %7s %7s %7s %14s\n", "family", "cases", "compared", "different", "nan-only", "refused", "paths!=", "alias!=", "control det/cs");
    for (int i = 0; i < nfam; i++) {
        struct fam *F = &fams[i];
        printf("%-26s %6ld %10ld %9ld %9ld %7ld %7ld %7ld %8ld/%-5ld (second try %ld)\n", F->name, F->cases, F->cmp, F->diff, F->nan_only, F->refused, F->paths_disagree, F->alias_diff, F->ctl_detected, F->ctl_cases, F->ctl_second);
        total += F->cmp; totdiff += F->diff + F->alias_diff + F->refused; totctl += F->ctl_detected; totctlc += F->ctl_cases;
    }
    for (int i = 0; i < nfam; i++) if (fams[i].game_nan_paths) printf("note: family %s: %ld points where the game's own sampleVolume and sampleValue both give NaN with different bits (payload or sign)\n", fams[i].name, fams[i].game_nan_paths);
    printf("TOTAL compared %ld, different %ld (incl. alias runs and refusals), control detected %ld of %ld cases\n", total, totdiff, totctl, totctlc);
    printf("splinegate: %s\n", totdiff == 0 && totctl > 0 ? "PASS" : "FAIL");
    return totdiff != 0;
}
