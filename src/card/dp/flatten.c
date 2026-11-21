/* flatten.c: the checker and the interpreter of the density program (flatten.h). Integer code only:
 * no float arithmetic, no libc, no heap, no global; every array lives on the caller's stack or in
 * the caller's arena. One source for the host (gates) and the card (assembly proof).
 *
 * dp_program_check proves a block before any thread follows it: every offset a multiple of 64 and
 * inside the block, every record of the three tables inside its table, every input an earlier node
 * of the node's input domain, every domain derived from an earlier one, every params block long
 * enough for its opcode and, where the layout holds offsets (interval, spline), every offset inside
 * the params. dp_run then plans the registers (liveness: a register is freed after its last use,
 * aliases share, a dying input's register is reused in place) and calls one kernel per node. */
#include "flatten.h"

#define NO_REG 0xFFFFFFFFu

/* ------------------------------------------------------------------------------------------ ops */

/* arity and least params length of an opcode; 0 when the opcode does not exist */
static int op_info(uint32_t op, uint32_t *mn, uint32_t *mx, uint32_t *plen)
{
    uint32_t a = 0, b = 0, p = 0;
    switch (op) {
    case DP_OP_HOST: p = 16; break;
    case DP_OP_CACHE: a = b = 1; p = 16; break;
    case DP_OP_CONSTANT: p = 16; break;
    case DP_OP_NOISE: case DP_OP_SHIFT_B: case DP_OP_END_ISLAND: p = 64; break;
    case DP_OP_NOISE_SHIFTED_XZ: a = b = 2; p = 64; break;
    case DP_OP_NOISE_SHIFTED_XYZ: a = b = 3; p = 64; break;
    case DP_OP_DISTANCE_TO_POINT: p = 16; break;
    case DP_OP_GRADIENT_CLAMPED: case DP_OP_GRADIENT_REPEAT: case DP_OP_GRADIENT_MIRRORED: p = 32; break;
    case DP_OP_ADD: case DP_OP_SUB: case DP_OP_MUL: case DP_OP_DIV: a = b = 2; break;
    case DP_OP_MIN: case DP_OP_MAX: a = b = 2; p = 16; break;
    case DP_OP_CONST_ADD: case DP_OP_CONST_SUB: case DP_OP_CONST_MUL: case DP_OP_CONST_DIV:
    case DP_OP_CONST_MIN: case DP_OP_CONST_MAX: a = b = 1; p = 16; break;
    case DP_OP_ABS: case DP_OP_SQUARE: case DP_OP_CUBE: case DP_OP_SQRT: case DP_OP_NEGATE:
    case DP_OP_RECIPROCAL: case DP_OP_SQUEEZE: case DP_OP_LOG: case DP_OP_SIGN: a = b = 1; break;
    case DP_OP_LEAKY_RELU: case DP_OP_CLAMP: a = b = 1; p = 16; break;
    case DP_OP_LERP: a = b = 3; break;
    case DP_OP_LERP_CONST_FIRST: case DP_OP_LERP_CONST_SECOND: a = b = 2; p = 16; break;
    case DP_OP_POW: a = b = 2; break;
    case DP_OP_POW_CONST_BASE: case DP_OP_POW_CONST_EXP: a = b = 1; p = 16; break;
    case DP_OP_RANGE_CHOICE: a = b = 3; p = 16; break;
    case DP_OP_RANGE_CHOICE_CONST: a = b = 1; p = 16; break;
    case DP_OP_ROUND: a = b = 2; p = 16; break;
    case DP_OP_ROUND_INT_MULTIPLE: a = b = 1; p = 16; break;
    case DP_OP_INTERVAL_SELECT: a = 3; b = DP_MAX_IN; p = 16; break;
    case DP_OP_INTERVAL_SINGLE: a = b = 3; p = 16; break;
    case DP_OP_SPLINE: a = 1; b = DP_MAX_IN; p = 64; break;
    case DP_OP_INTERPOLATED: case DP_OP_SLICE_X: case DP_OP_SLICE_Y: case DP_OP_SLICE_Z: case DP_OP_SLICE_XZ: a = b = 1; p = 16; break;
    case DP_OP_BLEND_DENSITY: case DP_OP_CONTEXT: a = b = 1; break;
    default: return 0;
    }
    *mn = a;
    *mx = b;
    *plen = p;
    return 1;
}

static int op_is_alias(uint32_t op) { return op == DP_OP_CACHE || op == DP_OP_BLEND_DENSITY || op == DP_OP_CONTEXT; }

/* the domain kind a deriving op needs for its inputs, or DP_DOM_ROOT (0) for an op that does not derive */
static uint32_t op_dom_kind(uint32_t op)
{
    switch (op) {
    case DP_OP_SLICE_X: return DP_DOM_SLICE_X;
    case DP_OP_SLICE_Y: return DP_DOM_SLICE_Y;
    case DP_OP_SLICE_Z: return DP_DOM_SLICE_Z;
    case DP_OP_SLICE_XZ: return DP_DOM_SLICE_XZ;
    case DP_OP_INTERPOLATED: return DP_DOM_INTERP;
    default: return DP_DOM_ROOT;
    }
}

/* a kernel of these ops works lane by lane and may write over an input it is the last user of */
static int op_inplace_ok(uint32_t op) { return op >= DP_OP_ADD && op <= DP_OP_INTERVAL_SINGLE; }

/* ------------------------------------------------------------------------------------- volumes */

int dp_vol_fill(struct dp_vol *v)
{
    if (v->sx <= 0 || v->sy <= 0 || v->sz <= 0 || v->stepx <= 0 || v->stepy <= 0 || v->stepz <= 0) return -1;
    uint64_t n = (uint64_t)(uint32_t)v->sx * (uint64_t)(uint32_t)v->sy;
    if (n > DP_MAX_FLOATS) return -1;
    n *= (uint64_t)(uint32_t)v->sz;
    if (n > DP_MAX_FLOATS) return -1;
    v->n = (uint32_t)n;
    v->npad = (uint32_t)((n + 15u) & ~(uint64_t)15u);
    for (int i = 0; i < 5; i++) v->pad[i] = 0;
    return 0;
}

static int64_t fdiv(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

static int64_t fmodp(int64_t a, int64_t b) { return a - fdiv(a, b) * b; }

static void vcopy(struct dp_vol *o, const struct dp_vol *p)
{
    o->sx = p->sx; o->sy = p->sy; o->sz = p->sz;
    o->x0 = p->x0; o->y0 = p->y0; o->z0 = p->z0;
    o->stepx = p->stepx; o->stepy = p->stepy; o->stepz = p->stepz;
    o->n = p->n; o->npad = p->npad;
    for (int i = 0; i < 5; i++) o->pad[i] = p->pad[i];
}

static int fits32(int64_t v) { return v >= -2147483647 - 1 && v <= 2147483647; }

int dp_vol_derive(uint32_t kind, int32_t a, int32_t b, int32_t c, const struct dp_vol *p, struct dp_vol *o)
{
    switch (kind) {
    case DP_DOM_SLICE_X:
        if (p->sx == 1 && p->x0 == a) { vcopy(o, p); return 0; }
        vcopy(o, p); o->sx = 1; o->x0 = a;
        return dp_vol_fill(o);
    case DP_DOM_SLICE_Y:
        if (p->sy == 1 && p->y0 == b) { vcopy(o, p); return 0; }
        vcopy(o, p); o->sy = 1; o->y0 = b;
        return dp_vol_fill(o);
    case DP_DOM_SLICE_Z:
        if (p->sz == 1 && p->z0 == c) { vcopy(o, p); return 0; }
        vcopy(o, p); o->sz = 1; o->z0 = c;
        return dp_vol_fill(o);
    case DP_DOM_SLICE_XZ:
        if (p->sx == 1 && p->sz == 1 && p->x0 == a && p->z0 == c) { vcopy(o, p); return 0; }
        vcopy(o, p); o->sx = 1; o->sz = 1; o->x0 = a; o->z0 = c;
        return dp_vol_fill(o);
    case DP_DOM_INTERP: {
        const int64_t cxz = a, cy = b;
        if (cxz <= 0 || cy <= 0) return -1;
        if ((p->stepx == cxz || p->sx == 1) && (p->stepy == cy || p->sy == 1) && (p->stepz == cxz || p->sz == 1) &&
            fmodp(p->x0, cxz) == 0 && fmodp(p->y0, cy) == 0 && fmodp(p->z0, cxz) == 0) {
            vcopy(o, p);
            return 0;
        }
        /* a volume with steps other than one is sampled on the block lattice that spans it */
        int64_t sx = p->sx, sy = p->sy, sz = p->sz;
        if (!(p->stepx == 1 && p->stepy == 1 && p->stepz == 1)) {
            sx *= p->stepx; sy *= p->stepy; sz *= p->stepz;
        }
        const int64_t maxx = (int64_t)p->x0 + sx - 1, maxy = (int64_t)p->y0 + sy - 1, maxz = (int64_t)p->z0 + sz - 1;
        const int64_t cminx = fdiv(p->x0, cxz), cminy = fdiv(p->y0, cy), cminz = fdiv(p->z0, cxz);
        int64_t nx = fdiv(maxx, cxz) - cminx + 1, ny = fdiv(maxy, cy) - cminy + 1, nz = fdiv(maxz, cxz) - cminz + 1;
        if (fmodp(maxx, cxz) != 0) nx++;
        if (fmodp(maxy, cy) != 0) ny++;
        if (fmodp(maxz, cxz) != 0) nz++;
        if (nx > DP_MAX_FLOATS || ny > DP_MAX_FLOATS || nz > DP_MAX_FLOATS) return -1;
        const int64_t ox = cminx * cxz, oy = cminy * cy, oz = cminz * cxz;
        if (!fits32(ox) || !fits32(oy) || !fits32(oz)) return -1;
        o->sx = (int32_t)nx; o->sy = (int32_t)ny; o->sz = (int32_t)nz;
        o->x0 = (int32_t)ox; o->y0 = (int32_t)oy; o->z0 = (int32_t)oz;
        o->stepx = (int32_t)cxz; o->stepy = (int32_t)cy; o->stepz = (int32_t)cxz;
        return dp_vol_fill(o);
    }
    default:
        return -1;
    }
}

/* ------------------------------------------------------------------------------------- the check */

static int check_core(const void *blk, uint64_t len, dp_check *const *checks)
{
    const uint8_t *b = (const uint8_t *)blk;
    if (!b || ((uintptr_t)b & 63) || len < sizeof(struct dp_head)) return -1;
    const struct dp_head *h = (const struct dp_head *)b;
    if (h->magic != DP_MAGIC || h->version != DP_VERSION) return -1;
    const uint64_t total = h->total_bytes;
    if (total > len || (total & 63) || total < sizeof *h) return -1;
    if (h->nnodes < 1 || h->nnodes > DP_MAX_NODES || h->ndoms < 1 || h->ndoms > DP_MAX_DOMS) return -1;
    if ((h->nodes_off | h->doms_off | h->params_off) & 63) return -1;
    if (h->nodes_off < sizeof *h) return -1;
    if ((uint64_t)h->nodes_off + (uint64_t)h->nnodes * sizeof(struct dp_node) > h->doms_off) return -1;
    if ((uint64_t)h->doms_off + (uint64_t)h->ndoms * sizeof(struct dp_dom) > h->params_off) return -1;
    if ((uint64_t)h->params_off + (uint64_t)h->params_bytes > total) return -1;
    if (h->root != h->nnodes - 1 || h->nhost > h->nnodes || h->nnoise > 65536) return -1;
    const struct dp_node *nd = (const struct dp_node *)(b + h->nodes_off);
    const struct dp_dom *dm = (const struct dp_dom *)(b + h->doms_off);
    const uint8_t *pa = b + h->params_off;

    if (dm[0].kind != DP_DOM_ROOT || dm[0].parent != 0) return -1;
    for (uint32_t d = 1; d < h->ndoms; d++) {
        if (dm[d].kind < DP_DOM_SLICE_X || dm[d].kind >= DP_DOM_KINDS || dm[d].parent >= d) return -1;
        if (dm[d].kind == DP_DOM_INTERP && (dm[d].a < 1 || dm[d].b < 1 || dm[d].a > 65536 || dm[d].b > 65536)) return -1;
    }

    uint8_t seen[DP_MAX_NODES / 8];
    for (uint32_t i = 0; i < sizeof seen; i++) seen[i] = 0;
    uint32_t hosts = 0;
    for (uint32_t i = 0; i < h->nnodes; i++) {
        const struct dp_node *n = &nd[i];
        uint32_t mn, mx, plen;
        if (!op_info(n->op, &mn, &mx, &plen)) return -1;
        if (n->nin < mn || n->nin > mx || n->nin > DP_MAX_IN) return -1;
        if (n->flags & ~(DP_NF_CONTEXT | DP_NF_ALIAS)) return -1;
        if (((n->flags & DP_NF_ALIAS) != 0) != (op_is_alias(n->op) != 0)) return -1;
        if (n->pad != 0) return -1;
        if (n->dom >= h->ndoms || n->in_dom >= h->ndoms) return -1;
        for (uint32_t j = 0; j < DP_MAX_IN; j++) {
            if (j >= n->nin) {
                if (n->in[j] != 0) return -1;
            } else {
                if (n->in[j] >= i) return -1;
                if (nd[n->in[j]].dom != n->in_dom) return -1;
            }
        }
        const uint32_t dk = op_dom_kind(n->op);
        if (dk == DP_DOM_ROOT) {
            if (n->in_dom != n->dom) return -1;
        } else {
            const struct dp_dom *d = &dm[n->in_dom];
            if (n->in_dom == n->dom || d->parent != n->dom || d->kind != dk) return -1;
        }
        if (n->params_len == 0) {
            if (n->params_off != 0 || plen != 0) return -1;
            continue;
        }
        if ((n->params_off & 63) || (uint64_t)n->params_off + n->params_len > h->params_bytes || n->params_len < plen) return -1;
        const uint8_t *pr = pa + n->params_off;
        switch (n->op) {
        case DP_OP_HOST: {
            const struct dp_p_host *p = (const struct dp_p_host *)pr;
            if (p->slot >= h->nhost || (uint64_t)sizeof *p + p->name_len > n->params_len) return -1;
            if (seen[p->slot >> 3] & (1u << (p->slot & 7))) return -1;
            seen[p->slot >> 3] |= (uint8_t)(1u << (p->slot & 7));
            hosts++;
            break;
        }
        case DP_OP_NOISE: case DP_OP_NOISE_SHIFTED_XZ: case DP_OP_NOISE_SHIFTED_XYZ: case DP_OP_SHIFT_B: case DP_OP_END_ISLAND:
            if (((const struct dp_p_noise *)pr)->magic != 0x53504E44u) return -1; /* DP_NOISE_MAGIC: the whole block is dp_noise_check's */
            break;
        case DP_OP_GRADIENT_CLAMPED: case DP_OP_GRADIENT_REPEAT: case DP_OP_GRADIENT_MIRRORED: {
            const struct dp_p_grad *p = (const struct dp_p_grad *)pr;
            if (p->axis < 0 || p->axis > 2 || (uint32_t)p->mode != n->op - DP_OP_GRADIENT_CLAMPED) return -1;
            break;
        }
        case DP_OP_INTERVAL_SELECT: {
            const struct dp_p_interval *p = (const struct dp_p_interval *)pr;
            if (p->nsamp < 2 || p->nsamp > DP_MAX_IN - 1 || p->nthr + 1 != p->nsamp || n->nin != p->nsamp + 1) return -1;
            break;
        }
        case DP_OP_SPLINE: {
            const struct dp_p_spline *p = (const struct dp_p_spline *)pr;
            if (p->magic != 0x314C5053u || p->len != n->params_len || p->ncoord != n->nin) return -1; /* DP_SPLINE_MAGIC: the rest is dp_spline_eval_check's */
            break;
        }
        case DP_OP_INTERPOLATED: {
            const struct dp_p_interp *p = (const struct dp_p_interp *)pr;
            if (p->cell_xz != dm[n->in_dom].a || p->cell_y != dm[n->in_dom].b) return -1;
            break;
        }
        case DP_OP_SLICE_X:
            if (((const struct dp_p_slice *)pr)->mode != 0 || ((const struct dp_p_slice *)pr)->x != dm[n->in_dom].a) return -1;
            break;
        case DP_OP_SLICE_Y:
            if (((const struct dp_p_slice *)pr)->mode != 1 || ((const struct dp_p_slice *)pr)->y != dm[n->in_dom].b) return -1;
            break;
        case DP_OP_SLICE_Z:
            if (((const struct dp_p_slice *)pr)->mode != 2 || ((const struct dp_p_slice *)pr)->z != dm[n->in_dom].c) return -1;
            break;
        case DP_OP_SLICE_XZ:
            if (((const struct dp_p_slice *)pr)->mode != 3 || ((const struct dp_p_slice *)pr)->x != dm[n->in_dom].a || ((const struct dp_p_slice *)pr)->z != dm[n->in_dom].c) return -1;
            break;
        default:
            break;
        }
        if (checks && checks[n->op] && checks[n->op](pr, n->params_len)) return -1;
    }
    /* a HOST node must carry params (its slot): a host node with none was skipped above only if plen were 0 */
    if (hosts != h->nhost) return -1;
    if (nd[h->root].dom != 0) return -1;
    return 0;
}

int dp_program_check(const void *blk, uint64_t len) { return check_core(blk, len, 0); }
int dp_program_check_kernels(const void *blk, uint64_t len, dp_check *const *checks) { return check_core(blk, len, checks); }

/* ----------------------------------------------------------------------------------- the runner */

#define NFREE 64u

struct alloc {
    uint32_t off[NFREE], len[NFREE];
    uint32_t n, top, hw;
};

static uint32_t al_get(struct alloc *a, uint32_t len)
{
    uint32_t best = NFREE, i;
    for (i = 0; i < a->n; i++)
        if (a->len[i] >= len && (best == NFREE || a->len[i] < a->len[best])) best = i;
    uint32_t off;
    if (best != NFREE) {
        off = a->off[best];
        a->off[best] += len;
        a->len[best] -= len;
        if (a->len[best] == 0) {
            for (i = best; i + 1 < a->n; i++) { a->off[i] = a->off[i + 1]; a->len[i] = a->len[i + 1]; }
            a->n--;
        }
        return off;
    }
    off = a->top;
    a->top += len;
    if (a->top > a->hw) a->hw = a->top;
    return off;
}

static void al_put(struct alloc *a, uint32_t off, uint32_t len)
{
    uint32_t i = 0;
    while (i < a->n && a->off[i] < off) i++;
    if (i > 0 && a->off[i - 1] + a->len[i - 1] == off) { /* joins the range before */
        a->len[i - 1] += len;
        i--;
    } else if (a->n < NFREE) { /* a new range; a full table drops the range (the arena shrinks only by what is lost) */
        for (uint32_t k = a->n; k > i; k--) { a->off[k] = a->off[k - 1]; a->len[k] = a->len[k - 1]; }
        a->off[i] = off;
        a->len[i] = len;
        a->n++;
    } else {
        return;
    }
    if (i + 1 < a->n && a->off[i] + a->len[i] == a->off[i + 1]) { /* joins the range after */
        a->len[i] += a->len[i + 1];
        for (uint32_t k = i + 1; k + 1 < a->n; k++) { a->off[k] = a->off[k + 1]; a->len[k] = a->len[k + 1]; }
        a->n--;
    }
    if (a->off[i] + a->len[i] == a->top) { /* the last range touches the top: give it back */
        a->top = a->off[i];
        for (uint32_t k = i; k + 1 < a->n; k++) { a->off[k] = a->off[k + 1]; a->len[k] = a->len[k + 1]; }
        a->n--;
    }
}

int dp_run(const void *blk, uint64_t len, const struct dp_vol *vol, dp_kernel *const *kernels, float *arena, uint64_t arena_floats,
    float *const *host_regs, uint32_t nhost_regs, uint32_t flags, float **root_out, struct dp_run_stats *st)
{
    if (!blk || !vol || !st) return DP_E_ARG;
    st->nodes = st->kernels = st->aliases = st->hosts = st->inplace = st->peak_live = 0;
    st->peak_floats = st->arena_floats_hw = 0;
    if ((flags & DP_RUN_CHECK) && dp_program_check(blk, len)) return DP_E_CHECK;
    const uint8_t *b = (const uint8_t *)blk;
    const struct dp_head *h = (const struct dp_head *)b;
    if (h->magic != DP_MAGIC || h->nnodes > DP_MAX_NODES || h->ndoms > DP_MAX_DOMS || h->nnodes == 0 || h->ndoms == 0) return DP_E_CHECK;
    const struct dp_node *nd = (const struct dp_node *)(b + h->nodes_off);
    const struct dp_dom *dm = (const struct dp_dom *)(b + h->doms_off);
    const uint8_t *pa = b + h->params_off;
    const uint32_t nn = h->nnodes;

    struct dp_vol vols[DP_MAX_DOMS];
    vcopy(&vols[0], vol);
    if (dp_vol_fill(&vols[0])) return DP_E_VOL;
    for (uint32_t d = 1; d < h->ndoms; d++)
        if (dp_vol_derive(dm[d].kind, dm[d].a, dm[d].b, dm[d].c, &vols[dm[d].parent], &vols[d])) return DP_E_VOL;

    uint32_t lu[DP_MAX_NODES], rg[DP_MAX_NODES], roff[DP_MAX_NODES], rsz[DP_MAX_NODES];
    uint16_t ref[DP_MAX_NODES];
    uint8_t rhost[DP_MAX_NODES];
    for (uint32_t n = 0; n < nn; n++) { lu[n] = n; ref[n] = 0; rhost[n] = 0; rg[n] = NO_REG; roff[n] = 0; rsz[n] = 0; }
    for (uint32_t n = 0; n < nn; n++)
        for (uint32_t j = 0; j < nd[n].nin; j++) lu[nd[n].in[j]] = n;
    lu[h->root] = 0xFFFFFFFFu;

    struct alloc al;
    al.n = al.top = al.hw = 0;
    uint32_t nlive = 0;
    uint64_t flive = 0;
    const int exec = arena != 0;

    for (uint32_t n = 0; n < nn; n++) {
        const struct dp_node *x = &nd[n];
        const uint32_t size = vols[x->dom].npad;
        uint32_t r = NO_REG;
        if (x->op == DP_OP_HOST) {
            const struct dp_p_host *p = (const struct dp_p_host *)(pa + x->params_off);
            if (exec && (p->slot >= nhost_regs || !host_regs || !host_regs[p->slot])) return DP_E_HOST;
            r = n;
            rhost[r] = 1;
            roff[r] = p->slot;
            rsz[r] = size;
            st->hosts++;
        } else if (op_is_alias(x->op)) {
            r = rg[x->in[0]];
            st->aliases++;
        } else {
            st->kernels++; /* the kernel calls this program makes: counted in the plan so that a dry run reports them */
            if (!(flags & DP_RUN_NOINPLACE) && op_inplace_ok(x->op)) {
                for (uint32_t j = 0; j < x->nin && r == NO_REG; j++) {
                    const uint32_t i = x->in[j], c = rg[i];
                    if (lu[i] == n && ref[c] == 1 && !rhost[c] && rsz[c] == size) r = c;
                }
                if (r != NO_REG) st->inplace++;
            }
            if (r == NO_REG) {
                r = n;
                roff[r] = al_get(&al, size);
                rsz[r] = size;
            }
        }
        rg[n] = r;
        if (ref[r]++ == 0) {
            nlive++;
            flive += rsz[r];
        }
        if (nlive > st->peak_live) st->peak_live = nlive;
        if (flive > st->peak_floats) st->peak_floats = flive;
        /* release what this node was the last user of; an input named twice is released once */
        for (uint32_t j = 0; j < x->nin; j++) {
            const uint32_t i = x->in[j];
            uint32_t dup = 0;
            for (uint32_t k = 0; k < j; k++) dup |= x->in[k] == i;
            if (dup || lu[i] != n) continue;
            const uint32_t c = rg[i];
            if (--ref[c] == 0) {
                nlive--;
                flive -= rsz[c];
                if (!rhost[c]) al_put(&al, roff[c], rsz[c]);
            }
        }
        if (lu[n] == n) { /* never used: free at once */
            if (--ref[r] == 0) {
                nlive--;
                flive -= rsz[r];
                if (!rhost[r]) al_put(&al, roff[r], rsz[r]);
            }
        }
        st->nodes++;
    }
    st->arena_floats_hw = al.hw;
    if (!exec) return DP_OK;
    if (al.hw > arena_floats) return DP_E_ARENA;
    for (uint32_t n = 0; n < nn; n++)
        if (nd[n].op != DP_OP_HOST && !op_is_alias(nd[n].op) && (!kernels || !kernels[nd[n].op])) return DP_E_KERNEL;

    /* second pass: the same plan, with the kernels. Registers are found again from the plan. */
    for (uint32_t n = 0; n < nn; n++) {
        const struct dp_node *x = &nd[n];
        if (x->op == DP_OP_HOST || op_is_alias(x->op)) continue;
        const float *in[DP_MAX_IN];
        for (uint32_t j = 0; j < x->nin; j++) {
            const uint32_t c = rg[x->in[j]];
            in[j] = rhost[c] ? host_regs[roff[c]] : arena + roff[c];
        }
        const uint32_t c = rg[n];
        float *out = arena + roff[c];
        kernels[x->op](&vols[x->dom], pa + x->params_off, in, out);
    }
    {
        const uint32_t c = rg[h->root];
        *root_out = rhost[c] ? host_regs[roff[c]] : arena + roff[c];
    }
    return DP_OK;
}
