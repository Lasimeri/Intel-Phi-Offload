/* ftest.c: the C side of the flatten gate. Reads what Gate.java wrote (blocks/index.txt, blocks/volumes.txt, the .dpb blocks) and proves:
 *   1. dp_program_check ACCEPTS every block;
 *   2. dp_vol_derive gives, for every request volume and every domain, the volume the game's own sampler asked for (Gate.java wrote the Java derivation, checked against the game);
 *   3. dp_run: the stats of the Java liveness simulation, and over every request volume the root register of a run with the real allocator (liveness, aliases, in-place)
 *      equals the root of a reference run that gives every node a register of its own, with test kernels that mix every input;
 *   4. dp_program_check REJECTS every mutant: one field corrupted per mutant (all nodes, all domains, the head, spline, interval and host params);
 *   5. dp_run on synthetic programs built here, with the trivial kernels constant, add, copy and a slice broadcast, against hand computed results.
 * Usage: ftest <blocks dir>. Exit 0 only when nothing failed. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flatten.h"

#define MAXP 128
#define MAXQ 64

struct prog {
    char name[64];
    uint8_t *blk;
    uint64_t len;
    uint32_t nnodes, ndoms, nhost, peak_live, inplace, aliases, hosts, nvols;
    uint64_t peak_floats;
    struct dp_vol q[MAXQ];
};

static struct prog P[MAXP];
static int nP;
static long fails;

static void fail(const char *what, const char *name, long a, long b)
{
    fails++;
    if (fails < 40) printf("FAIL %s %s (%ld, %ld)\n", what, name, a, b);
}

static uint8_t *load(const char *path, uint64_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = aligned_alloc(64, ((size_t)n + 63) & ~(size_t)63);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); return 0; }
    fclose(f);
    *len = (uint64_t)n;
    return b;
}

static struct prog *find(const char *name)
{
    for (int i = 0; i < nP; i++)
        if (!strcmp(P[i].name, name)) return &P[i];
    return 0;
}

/* ------------------------------------------------------------------ test kernels: they mix every input */

static uint32_t arity(uint32_t op, const void *p)
{
    if (op == DP_OP_INTERVAL_SELECT) return ((const struct dp_p_interval *)p)->nsamp + 1;
    if (op == DP_OP_SPLINE) return ((const struct dp_p_spline *)p)->ncoord;
    switch (op) {
    case DP_OP_CONSTANT: case DP_OP_NOISE: case DP_OP_SHIFT_B: case DP_OP_END_ISLAND: case DP_OP_DISTANCE_TO_POINT:
    case DP_OP_GRADIENT_CLAMPED: case DP_OP_GRADIENT_REPEAT: case DP_OP_GRADIENT_MIRRORED: return 0;
    case DP_OP_NOISE_SHIFTED_XZ: case DP_OP_ADD: case DP_OP_SUB: case DP_OP_MUL: case DP_OP_DIV: case DP_OP_MIN: case DP_OP_MAX:
    case DP_OP_POW: case DP_OP_LERP_CONST_FIRST: case DP_OP_LERP_CONST_SECOND: case DP_OP_ROUND: return 2;
    case DP_OP_NOISE_SHIFTED_XYZ: case DP_OP_LERP: case DP_OP_RANGE_CHOICE: case DP_OP_INTERVAL_SINGLE: return 3;
    default: return 1;
    }
}

static void kgen(uint32_t op, const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    uint32_t k = arity(op, p);
    for (uint32_t i = 0; i < v->npad; i++) {
        float s = (float)op * 0.25f + (float)(i % 7) * 0.0625f;
        for (uint32_t j = 0; j < k; j++) s += in[j][i] * (float)(j + 1) * 0.5f;
        out[i] = s;
    }
}

static void kderived(uint32_t op, uint32_t kind, int32_t a, int32_t b, int32_t c, const struct dp_vol *v, const float *const *in, float *out)
{
    struct dp_vol iv;
    if (dp_vol_derive(kind, a, b, c, v, &iv)) { for (uint32_t i = 0; i < v->npad; i++) out[i] = -1.0f; return; }
    for (uint32_t i = 0; i < v->npad; i++) out[i] = in[0][i % iv.npad] * 0.5f + (float)op;
}

#define KDEF(N) __attribute__((unused)) static void kern##N(const struct dp_vol *v, const void *p, const float *const *in, float *out) { kgen(N, v, p, in, out); }
#define K10(B) KDEF(B##0) KDEF(B##1) KDEF(B##2) KDEF(B##3) KDEF(B##4) KDEF(B##5) KDEF(B##6) KDEF(B##7) KDEF(B##8) KDEF(B##9)
KDEF(0) KDEF(1) KDEF(2) KDEF(3) KDEF(4) KDEF(5) KDEF(6) KDEF(7) KDEF(8) KDEF(9)
K10(1) K10(2) K10(3) K10(4) K10(5)
KDEF(60) KDEF(61)
#define KS(N, OP, KIND, A, B, C) static void kern##N(const struct dp_vol *v, const void *p, const float *const *in, float *out) \
    { const struct dp_p_slice *s = p; (void)s; kderived(OP, KIND, A, B, C, v, in, out); }
KS(63, 63, DP_DOM_SLICE_X, s->x, 0, 0)
KS(64, 64, DP_DOM_SLICE_Y, 0, s->y, 0)
KS(65, 65, DP_DOM_SLICE_Z, 0, 0, s->z)
KS(66, 66, DP_DOM_SLICE_XZ, s->x, 0, s->z)
static void kern62(const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    const struct dp_p_interp *s = p;
    kderived(62, DP_DOM_INTERP, s->cell_xz, s->cell_y, 0, v, in, out);
}

static dp_kernel *table[DP_OP_COUNT];

static void fill_table(void)
{
#define T(N) table[N] = kern##N
    T(0); T(1); T(2); T(3); T(4); T(5); T(6); T(7); T(8); T(9); T(10); T(11);
    T(16); T(17); T(18); T(19); T(20); T(21); T(22); T(23); T(24); T(25); T(26); T(27);
    T(32); T(33); T(34); T(35); T(36); T(37); T(38); T(39); T(40); T(41);
    T(48); T(49); T(50); T(51); T(52); T(53); T(54); T(55); T(56); T(57); T(58); T(59); T(60); T(61); T(62); T(63); T(64); T(65); T(66);
#undef T
    table[DP_OP_HOST] = 0;
    table[DP_OP_CACHE] = 0;
    table[DP_OP_BLEND_DENSITY] = 0;
}

/* ------------------------------------------------------------------ reference run: a register for every node */

static int is_alias(uint32_t op) { return op == DP_OP_CACHE || op == DP_OP_BLEND_DENSITY || op == DP_OP_CONTEXT; }

/* returns the root register (malloc), npad floats; host registers filled by hostfill */
static void hostfill(float *r, uint32_t n, uint32_t slot)
{
    for (uint32_t i = 0; i < n; i++) r[i] = (float)(slot + 1) + (float)(i % 13) * 0.125f;
}

static float *reference(const uint8_t *blk, const struct dp_vol *vol, uint32_t *rootn)
{
    const struct dp_head *h = (const struct dp_head *)blk;
    const struct dp_node *nd = (const struct dp_node *)(blk + h->nodes_off);
    const struct dp_dom *dm = (const struct dp_dom *)(blk + h->doms_off);
    const uint8_t *pa = blk + h->params_off;
    struct dp_vol vols[DP_MAX_DOMS];
    vols[0] = *vol;
    dp_vol_fill(&vols[0]);
    for (uint32_t d = 1; d < h->ndoms; d++) dp_vol_derive(dm[d].kind, dm[d].a, dm[d].b, dm[d].c, &vols[dm[d].parent], &vols[d]);
    float **reg = calloc(h->nnodes, sizeof *reg);
    for (uint32_t n = 0; n < h->nnodes; n++) {
        const struct dp_node *x = &nd[n];
        uint32_t sz = vols[x->dom].npad;
        reg[n] = aligned_alloc(64, ((size_t)sz * 4 + 63) & ~(size_t)63);
        if (x->op == DP_OP_HOST) {
            hostfill(reg[n], sz, ((const struct dp_p_host *)(pa + x->params_off))->slot);
        } else if (is_alias(x->op)) {
            memcpy(reg[n], reg[x->in[0]], (size_t)sz * 4);
        } else {
            const float *in[DP_MAX_IN];
            for (uint32_t j = 0; j < x->nin; j++) in[j] = reg[x->in[j]];
            table[x->op](&vols[x->dom], pa + x->params_off, in, reg[n]);
        }
    }
    float *root = reg[h->root];
    *rootn = vols[0].npad;
    for (uint32_t n = 0; n < h->nnodes; n++)
        if (n != h->root) free(reg[n]);
    free(reg);
    return root;
}

/* ------------------------------------------------------------------ test 1 to 3 */

static long accepted, derive_cmp, run_cmp, run_diff, stats_cmp;

static void run_program(struct prog *p, int qi, uint32_t flags)
{
    const struct dp_head *h = (const struct dp_head *)p->blk;
    const struct dp_node *nd = (const struct dp_node *)(p->blk + h->nodes_off);
    const struct dp_dom *dm = (const struct dp_dom *)(p->blk + h->doms_off);
    const uint8_t *pa = p->blk + h->params_off;
    struct dp_vol rv = p->q[qi];
    dp_vol_fill(&rv);
    struct dp_vol vols[DP_MAX_DOMS];
    vols[0] = rv;
    for (uint32_t d = 1; d < h->ndoms; d++) dp_vol_derive(dm[d].kind, dm[d].a, dm[d].b, dm[d].c, &vols[dm[d].parent], &vols[d]);
    struct dp_run_stats st;
    int rc = dp_run(p->blk, p->len, &rv, table, 0, 0, 0, 0, flags, 0, &st);
    if (rc) { fail("dry run", p->name, rc, qi); return; }
    float *arena = aligned_alloc(64, ((size_t)st.arena_floats_hw * 4 + 64) & ~(size_t)63);
    float *hostr[DP_MAX_NODES];
    memset(hostr, 0, sizeof hostr);
    for (uint32_t n = 0; n < h->nnodes; n++)
        if (nd[n].op == DP_OP_HOST) {
            uint32_t slot = ((const struct dp_p_host *)(pa + nd[n].params_off))->slot;
            hostr[slot] = aligned_alloc(64, ((size_t)vols[nd[n].dom].npad * 4 + 63) & ~(size_t)63);
            hostfill(hostr[slot], vols[nd[n].dom].npad, slot);
        }
    float *root = 0;
    struct dp_run_stats st2;
    rc = dp_run(p->blk, p->len, &rv, table, arena, st.arena_floats_hw, hostr, h->nhost, flags, &root, &st2);
    if (rc || !root) {
        fail("run", p->name, rc, qi);
    } else {
        uint32_t rootn;
        float *ref = reference(p->blk, &rv, &rootn);
        long bad = 0;
        for (uint32_t i = 0; i < rootn; i++) {
            uint32_t a, b;
            memcpy(&a, &root[i], 4);
            memcpy(&b, &ref[i], 4);
            bad += a != b;
        }
        run_cmp += rootn;
        run_diff += bad;
        if (bad) fail("run root differs from reference", p->name, bad, qi);
        free(ref);
        if (st2.kernels != st.kernels || st2.arena_floats_hw != st.arena_floats_hw || st.kernels + st.aliases + st.hosts != st.nodes) fail("plan differs from run", p->name, st.kernels, st2.kernels);
    }
    if (qi == 0 && !(flags & DP_RUN_NOINPLACE)) {
        stats_cmp += 6;
        if (st.peak_live != p->peak_live) fail("peak_live", p->name, st.peak_live, p->peak_live);
        if (st.peak_floats != p->peak_floats) fail("peak_floats", p->name, (long)st.peak_floats, (long)p->peak_floats);
        if (st.inplace != p->inplace) fail("inplace", p->name, st.inplace, p->inplace);
        if (st.aliases != p->aliases) fail("aliases", p->name, st.aliases, p->aliases);
        if (st.hosts != p->hosts) fail("hosts", p->name, st.hosts, p->hosts);
        if (st.nodes != p->nnodes) fail("nodes", p->name, st.nodes, p->nnodes);
        if (st.arena_floats_hw >= 16) { /* one register too little must be refused */
            struct dp_run_stats st3;
            float *r3;
            int rc3 = dp_run(p->blk, p->len, &rv, table, arena, st.arena_floats_hw - 16, hostr, h->nhost, flags, &r3, &st3);
            stats_cmp++;
            if (rc3 != DP_E_ARENA) fail("arena one register short is not refused", p->name, rc3, 0);
        }
        printf("  %-32s run: nodes %u kernels %u aliases %u in-place %u hosts %u, peak live registers %u (%llu floats), arena %llu floats\n", p->name, st.nodes, st.kernels,
            st.aliases, st.inplace, st.hosts, st.peak_live, (unsigned long long)st.peak_floats, (unsigned long long)st.arena_floats_hw);
    }
    for (uint32_t i = 0; i < DP_MAX_NODES; i++) free(hostr[i]);
    free(arena);
}

/* ------------------------------------------------------------------ test 4: mutants */

static long mutants, rejected;

static uint8_t *scratch;

static void expect_reject(const struct prog *p, const char *what)
{
    mutants++;
    if (dp_program_check(scratch, p->len)) rejected++;
    else fail(what, p->name, 0, 0);
}

static void expect_reject_len(const struct prog *p, uint64_t len, const char *what)
{
    mutants++;
    if (dp_program_check(scratch, len)) rejected++;
    else fail(what, p->name, 0, 0);
}

static void restore(const struct prog *p) { memcpy(scratch, p->blk, p->len); }

static void mutate_program(const struct prog *p)
{
    const struct dp_head *h0 = (const struct dp_head *)p->blk;
    struct dp_head *h = (struct dp_head *)scratch;
    struct dp_node *nd = (struct dp_node *)(scratch + h0->nodes_off);
    struct dp_dom *dm = (struct dp_dom *)(scratch + h0->doms_off);
    uint8_t *pa = scratch + h0->params_off;
    const uint32_t nn = h0->nnodes, nd_ = h0->ndoms;
    restore(p);
#define M(stmt, what) do { stmt; expect_reject(p, what); restore(p); } while (0)
    M(h->magic ^= 1, "head magic");
    M(h->version++, "head version");
    M(h->nnodes = 0, "head nnodes 0");
    M(h->nnodes = DP_MAX_NODES + 1, "head nnodes max");
    M(h->nnodes = nn + 1, "head nnodes +1");
    M(h->ndoms = 0, "head ndoms 0");
    M(h->ndoms = DP_MAX_DOMS + 1, "head ndoms max");
    M(h->nodes_off += 1, "head nodes_off misaligned");
    M(h->nodes_off = 0, "head nodes_off 0");
    M(h->doms_off += 1, "head doms_off misaligned");
    M(h->doms_off += 64, "head doms_off overlaps");
    M(h->params_off += 1, "head params_off misaligned");
    M(h->params_off = h->total_bytes + 64, "head params_off beyond");
    M(h->params_bytes += 0x10000000u, "head params_bytes beyond");
    M(h->total_bytes += 64, "head total_bytes beyond len");
    M(h->total_bytes -= 1, "head total_bytes misaligned");
    M(h->root = nn > 1 ? nn - 2 : nn, "head root not last");
    M(h->nhost += 1, "head nhost +1");
    M(h->nnoise = 70000, "head nnoise");
    expect_reject_len(p, 32, "len below the head");
    expect_reject_len(p, p->len - 64, "len below total_bytes");
    for (uint32_t d = 0; d < nd_; d++) {
        if (d == 0) M(dm[0].kind = 1, "dom 0 kind");
        else {
            M(dm[d].parent = d, "dom parent self");
            M(dm[d].kind = 99, "dom kind");
            if (dm[d].kind == DP_DOM_SLICE_X || dm[d].kind == DP_DOM_SLICE_XZ || dm[d].kind == DP_DOM_INTERP) M(dm[d].a += 1, "dom a consistency");
            if (dm[d].kind == DP_DOM_SLICE_Y || dm[d].kind == DP_DOM_INTERP) M(dm[d].b += 1, "dom b consistency");
            if (dm[d].kind == DP_DOM_SLICE_Z || dm[d].kind == DP_DOM_SLICE_XZ) M(dm[d].c += 1, "dom c consistency");
            M(dm[d].kind = DP_DOM_ROOT, "dom kind root");
        }
    }
    for (uint32_t n = 0; n < nn; n++) {
        const uint32_t op = nd[n].op;
        M(nd[n].op = 1000, "node op");
        M(nd[n].params_off += 1, "node params_off");
        M(nd[n].params_len = 0x7FFFFFF0u, "node params_len");
        M(nd[n].dom = nd_, "node dom");
        M(nd[n].flags ^= DP_NF_ALIAS, "node alias flag");
        M(nd[n].flags |= 4, "node unknown flag");
        M(nd[n].pad = 1, "node pad");
        M(nd[n].nin = 9, "node nin 9");
        if (nd[n].nin > 0) {
            M(nd[n].in[0] = n, "node input self");
            M(nd[n].in[0] = nn, "node input beyond");
            M(nd[n].in[nd[n].nin - 1] = 0xFFFFFFFFu, "node input huge");
        }
        if (nd[n].nin < DP_MAX_IN) M(nd[n].in[DP_MAX_IN - 1] = 1, "node unused input slot");
        if (op == DP_OP_INTERVAL_SELECT) {
            struct dp_p_interval *q = (struct dp_p_interval *)(pa + nd[n].params_off);
            M(q->nsamp = 1, "interval nsamp 1");
            M(q->nsamp = 8, "interval nsamp 8");
            M(q->nthr += 1, "interval nthr mismatch");
            M(q->nsamp += 1, "interval nsamp mismatch");
        }
        if (op == DP_OP_HOST) {
            struct dp_p_host *q = (struct dp_p_host *)(pa + nd[n].params_off);
            M(q->slot = h0->nhost, "host slot out of range");
            M(q->name_len = 0xFFFFFF, "host name_len");
            if (h0->nhost > 1) M(q->slot = q->slot == 0 ? 1 : 0, "host slot duplicate");
        }
        if (op == DP_OP_NOISE || op == DP_OP_SHIFT_B || op == DP_OP_NOISE_SHIFTED_XZ || op == DP_OP_END_ISLAND || op == DP_OP_NOISE_SHIFTED_XYZ) {
            struct dp_p_noise *q = (struct dp_p_noise *)(pa + nd[n].params_off);
            M(q->magic ^= 1, "noise magic");
        }
        if (op == DP_OP_GRADIENT_CLAMPED || op == DP_OP_GRADIENT_REPEAT || op == DP_OP_GRADIENT_MIRRORED) {
            struct dp_p_grad *q = (struct dp_p_grad *)(pa + nd[n].params_off);
            M(q->axis = 3, "gradient axis");
            M(q->mode += 1, "gradient mode");
        }
        if (op == DP_OP_SLICE_Y) {
            struct dp_p_slice *q = (struct dp_p_slice *)(pa + nd[n].params_off);
            M(q->y += 1, "slice y params");
            M(q->mode += 1, "slice mode");
        }
        if (op == DP_OP_INTERPOLATED) {
            struct dp_p_interp *q = (struct dp_p_interp *)(pa + nd[n].params_off);
            M(q->cell_xz += 1, "interp cell params");
        }
        if (op == DP_OP_SPLINE) {
            struct dp_p_spline *q = (struct dp_p_spline *)(pa + nd[n].params_off);
            M(q->ncoord += 1, "spline ncoord");
            M(q->magic ^= 1, "spline magic");
            M(q->len += 64, "spline len");
        }
    }
#undef M
}

/* ------------------------------------------------------------------ test 5: synthetic programs */

struct bld {
    uint8_t *b;
    uint32_t nn, nd, nparam;
    struct dp_node *nodes;
    struct dp_dom *doms;
    uint8_t *params;
};

static void bld_init(struct bld *x, uint32_t maxnodes, uint32_t maxdoms, uint32_t maxparams)
{
    size_t total = 64 + 64 * (size_t)maxnodes + 64 * (size_t)maxdoms + maxparams;
    x->b = aligned_alloc(64, (total + 63) & ~(size_t)63);
    memset(x->b, 0, (total + 63) & ~(size_t)63);
    x->nodes = (struct dp_node *)(x->b + 64);
    x->doms = (struct dp_dom *)(x->b + 64 + 64 * (size_t)maxnodes);
    x->params = x->b + 64 + 64 * (size_t)maxnodes + 64 * (size_t)maxdoms;
    x->nn = 0;
    x->nd = 1;
    x->nparam = 0;
}

static uint32_t bld_node(struct bld *x, uint32_t op, uint32_t dom, uint32_t in_dom, uint32_t flags, uint32_t nin, const uint32_t *in, const void *params, uint32_t plen)
{
    struct dp_node *n = &x->nodes[x->nn];
    n->op = op; n->dom = dom; n->in_dom = in_dom; n->flags = flags; n->nin = nin;
    for (uint32_t j = 0; j < nin; j++) n->in[j] = in[j];
    if (plen) {
        n->params_off = x->nparam;
        n->params_len = plen;
        memcpy(x->params + x->nparam, params, plen);
        x->nparam += (plen + 63) & ~63u;
    }
    return x->nn++;
}

static void bld_finish(struct bld *x, uint32_t maxnodes, uint32_t maxdoms, uint32_t nhost, uint64_t *len)
{
    struct dp_head *h = (struct dp_head *)x->b;
    h->magic = DP_MAGIC; h->version = DP_VERSION; h->nnodes = x->nn; h->ndoms = x->nd;
    h->nodes_off = 64; h->doms_off = 64 + 64 * maxnodes; h->params_off = h->doms_off + 64 * maxdoms;
    h->params_bytes = x->nparam; h->total_bytes = h->params_off + x->nparam; h->root = x->nn - 1; h->nhost = nhost;
    *len = h->total_bytes;
}

static long syn_checks, syn_bad;

static void syn_expect(int cond, const char *what)
{
    syn_checks++;
    if (!cond) {
        syn_bad++;
        fail("synthetic", what, 0, 0);
    }
}

static void kconst(const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    (void)in;
    for (uint32_t i = 0; i < v->npad; i++) out[i] = ((const struct dp_p_f1 *)p)->c;
}
static void kadd(const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    (void)p;
    for (uint32_t i = 0; i < v->npad; i++) out[i] = in[0][i] + in[1][i];
}
static void kcopy(const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    (void)p;
    for (uint32_t i = 0; i < v->npad; i++) out[i] = in[0][i];
}
static void kslicey(const struct dp_vol *v, const void *p, const float *const *in, float *out)
{
    struct dp_vol iv;
    const struct dp_p_slice *s = p;
    if (dp_vol_derive(DP_DOM_SLICE_Y, 0, s->y, 0, v, &iv)) return;
    for (int z = 0; z < v->sz; z++)
        for (int x = 0; x < v->sx; x++)
            for (int y = 0; y < v->sy; y++) out[dp_index(v, x, y, z)] = in[0][dp_index(&iv, x, 0, z)];
}

static void synthetic(void)
{
    dp_kernel *k[DP_OP_COUNT];
    memset(k, 0, sizeof k);
    k[DP_OP_CONSTANT] = kconst;
    k[DP_OP_ADD] = kadd;
    k[DP_OP_ABS] = kcopy; /* copy */
    k[DP_OP_SLICE_Y] = kslicey;
    struct dp_vol v = {.sx = 4, .sy = 3, .sz = 2, .x0 = 10, .y0 = -3, .z0 = 7, .stepx = 1, .stepy = 1, .stepz = 1};
    /* program A: c2 = 2, c3 = 3, s = c2 + c3, cache(s), root = cache(s) + s, copy(root) */
    {
        struct bld x;
        uint64_t len;
        bld_init(&x, 8, 1, 512);
        struct dp_p_f1 two = {.c = 2.0f}, three = {.c = 3.0f};
        uint32_t i01[2] = {0, 1}, i2[1] = {2}, i34[2] = {3, 2}, i4[1] = {4};
        bld_node(&x, DP_OP_CONSTANT, 0, 0, 0, 0, 0, &two, sizeof two);
        bld_node(&x, DP_OP_CONSTANT, 0, 0, 0, 0, 0, &three, sizeof three);
        bld_node(&x, DP_OP_ADD, 0, 0, 0, 2, i01, 0, 0);
        bld_node(&x, DP_OP_CACHE, 0, 0, DP_NF_ALIAS, 1, i2, &(struct dp_p_i1){.a = 5}, sizeof(struct dp_p_i1));
        bld_node(&x, DP_OP_ADD, 0, 0, 0, 2, i34, 0, 0);
        bld_node(&x, DP_OP_ABS, 0, 0, 0, 1, i4, 0, 0);
        bld_finish(&x, 8, 1, 0, &len);
        syn_expect(dp_program_check(x.b, len) == 0, "program A accepted");
        struct dp_run_stats st;
        syn_expect(dp_run(x.b, len, &v, k, 0, 0, 0, 0, DP_RUN_CHECK, 0, &st) == 0, "A plan");
        float *arena = aligned_alloc(64, 64 * 4 * 8);
        float *root = 0;
        int rc = dp_run(x.b, len, &v, k, arena, 64 * 8, 0, 0, DP_RUN_CHECK, &root, &st);
        syn_expect(rc == 0 && root != 0, "A run");
        long ok = 1;
        for (uint32_t i = 0; root && i < 32; i++) ok &= root[i] == 10.0f;
        syn_expect(ok, "A root is 10.0 in all 32 lanes");
        syn_expect(st.kernels == 5 && st.aliases == 1 && st.hosts == 0 && st.inplace == 2 && st.peak_live == 2 && st.arena_floats_hw == 64, "A kernels 5, aliases 1, in-place 2, peak live 2, arena 64");
        printf("  synthetic A: const 2 + const 3 -> cache -> add -> copy: root 10.0 in all 32 lanes; kernels %u aliases %u in-place %u peak live %u arena %llu floats\n", st.kernels, st.aliases,
            st.inplace, st.peak_live, (unsigned long long)st.arena_floats_hw);
        syn_expect(dp_run(x.b, len, &v, k, arena, 1, 0, 0, 0, &root, &st) == DP_E_ARENA, "A arena too small refused");
        struct dp_vol bad = v;
        bad.sx = 0;
        syn_expect(dp_run(x.b, len, &bad, k, arena, 64 * 8, 0, 0, 0, &root, &st) == DP_E_VOL, "bad volume refused");
        k[DP_OP_ADD] = 0;
        syn_expect(dp_run(x.b, len, &v, k, arena, 64 * 8, 0, 0, 0, &root, &st) == DP_E_KERNEL, "missing kernel refused");
        k[DP_OP_ADD] = kadd;
        free(arena);
        free(x.b);
    }
    /* program B: host register in a slice domain, broadcast along y */
    {
        struct bld x;
        uint64_t len;
        bld_init(&x, 4, 2, 512);
        x.doms[1].parent = 0; x.doms[1].kind = DP_DOM_SLICE_Y; x.doms[1].b = 5;
        x.nd = 2;
        struct dp_p_host hp = {.reason = DP_HOST_CONTEXT, .slot = 0, .name_len = 0};
        struct dp_p_slice sp = {.mode = 1, .y = 5};
        uint32_t i0[1] = {0};
        bld_node(&x, DP_OP_HOST, 1, 1, 0, 0, 0, &hp, sizeof hp);
        bld_node(&x, DP_OP_SLICE_Y, 0, 1, 0, 1, i0, &sp, sizeof sp);
        bld_finish(&x, 4, 2, 1, &len);
        syn_expect(dp_program_check(x.b, len) == 0, "program B accepted");
        float host[16];
        for (int i = 0; i < 16; i++) host[i] = (float)(i + 1);
        float *hostp[1] = {host};
        float *arena = aligned_alloc(64, 64 * 4 * 4);
        float *root = 0;
        struct dp_run_stats st;
        int rc = dp_run(x.b, len, &v, k, arena, 64 * 4, hostp, 1, DP_RUN_CHECK, &root, &st);
        syn_expect(rc == 0 && root != 0, "B run");
        long ok = 1;
        for (int z = 0; root && z < v.sz; z++)
            for (int xx = 0; xx < v.sx; xx++)
                for (int y = 0; y < v.sy; y++) ok &= root[y + (xx + z * v.sx) * v.sy] == host[xx + z * v.sx];
        syn_expect(ok, "B root broadcasts the host register along y");
        syn_expect(st.hosts == 1 && st.kernels == 1, "B hosts 1 kernels 1");
        syn_expect(dp_run(x.b, len, &v, k, arena, 64 * 4, 0, 0, 0, &root, &st) == DP_E_HOST, "B missing host register refused");
        printf("  synthetic B: host register on a one-row slice domain, broadcast along y: %d lanes checked\n", v.sx * v.sy * v.sz);
        free(arena);
        free(x.b);
    }
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: ftest <blocks dir>\n"); return 2; }
    char path[512];
    snprintf(path, sizeof path, "%s/index.txt", argv[1]);
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "cannot read %s\n", path); return 2; }
    fill_table();
    char line[1024], tag[8], name[64], file[128];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == 'P') {
            struct prog *p = &P[nP];
            unsigned long long pf;
            if (sscanf(line, "%7s %63s %127s %u %u %u %u %llu %u %u %u %u", tag, p->name, file, &p->nnodes, &p->ndoms, &p->nhost, &p->peak_live, &pf, &p->inplace,
                    &p->aliases, &p->hosts, &p->nvols) != 12) { fprintf(stderr, "bad P line\n"); return 2; }
            p->peak_floats = pf;
            snprintf(path, sizeof path, "%s/%s", argv[1], file);
            p->blk = load(path, &p->len);
            if (!p->blk) { fprintf(stderr, "cannot read %s\n", path); return 2; }
            nP++;
        } else if (line[0] == 'Q') {
            int i;
            struct dp_vol v;
            memset(&v, 0, sizeof v);
            if (sscanf(line, "%7s %63s %d %d %d %d %d %d %d %d %d %d", tag, name, &i, &v.sx, &v.sy, &v.sz, &v.x0, &v.y0, &v.z0, &v.stepx, &v.stepy, &v.stepz) != 12) return 2;
            struct prog *p = find(name);
            if (!p || i < 0 || i >= MAXQ) return 2;
            p->q[i] = v;
        }
    }
    fclose(f);
    printf("ftest: %d programs read\n", nP);
    /* 1 */
    for (int i = 0; i < nP; i++) {
        if (dp_program_check(P[i].blk, P[i].len) == 0) accepted++;
        else fail("block rejected", P[i].name, 0, 0);
    }
    printf("T1 dp_program_check accepts %ld of %d blocks\n", accepted, nP);
    /* 2 */
    snprintf(path, sizeof path, "%s/volumes.txt", argv[1]);
    f = fopen(path, "r");
    if (!f) return 2;
    long dbad = 0;
    while (fgets(line, sizeof line, f)) {
        int qi, d, e[9];
        if (sscanf(line, "%7s %63s %d %d %d %d %d %d %d %d %d %d %d", tag, name, &qi, &d, &e[0], &e[1], &e[2], &e[3], &e[4], &e[5], &e[6], &e[7], &e[8]) != 13) return 2;
        struct prog *p = find(name);
        if (!p) return 2;
        const struct dp_head *h = (const struct dp_head *)p->blk;
        const struct dp_dom *dm = (const struct dp_dom *)(p->blk + h->doms_off);
        struct dp_vol vols[DP_MAX_DOMS];
        vols[0] = p->q[qi];
        int rc = dp_vol_fill(&vols[0]);
        for (int k = 1; k <= d && !rc; k++) rc = dp_vol_derive(dm[k].kind, dm[k].a, dm[k].b, dm[k].c, &vols[dm[k].parent], &vols[k]);
        derive_cmp++;
        const struct dp_vol *g = &vols[d];
        if (rc || g->sx != e[0] || g->sy != e[1] || g->sz != e[2] || g->x0 != e[3] || g->y0 != e[4] || g->z0 != e[5] || g->stepx != e[6] || g->stepy != e[7] || g->stepz != e[8]) {
            dbad++;
            fail("domain volume", name, qi, d);
        }
    }
    fclose(f);
    printf("T2 dp_vol_derive: %ld domain volumes compared with the game's own requests, %ld different\n", derive_cmp, dbad);
    /* 3 */
    for (int i = 0; i < nP; i++) {
        for (uint32_t q = 0; q < P[i].nvols; q++) run_program(&P[i], (int)q, 0);
        run_program(&P[i], 0, DP_RUN_NOINPLACE);
    }
    printf("T3 dp_run: %ld floats of root registers compared with the reference (a register for every node), %ld different; %ld liveness numbers compared with the Java simulation\n", run_cmp,
        run_diff, stats_cmp);
    /* 4 */
    scratch = aligned_alloc(64, 1 << 22);
    for (int i = 0; i < nP; i++) {
        if (P[i].len > (1 << 22)) { fail("scratch too small", P[i].name, 0, 0); continue; }
        mutate_program(&P[i]);
    }
    printf("T4 dp_program_check: %ld corrupted blocks, one field each, %ld rejected, %ld accepted\n", mutants, rejected, mutants - rejected);
    /* 5 */
    synthetic();
    printf("T5 synthetic programs: %ld checks, %ld failed\n", syn_checks, syn_bad);
    printf("ftest: %s (%ld failures)\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}
