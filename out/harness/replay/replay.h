/* replay.h: the shared engine of the five replay programs (replay_arith.c, replay_noise.c, replay_interp.c,
 * replay_aquifer.c, replay_blocks.c). A replay program reads a case file written by a Dump<Kernel>.java (the
 * game's own answers to inputs the gate of that front generated), runs the front's check function on every
 * params block, calls the kernel, compares the kernel's output with the game's answer as bit patterns, prints
 * per kernel the count compared and the count different, then a control (one bit of one input is flipped, the
 * kernel is rerun, and its output must differ from the game's answer), then PASS or FAIL.
 *
 * NO FLOATING POINT in this file or in any replay_<k>.c: a value is held and compared as uint32_t or uint64_t
 * bits, counts are printed as integers. On the card a scalar float goes through the x87 stack and would taint
 * the test (docs/fronts/replay.md, section "float-free").
 *
 * FILE FORMAT (all little-endian; docs/fronts/replay.md has the table):
 *   head, 64 bytes: u32 magic "RPLY", u32 version 1, u32 family, u32 ncases, u64 total bytes, u32 head_len (64),
 *                   u32 case_head_len (192), 32 bytes zero
 *   case: struct rp_chead (192 bytes: lengths first), then each part padded to 64 bytes, in this order:
 *         volume (vol_len bytes, a struct dp_vol, or none), params (params_len), inputs 0..nin-1 (inlen[i]),
 *         expected outputs 0..nout-1 (outlen[i] valid bytes).
 *   The kernel's output buffer j is allocated outalloc[j] bytes (at least outlen[j]); only the first outlen[j]
 *   bytes are compared, with outcmp[j]: 0 words equal, 1 words equal or both NaN (the gate of arith and of the
 *   interp square root treat two NaNs of different payload as equal; counted separately), 2 bytes equal,
 *   3 a family comparator (blocks: only the bytes of the output block that carry data).
 *   flags bit 0: the kernel runs with its output buffer 0 the SAME array as input 0 (aliasing).
 *   flags bit 1: output 0 lanes from outlen to outalloc (the padding) must have been written by the kernel (mcdensity.h).
 *   status: the value the kernel's call must return (0 for a void kernel).
 */
#ifndef REPLAY_H
#define REPLAY_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RP_MAGIC 0x594C5052u
#define RP_VERSION 1u
#define RP_MAXIN 12
#define RP_MAXOUT 4
#define RP_MAXK 64
#define RP_PAT 0xA5u
#define RP_GUARD 64u

struct rp_head {
    uint32_t magic, version, family, ncases;
    uint64_t total;
    uint32_t head_len, case_head_len;
    uint32_t pad[8];
};
struct rp_chead {
    uint32_t case_len, kernel, mode, flags;
    uint32_t nin, nout, vol_len, params_len;
    uint32_t arg[8];
    uint32_t inlen[RP_MAXIN];
    uint32_t outlen[RP_MAXOUT];
    uint32_t outalloc[RP_MAXOUT];
    uint32_t outcmp[RP_MAXOUT];
    int32_t status;
    uint32_t pad[7];
};
_Static_assert(sizeof(struct rp_head) == 64, "file head");
_Static_assert(sizeof(struct rp_chead) == 192, "case head");

struct rp_case {
    const struct rp_chead *h;
    const uint8_t *vol, *params, *in[RP_MAXIN], *out[RP_MAXOUT];
};

/* what the family's exec gets: private, 64-byte aligned working copies; out[] are the kernel's output buffers */
struct rp_run {
    const struct rp_case *c;
    void *vol, *params, *in[RP_MAXIN], *out[RP_MAXOUT];
    void *mem[RP_MAXIN + RP_MAXOUT + 3];
    unsigned nmem;
    size_t guard_at[RP_MAXOUT]; /* where the 64 guard bytes of output j begin */
};

struct rp_kernel {
    const char *name;
    const char *unit; /* what a compared unit is: "lanes", "words", "bytes" */
};

struct rp_family {
    const char *name;
    uint32_t id;
    uint32_t nk;                    /* kernel numbers 1..nk; kernels[k] describes kernel k */
    const struct rp_kernel *kernels;
    int (*check)(uint32_t kernel, const void *params, uint64_t len); /* 0 accepts; NULL: no check */
    int (*exec)(const struct rp_run *r);                             /* calls the kernel; returns its status (0 for void) */
    void (*setmode)(uint32_t mode);                                  /* may be NULL */
    /* outcmp 3: returns the number of differing units, sets *units compared */
    uint64_t (*special)(uint32_t kernel, const uint8_t *got, const uint8_t *want, uint32_t len, uint64_t *units);
};

struct rp_tally {
    uint64_t cases, units, diff, nanonly, stray, refused, badstatus;
};

struct rp_flip {
    int what;       /* 0 none, 1 an input, 2 the params */
    unsigned idx;   /* input number */
    uint32_t off;   /* byte offset */
    unsigned bit;
};

static inline uint32_t rp_pad64(uint32_t n) { return (n + 63u) & ~63u; }
static inline int rp_isnan32(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu) != 0; }
static inline uint32_t rp_ld32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rp_ld64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void *rp_alloc(struct rp_run *r, size_t n)
{
    void *p = NULL;
    size_t m = (n + 63u) & ~(size_t)63u;
    if (posix_memalign(&p, 64, m + RP_GUARD)) { fprintf(stderr, "replay: out of memory (%zu bytes)\n", m); exit(2); }
    memset(p, 0, m + RP_GUARD);
    r->mem[r->nmem++] = p;
    return p;
}

/* working copies of one case; the flip (if any) is applied to the copy */
static void rp_make(struct rp_run *r, const struct rp_case *c, const struct rp_flip *fl)
{
    const struct rp_chead *h = c->h;
    r->c = c;
    r->nmem = 0;
    r->vol = r->params = NULL;
    if (h->vol_len) { r->vol = rp_alloc(r, h->vol_len); memcpy(r->vol, c->vol, h->vol_len); }
    r->params = rp_alloc(r, h->params_len ? h->params_len : 64);
    if (h->params_len) memcpy(r->params, c->params, h->params_len);
    for (uint32_t i = 0; i < RP_MAXIN; i++) r->in[i] = NULL;
    for (uint32_t i = 0; i < RP_MAXOUT; i++) { r->out[i] = NULL; r->guard_at[i] = 0; }
    for (uint32_t i = 0; i < h->nin; i++) {
        size_t sz = h->inlen[i];
        if ((h->flags & 1u) && i == 0 && h->nout > 0 && h->outalloc[0] > sz) sz = h->outalloc[0];
        r->in[i] = rp_alloc(r, sz ? sz : 64);
        memcpy(r->in[i], c->in[i], h->inlen[i]);
        if ((h->flags & 1u) && i == 0) {
            r->guard_at[0] = (sz + 63u) & ~(size_t)63u;
            memset((uint8_t *)r->in[0] + r->guard_at[0], (int)RP_PAT, RP_GUARD);
        }
    }
    for (uint32_t j = 0; j < h->nout; j++) {
        if ((h->flags & 1u) && j == 0 && h->nin > 0) { r->out[0] = r->in[0]; continue; }
        size_t sz = h->outalloc[j];
        r->out[j] = rp_alloc(r, sz ? sz : 64);
        r->guard_at[j] = (sz + 63u) & ~(size_t)63u;
        memset(r->out[j], (int)RP_PAT, r->guard_at[j] + RP_GUARD);
    }
    if (fl && fl->what == 1) ((uint8_t *)r->in[fl->idx])[fl->off + (fl->bit >> 3)] ^= (uint8_t)(1u << (fl->bit & 7u));
    if (fl && fl->what == 2) ((uint8_t *)r->params)[fl->off + (fl->bit >> 3)] ^= (uint8_t)(1u << (fl->bit & 7u));
}

static void rp_free(struct rp_run *r)
{
    for (unsigned i = 0; i < r->nmem; i++) free(r->mem[i]);
    r->nmem = 0;
}

/* compare output j; adds the units compared to *units, the NaN-payload-only lanes to *nan; returns the differing units */
static uint64_t rp_compare(const struct rp_family *F, const struct rp_run *r, uint32_t j, uint64_t *units, uint64_t *nan)
{
    const struct rp_chead *h = r->c->h;
    const uint8_t *got = (const uint8_t *)r->out[j], *want = r->c->out[j];
    uint32_t len = h->outlen[j], kind = h->outcmp[j];
    uint64_t d = 0;
    if (kind == 3) {
        uint64_t u = 0;
        d = F->special ? F->special(h->kernel, got, want, len, &u) : 1;
        *units += u;
        return d;
    }
    if (kind == 2) {
        for (uint32_t i = 0; i < len; i++) d += got[i] != want[i];
        *units += len;
        return d;
    }
    for (uint32_t i = 0; i + 4 <= len; i += 4) {
        uint32_t a = rp_ld32(got + i), b = rp_ld32(want + i);
        if (a == b) continue;
        if (kind == 1 && rp_isnan32(a) && rp_isnan32(b)) { (*nan)++; continue; }
        d++;
    }
    *units += len / 4;
    return d;
}

/* one case: check, run, compare. Returns the number of differences (units, a wrong status counts 1, a stray
 * write counts 1 a buffer) or -1 when the check refused the params block. T may be NULL (control runs). */
static int64_t rp_exec_case(const struct rp_family *F, const struct rp_case *c, struct rp_tally *T, const struct rp_flip *fl)
{
    struct rp_run r;
    const struct rp_chead *h = c->h;
    int64_t bad = 0;
    uint64_t units = 0, nan = 0, diff = 0, stray = 0;
    rp_make(&r, c, fl);
    if (F->setmode) F->setmode(h->mode);
    if (F->check && h->params_len && F->check(h->kernel, r.params, h->params_len) != 0) {
        if (T) { T->cases++; T->refused++; }
        rp_free(&r);
        return -1;
    }
    int st = F->exec(&r);
    if (st != h->status) bad++;
    if (st != h->status && T) T->badstatus++;
    if (h->status == 0 || st == h->status) {
        for (uint32_t j = 0; j < h->nout; j++) {
            diff += rp_compare(F, &r, j, &units, &nan);
            if (j == 0 && (h->flags & 2u)) { /* the padding rule of mcdensity.h: lanes valid..alloc must have been written */
                for (uint32_t i = h->outlen[0]; i + 4 <= h->outalloc[0]; i += 4) { units++; diff += rp_ld32((const uint8_t *)r.out[0] + i) == 0xA5A5A5A5u; }
            }
            const uint8_t *g = (const uint8_t *)r.out[j] + r.guard_at[j];
            if (j == 0 && (h->flags & 1u)) g = (const uint8_t *)r.in[0] + r.guard_at[0];
            for (uint32_t i = 0; i < RP_GUARD; i++) if (g[i] != RP_PAT) { stray++; break; }
        }
    }
    if (h->nout == 0) units++; /* a case with no output compares its status: one unit */
    bad += (int64_t)diff + (int64_t)stray;
    if (T) { T->cases++; T->units += units; T->diff += diff; T->nanonly += nan; T->stray += stray; }
    rp_free(&r);
    return bad;
}

static void *rp_slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    void *p = NULL;
    long n;
    if (!f) { perror(path); exit(2); }
    if (fseek(f, 0, SEEK_END) || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) { fprintf(stderr, "%s: empty or unreadable\n", path); exit(2); }
    if (posix_memalign(&p, 4096, ((size_t)n + 4095u) & ~(size_t)4095u)) { fprintf(stderr, "%s: no memory\n", path); exit(2); }
    if (fread(p, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: short read\n", path); exit(2); }
    fclose(f);
    *len = (size_t)n;
    return p;
}

/* the control: flip one bit of one input of a case, rerun, require a difference from the game's answer. A flip that leaves the
 * output unchanged (a NaN lane, a masked lane) moves to the next bit, input, lane, and finally params offsets that the family's
 * check still accepts. Returns 1 when a flip was seen (printed when say). */
static int rp_try_case(const struct rp_family *F, const struct rp_case *cs, uint32_t ci, int say)
{
    static const unsigned bits[] = { 0, 7, 22, 30, 31 };
    const struct rp_case *c = &cs[ci];
    const struct rp_chead *h = c->h;
    for (int what = 1; what <= 2; what++) {
        uint32_t nobj = what == 1 ? h->nin : 1u;
        for (uint32_t o = 0; o < nobj; o++) {
            uint32_t len = what == 1 ? h->inlen[o] : h->params_len;
            /* an input is sampled over its whole length (256 words, evenly spread); params only in the first 1024 bytes (the head and the first
             * tables), because a bit inside a table of indices could send a kernel out of bounds where no check can see it */
            uint32_t nw = len / 4u, ns = nw < 256u ? nw : 256u;
            for (uint32_t t = 0; t < ns; t++) {
                uint32_t off = what == 1 ? (uint32_t)((uint64_t)nw * t / ns) * 4u : t * 4u;
                for (unsigned b = 0; b < sizeof bits / sizeof bits[0]; b++) {
                    struct rp_flip fl = { what, o, off, bits[b] };
                    int64_t d = rp_exec_case(F, c, NULL, &fl);
                    if (d > 0) {
                        if (say) printf("control: SEEN in case %u (kernel %s): %s %u byte %u bit %u flipped, %lld units differ from the game's answer\n", ci,
                            F->kernels[h->kernel].name, what == 1 ? "input" : "params", o, off, bits[b], (long long)d);
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

/* the control of the file: the first case that shows a flip (the first case when it does); then, per kernel, the first three cases of it
 * (a kernel whose cases have no input and no params the flip can reach, such as a plan over a volume, cannot show one: listed, not failed) */
static int rp_control(const struct rp_family *F, const struct rp_case *cs, uint32_t ncases)
{
    int seen = 0;
    uint32_t lim = ncases < 48u ? ncases : 48u;
    for (uint32_t ci = 0; ci < lim && !seen; ci++) seen = rp_try_case(F, cs, ci, 1);
    if (!seen) printf("control: NOT SEEN in the first %u cases\n", lim);
    uint32_t nseen = 0, nker = 0;
    for (uint32_t k = 1; k <= F->nk; k++) {
        uint32_t tried = 0;
        int s = 0, any = 0;
        for (uint32_t ci = 0; ci < ncases && tried < 3 && !s; ci++) {
            if (cs[ci].h->kernel != k) continue;
            any = 1; tried++;
            s = rp_try_case(F, cs, ci, 0);
        }
        if (!any) continue;
        nker++; nseen += (uint32_t)s;
        printf("  control, kernel %-26s %s\n", F->kernels[k].name, s ? "seen" : "not seen (no input or params bit the flip could reach changes its answer)");
    }
    printf("control per kernel: seen for %u of %u kernels\n", nseen, nker);
    return seen;
}

static int rp_main(int argc, char **argv, const struct rp_family *F)
{
    size_t flen;
    if (argc < 2) { fprintf(stderr, "usage: %s CASES.BIN\n", argv[0]); return 2; }
    const uint8_t *base = (const uint8_t *)rp_slurp(argv[1], &flen);
    const struct rp_head *hd = (const struct rp_head *)base;
    if (flen < sizeof *hd || hd->magic != RP_MAGIC || hd->version != RP_VERSION || hd->family != F->id || hd->total != flen ||
        hd->head_len != sizeof *hd || hd->case_head_len != sizeof(struct rp_chead) || hd->ncases == 0) {
        fprintf(stderr, "replay: %s is not a %s case file (magic %08x version %u family %u cases %u total %llu of %llu bytes)\n", argv[1], F->name, hd->magic,
            hd->version, hd->family, hd->ncases, (unsigned long long)hd->total, (unsigned long long)flen);
        return 2;
    }
    struct rp_case *cs = (struct rp_case *)calloc(hd->ncases, sizeof *cs);
    if (!cs) return 2;
    uint64_t at = hd->head_len;
    for (uint32_t i = 0; i < hd->ncases; i++) {
        const struct rp_chead *h = (const struct rp_chead *)(base + at);
        uint64_t o = sizeof *h;
        if (at + sizeof *h > flen || h->case_len < sizeof *h || (h->case_len & 63u) || at + h->case_len > flen || h->kernel < 1 || h->kernel > F->nk ||
            h->nin > RP_MAXIN || h->nout > RP_MAXOUT) { fprintf(stderr, "replay: case %u malformed (head)\n", i); return 2; }
        cs[i].h = h;
        cs[i].vol = base + at + o; o += rp_pad64(h->vol_len);
        cs[i].params = base + at + o; o += rp_pad64(h->params_len);
        for (uint32_t k = 0; k < h->nin; k++) { cs[i].in[k] = base + at + o; o += rp_pad64(h->inlen[k]); }
        for (uint32_t k = 0; k < h->nout; k++) {
            if (h->outlen[k] > h->outalloc[k] || h->outcmp[k] > 3u) { fprintf(stderr, "replay: case %u malformed (output %u)\n", i, k); return 2; }
            cs[i].out[k] = base + at + o; o += rp_pad64(h->outlen[k]);
        }
        if (o != h->case_len) { fprintf(stderr, "replay: case %u malformed (parts %llu bytes, case_len %u)\n", i, (unsigned long long)o, h->case_len); return 2; }
        at += h->case_len;
    }
    if (at != flen) { fprintf(stderr, "replay: %llu bytes after the last case\n", (unsigned long long)(flen - at)); return 2; }
    printf("replay %s: %s, %zu bytes, %u cases\n", F->name, argv[1], flen, hd->ncases);

    struct rp_tally T[RP_MAXK];
    memset(T, 0, sizeof T);
    for (uint32_t i = 0; i < hd->ncases; i++) rp_exec_case(F, &cs[i], &T[cs[i].h->kernel], NULL);

    uint64_t tc = 0, tu = 0, td = 0, tn = 0, ts = 0, tr = 0, tb = 0;
    for (uint32_t k = 1; k <= F->nk; k++) {
        if (!T[k].cases) continue;
        printf("  %-26s cases %6llu  compared %10llu %-5s  different %llu  NaN-payload-only %llu  stray writes %llu  check refused %llu  wrong status %llu\n",
            F->kernels[k].name, (unsigned long long)T[k].cases, (unsigned long long)T[k].units, F->kernels[k].unit, (unsigned long long)T[k].diff,
            (unsigned long long)T[k].nanonly, (unsigned long long)T[k].stray, (unsigned long long)T[k].refused, (unsigned long long)T[k].badstatus);
        tc += T[k].cases; tu += T[k].units; td += T[k].diff; tn += T[k].nanonly; ts += T[k].stray; tr += T[k].refused; tb += T[k].badstatus;
    }
    printf("  %-26s cases %6llu  compared %10llu        different %llu  NaN-payload-only %llu  stray writes %llu  check refused %llu  wrong status %llu\n", "TOTAL",
        (unsigned long long)tc, (unsigned long long)tu, (unsigned long long)td, (unsigned long long)tn, (unsigned long long)ts, (unsigned long long)tr,
        (unsigned long long)tb);
    int seen = rp_control(F, cs, hd->ncases);
    int ok = td == 0 && ts == 0 && tr == 0 && tb == 0 && tc == hd->ncases && seen;
    puts(ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
#endif
