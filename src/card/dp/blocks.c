/* blocks.c: block storage and heightmaps of a chunk from one byte a block. See blocks.h for the
 * contract and docs/fronts/blocks.md for the decode of the game's code this reproduces.
 *
 * Structure: the scalar reference (ref_*, the game's algorithm step for step: palette growth, resize
 * by raster re-encoding, packed longs, counters, heightmap update) and the vector path (section_fast,
 * heightmaps_fast) on kncv.h. The vector path handles every section whose palette never exceeds 16
 * entries (the initial state plus up to 15 classes, the LinearPalette of 4 bits, which is every real
 * chunk: default block, air, water, lava); for a section that would resize it hands the section to the
 * reference. Integer code only; freestanding (no libc, no malloc); no 64-bit vector arithmetic. */
#include "blocks.h"

struct scr {
    int32_t w[4096];     /* fast: id of every block, column-major ((z * 16 + x) * 16 + y) */
    int32_t ids[4096];   /* ref: id of every block in storage order (y * 256 + z * 16 + x) */
    int32_t tw[256];     /* fast: class -> word; heightmaps: class -> opaque bits */
    int32_t cid[256];    /* ref: class -> palette id or -1 */
    int32_t cid2[256];
    int32_t pal[256];    /* ref: palette id -> class */
    int32_t pal2[256];
    int32_t heights[2][256];
    int32_t tmp[128];
} __attribute__((aligned(64)));
_Static_assert(sizeof(struct scr) <= DP_BLOCKS_SCRATCH, "scratch size");

static const int32_t IOTA[16] __attribute__((aligned(64))) = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

/* word of a written class in the fast path: bit 8 written, 9 non-air, 10 non-air fluid, 11 non-air ticking,
 * 12 non-air fluid ticking, 13 fluid (air or not: the post-processing test) */
static inline int32_t cword(uint32_t f)
{
    const uint32_t ne = !(f & DP_BF_AIR);
    const uint32_t fl = ne & !!(f & DP_BF_FLUID);
    return (int32_t)(0x100u | ne << 9 | fl << 10 | (ne & !!(f & DP_BF_TICK)) << 11 | (fl & !!(f & DP_BF_FTICK)) << 12 | (uint32_t)!!(f & DP_BF_FLUID) << 13);
}

static inline uint32_t ceillog2(uint32_t n) { return n <= 1 ? 0 : 32 - (uint32_t)__builtin_clz(n - 1); }

/* ------------------------------------------------------------------------------------ the check */
int dp_blocks_check(const void *params, uint64_t len)
{
    if (!params || len < sizeof(struct dp_blocks_params)) return -1;
    const struct dp_blocks_params *p = params;
    if (p->magic != DP_BLOCKS_MAGIC || p->version != DP_BLOCKS_VERSION) return -1;
    if (p->nclasses < 1 || p->nclasses > DP_BLOCKS_MAX_CLASSES) return -1;
    if (p->height < 16 || p->height > DP_BLOCKS_MAX_HEIGHT || (p->height & 15)) return -1;
    if ((p->min_y & 15) || p->min_y < -(1 << 20) || p->min_y > (1 << 20)) return -1;
    if (p->init_class >= p->nclasses && p->init_class != DP_BLOCKS_FOREIGN) return -1;
    if (p->init_flags & ~DP_BF_USED) return -1;
    if (p->init_class < p->nclasses && p->init_flags != p->flags[p->init_class]) return -1;
    if (p->schedule_fluid > 1 || p->post_bit > 1) return -1;
    if (p->post_bit && (p->schedule_fluid || p->nclasses > 127)) return -1;
    for (int i = 0; i < 7; i++) if (p->reserved[i]) return -1;
    for (uint32_t c = 0; c < 256; c++) {
        if (p->flags[c] & ~DP_BF_USED) return -1;
        if (c >= p->nclasses && p->flags[c]) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------ shared helpers */
static inline int args_ok(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out)
{
    return !(((uintptr_t)cls | (uintptr_t)scratch | (uintptr_t)out) & 63) && p && cls && scratch && out;
}
static inline struct dp_blocks_sec *sec_rec(void *out, uint32_t s) { return (struct dp_blocks_sec *)((uint8_t *)out + 64) + s; }
static inline uint8_t *sec_pal(void *out, uint32_t nsec, uint32_t s) { return (uint8_t *)out + dp_blocks_pal_off(nsec) + (uint64_t)s * DP_BLOCKS_PAL_STRIDE; }
static inline uint32_t *sec_longs(void *out, uint32_t nsec, uint32_t s) { return (uint32_t *)((uint8_t *)out + dp_blocks_longs_off(nsec) + (uint64_t)s * 8u * DP_BLOCKS_LONGS_STRIDE); }
static inline uint16_t *sec_post(void *out, uint32_t nsec, uint32_t s) { return (uint16_t *)((uint8_t *)out + dp_blocks_post_off(nsec) + (uint64_t)s * 2u * DP_BLOCKS_POST_STRIDE); }
static inline uint32_t *hm_longs(void *out, uint32_t nsec, uint32_t m) { return (uint32_t *)((uint8_t *)out + dp_blocks_hm_off(nsec) + (uint64_t)m * 8u * DP_BLOCKS_HM_STRIDE); }

/* ------------------------------------------------------------------------- the scalar reference */
/* Packs src[0..nent) at bits an entry, floor(64 / bits) entries a long, none spanning two longs
 * (SimpleBitStorage). Output as little-endian 32-bit word pairs. */
static void pack_ref(const int32_t *src, uint32_t nent, uint32_t bits, uint32_t *o)
{
    const uint32_t vpl = 64 / bits, nl = (nent + vpl - 1) / vpl;
    for (uint32_t k = 0; k < nl; k++) {
        uint64_t v = 0;
        for (uint32_t j = 0; j < vpl && k * vpl + j < nent; j++) v |= (uint64_t)(uint32_t)src[k * vpl + j] << (j * bits);
        o[2 * k] = (uint32_t)v;
        o[2 * k + 1] = (uint32_t)(v >> 32);
    }
}

int dp_blocks_section_ref(const struct dp_blocks_params *p, const uint8_t *cls, uint32_t s, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    const uint32_t height = p->height, nsec = height / 16;
    if (s >= nsec) return -4;
    struct scr *S = scratch;
    int32_t *ids = S->ids, *cid = S->cid, *cid2 = S->cid2, *pal = S->pal, *pal2 = S->pal2;
    for (int i = 0; i < 256; i++) cid[i] = -1;
    for (int i = 0; i < 4096; i++) ids[i] = 0;
    uint32_t n = 1, kind = 0, bits = 0;
    pal[0] = (int32_t)p->init_class;
    cid[p->init_class] = 0;
    int32_t nw = 0, ne = 0, fl = 0, tk = 0, tf = 0;
    uint32_t npost = 0;
    const uint32_t pbit = p->post_bit;
    uint16_t *post = sec_post(out, nsec, s);
    for (uint32_t z = 0; z < 16; z++) {
        for (uint32_t x = 0; x < 16; x++) {
            const uint8_t *col = cls + (uint64_t)(x + z * 16) * height + s * 16;
            for (int yl = 15; yl >= 0; yl--) {
                const uint32_t raw = col[yl];
                const uint32_t c = pbit ? raw & 127u : raw;
                if (c >= p->nclasses) return -2;
                const uint32_t f = p->flags[c];
                if (f & DP_BF_SKIP) continue;
                int32_t id = cid[c];
                if (kind == 0) {
                    if (id != 0) goto grow;
                } else if (id < 0) {
                    if (kind == 1 && n == 16) goto grow;
                    id = (int32_t)n;
                    cid[c] = id;
                    pal[n++] = (int32_t)c;
                    if (kind == 2 && id >= (1 << bits)) goto grow;
                }
                goto have;
            grow:
                {   /* PalettedContainer.onResize: a new container, the old contents re-encoded in raster order, then the new state */
                    const uint32_t nbits = kind == 0 ? 1 : kind == 1 ? 5 : bits + 1;
                    if (nbits > 8) return -5;
                    for (int i = 0; i < 256; i++) cid2[i] = -1;
                    uint32_t n2 = 0;
                    if (kind == 0) {
                        cid2[pal[0]] = 0;
                        pal2[0] = pal[0];
                        n2 = 1;
                    } else {
                        int32_t last = -1, lastnew = -1;
                        for (int i = 0; i < 4096; i++) {
                            const int32_t v = ids[i];
                            if (v != last) {
                                const int32_t k = pal[v];
                                lastnew = cid2[k];
                                if (lastnew < 0) {
                                    lastnew = (int32_t)n2;
                                    cid2[k] = lastnew;
                                    pal2[n2++] = k;
                                }
                                last = v;
                            }
                            ids[i] = lastnew;
                        }
                    }
                    int32_t *t = cid; cid = cid2; cid2 = t;
                    t = pal; pal = pal2; pal2 = t;
                    n = n2;
                    kind = nbits <= 4 ? 1 : 2;
                    bits = nbits <= 4 ? 4 : nbits;
                    id = (int32_t)n;
                    cid[c] = id;
                    pal[n++] = (int32_t)c;
                }
            have:
                ids[yl * 256 + z * 16 + x] = id;
                nw++;
                if (!(f & DP_BF_AIR)) {
                    ne++;
                    if (f & DP_BF_TICK) tk++;
                    if (f & DP_BF_FLUID) {
                        fl++;
                        if (f & DP_BF_FTICK) tf++;
                    }
                }
                if ((f & DP_BF_FLUID) && (p->schedule_fluid || (pbit && (raw >> 7)))) post[npost++] = (uint16_t)(x | (uint32_t)yl << 4 | z << 8);
            }
        }
    }
    const uint32_t i0 = p->init_flags, oa = !(i0 & DP_BF_AIR), of = oa && (i0 & DP_BF_FLUID), ot = oa && (i0 & DP_BF_TICK), ofl = of && (i0 & DP_BF_FTICK);
    struct dp_blocks_sec *r = sec_rec(out, s);
    r->kind = kind;
    r->bits = bits;
    r->npal = n;
    r->counts[0] = (int16_t)(ne - nw * (int32_t)oa);
    r->counts[1] = (int16_t)(fl - nw * (int32_t)of);
    r->counts[2] = (int16_t)(tk - nw * (int32_t)ot);
    r->counts[3] = (int16_t)(tf - nw * (int32_t)ofl);
    r->npost = npost;
    r->pad = 0;
    uint8_t *po = sec_pal(out, nsec, s);
    for (uint32_t i = 0; i < n; i++) po[i] = (uint8_t)pal[i];
    for (uint32_t i = n; i < 256; i++) po[i] = 0;
    if (kind == 0) {
        r->nlongs = 0;
    } else {
        const uint32_t vpl = 64 / bits;
        r->nlongs = (4096 + vpl - 1) / vpl;
        pack_ref(ids, 4096, bits, sec_longs(out, nsec, s));
    }
    return 0;
}

int dp_blocks_heightmaps_ref(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    const uint32_t height = p->height, nsec = height / 16;
    struct scr *S = scratch;
    for (uint32_t z = 0; z < 16; z++) {
        for (uint32_t x = 0; x < 16; x++) {
            const uint8_t *col = cls + (uint64_t)(x + z * 16) * height;
            int32_t of = 0, ws = 0;
            for (int32_t y = (int32_t)height - 1; y >= 0 && !(of && ws); y--) {
                const uint32_t f = p->flags[p->post_bit ? col[y] & 127u : col[y]];
                if (f & DP_BF_SKIP) continue;
                if (!of && (f & DP_BF_OF)) of = y + 1;
                if (!ws && (f & DP_BF_WS)) ws = y + 1;
            }
            S->heights[0][x + z * 16] = of;
            S->heights[1][x + z * 16] = ws;
        }
    }
    const uint32_t hb = ceillog2(height + 1), vpl = 64 / hb;
    uint32_t *hdr = out;
    hdr[0] = DP_BLOCKS_MAGIC;
    hdr[1] = nsec;
    hdr[2] = hb;
    hdr[3] = (256 + vpl - 1) / vpl;
    pack_ref(S->heights[0], 256, hb, hm_longs(out, nsec, 0));
    pack_ref(S->heights[1], 256, hb, hm_longs(out, nsec, 1));
    return 0;
}

int dp_blocks_chunk_ref(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    for (uint32_t s = 0; s < p->height / 16; s++) {
        const int r = dp_blocks_section_ref(p, cls, s, scratch, out);
        if (r) return r;
    }
    return dp_blocks_heightmaps_ref(p, cls, scratch, out);
}

/* ------------------------------------------------------------------------------ the vector path */
typedef uint8_t v16b __attribute__((vector_size(16), aligned(1)));

/* sixteen class bytes (one column of a section) widened to int32 lanes */
KV_INLINE v16i ld_cls16(const uint8_t *p) { return __builtin_convertvector(*(const v16b *)p, v16i); }
KV_INLINE v16i vsplat(int32_t x) { int32_t t = x; return bc_i(&t); }
KV_INLINE v16i vload(const int32_t *p) { return *(const v16i *)p; }
KV_INLINE void vstore(int32_t *p, v16i v) { *(v16i *)p = v; }

/* The packer. Lane L of a register is long k0 + L, slot j is the j-th entry of every long: entry e = k * vpl + j
 * (vpl = floor(64 / bits)), at bit j * bits of the 64-bit long, which a 32-bit lane holds as a low word and a
 * high word (an entry may straddle them, never two longs). transposed: entry e of a section is block (x, y, z) =
 * (e & 15, e >> 8, (e >> 4) & 15), held at W[(z * 16 + x) * 16 + y]; otherwise src[e]. */
KV_INLINE void pack_vec(const int32_t *src, int transposed, uint32_t nent, uint32_t bits, uint32_t *o, int32_t *tmp)
{
    const uint32_t vpl = 64 / bits, nl = (nent + vpl - 1) / vpl;
    const v16i iota = vload(IOTA), zero = iota ^ iota, c15 = vsplat(15), vplv = vsplat((int32_t)vpl), nentv = vsplat((int32_t)nent);
    const v16i amask = vsplat((int32_t)((1u << bits) - 1));
    for (uint32_t k0 = 0; k0 < nl; k0 += 16) {
        v16i lo = zero, hi = zero;
        const v16i kv = vsplat((int32_t)k0) + iota;
        const v16i base = kv * vplv;
        for (uint32_t j = 0; j < vpl; j++) {
            const v16i e = base + vsplat((int32_t)j);
            const kmask ok = k_lt_i(e, nentv);
            v16i idx = e;
            if (transposed) idx = (((((e >> 4) & c15) << 4) + (e & c15)) << 4) + (e >> 8);
            idx = sel_i(ok, idx, zero);
            v16i v = sel_i(ok, gather_i(src, idx) & amask, zero);
            const uint32_t sh = j * bits;
            if (sh < 32) {
                lo |= v << vsplat((int32_t)sh);
                if (sh + bits > 32) hi |= v >> vsplat((int32_t)(32 - sh));
            } else {
                hi |= v << vsplat((int32_t)(sh - 32));
            }
        }
        vstore(tmp, lo);
        vstore(tmp + 16, hi);
        for (uint32_t l = 0; l < 16 && k0 + l < nl; l++) {
            o[2 * (k0 + l)] = (uint32_t)tmp[l];
            o[2 * (k0 + l) + 1] = (uint32_t)tmp[16 + l];
        }
    }
}

static int32_t lane_sum(const int32_t *t)
{
    int32_t r = 0;
    for (int i = 0; i < 16; i++) r += t[i];
    return r;
}

int dp_blocks_section(const struct dp_blocks_params *p, const uint8_t *cls, uint32_t s, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    const uint32_t height = p->height, nsec = height / 16;
    if (s >= nsec) return -4;
    struct scr *S = scratch;
    int32_t *tw = S->tw, *tmp = S->tmp;
    /* class -> word: skipped classes and unseen ones; the initial state is palette entry 0 */
    for (uint32_t c = 0; c < 256; c++) {
        const uint32_t f = c < p->nclasses ? p->flags[c] : 0;
        tw[c] = c >= p->nclasses ? -1 : (f & DP_BF_SKIP) ? 0 : -1;
    }
    uint32_t pal[16];
    uint32_t nent = 1;
    pal[0] = p->init_class;
    if (p->init_class < p->nclasses) {
        const uint32_t f = p->flags[p->init_class];
        tw[p->init_class] = (f & DP_BF_SKIP) ? 0 : cword(f);
    }
    const v16i zero = vload(IOTA) ^ vload(IOTA), one = vsplat(1), iota = vload(IOTA);
    v16i a_w = zero, a_ne = zero, a_fl = zero, a_tk = zero, a_tf = zero;
    uint32_t npost = 0;
    uint16_t *post = sec_post(out, nsec, s);
    const int sched = (int)p->schedule_fluid;
    const int pbit = (int)p->post_bit;
    const v16i cmask = vsplat(pbit ? 127 : 255), schedv = vsplat(sched);
    (void)iota;
    for (uint32_t z = 0; z < 16; z++) {
        for (uint32_t x = 0; x < 16; x++) {
            const uint8_t *col = cls + (uint64_t)(x + z * 16) * height + s * 16;
            const v16i raw = ld_cls16(col);
            const v16i v = raw & cmask;
            v16i m = gather_i(tw, v);
            if (k_any(k_lt_i(m, zero))) {
                vstore(tmp, v);
                for (int l = 15; l >= 0; l--) {
                    const uint32_t c = (uint32_t)tmp[l];
                    if (tw[c] >= 0) continue;
                    if (c >= p->nclasses) return -2;
                    if (nent == 16) return dp_blocks_section_ref(p, cls, s, scratch, out);
                    tw[c] = (int32_t)nent | cword(p->flags[c]);
                    pal[nent++] = c;
                }
                m = gather_i(tw, v);
            }
            vstore(S->w + (z * 16 + x) * 16, m & vsplat(255));
            a_w += (m >> 8) & one;
            a_ne += (m >> 9) & one;
            a_fl += (m >> 10) & one;
            a_tk += (m >> 11) & one;
            a_tf += (m >> 12) & one;
            if (sched || pbit) {
                const v16i fm = ((m >> 13) & one) & (schedv | ((raw >> 7) & vsplat(pbit)));
                if (k_any(k_lt_i(zero, fm))) {
                    vstore(tmp, fm);
                    for (int l = 15; l >= 0; l--)
                        if (tmp[l]) post[npost++] = (uint16_t)(x | (uint32_t)l << 4 | z << 8);
                }
            }
        }
    }
    vstore(tmp, a_w); const int32_t nw = lane_sum(tmp);
    vstore(tmp, a_ne); const int32_t ne = lane_sum(tmp);
    vstore(tmp, a_fl); const int32_t fl = lane_sum(tmp);
    vstore(tmp, a_tk); const int32_t tk = lane_sum(tmp);
    vstore(tmp, a_tf); const int32_t tf = lane_sum(tmp);
    const uint32_t i0 = p->init_flags, oa = !(i0 & DP_BF_AIR), of = oa && (i0 & DP_BF_FLUID), ot = oa && (i0 & DP_BF_TICK), ofl = of && (i0 & DP_BF_FTICK);
    struct dp_blocks_sec *r = sec_rec(out, s);
    r->counts[0] = (int16_t)(ne - nw * (int32_t)oa);
    r->counts[1] = (int16_t)(fl - nw * (int32_t)of);
    r->counts[2] = (int16_t)(tk - nw * (int32_t)ot);
    r->counts[3] = (int16_t)(tf - nw * (int32_t)ofl);
    r->npost = npost;
    r->pad = 0;
    r->npal = nent;
    uint8_t *po = sec_pal(out, nsec, s);
    for (uint32_t i = 0; i < 256; i++) po[i] = i < nent ? (uint8_t)pal[i] : 0;
    if (nent == 1) {
        r->kind = 0;
        r->bits = 0;
        r->nlongs = 0;
    } else {
        r->kind = 1;
        r->bits = 4;
        r->nlongs = 256;
        pack_vec(S->w, 1, 4096, 4, sec_longs(out, nsec, s), tmp);
    }
    return 0;
}

int dp_blocks_heightmaps(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    const uint32_t height = p->height, nsec = height / 16, nblk = height / 16;
    struct scr *S = scratch;
    int32_t *tw = S->tw, *tmp = S->tmp;
    for (uint32_t c = 0; c < 256; c++) {
        const uint32_t f = c < p->nclasses ? p->flags[c] : 0;
        tw[c] = (f & DP_BF_SKIP) ? 0 : (int32_t)(!!(f & DP_BF_OF) | (!!(f & DP_BF_WS)) << 1);
    }
    const v16i iota = vload(IOTA), zero = iota ^ iota, one = vsplat(1);
    const v16i cmask = vsplat(p->post_bit ? 127 : 255);
    for (uint32_t z = 0; z < 16; z++) {
        for (uint32_t x = 0; x < 16; x++) {
            const uint8_t *col = cls + (uint64_t)(x + z * 16) * height;
            int32_t hv[2] = { 0, 0 };
            uint32_t need = 3;
            for (int32_t b = (int32_t)nblk - 1; b >= 0 && need; b--) {
                const v16i g = gather_i(tw, ld_cls16(col + (uint32_t)b * 16) & cmask);
                const v16i y1 = iota + vsplat(b * 16 + 1);
                for (uint32_t m = 0; m < 2; m++) {
                    if (!(need >> m & 1)) continue;
                    const v16i t = (g >> vsplat((int32_t)m)) & one;
                    if (!k_any(k_lt_i(zero, t))) continue;
                    vstore(tmp, t * y1);
                    int32_t best = 0;
                    for (int l = 0; l < 16; l++) best = tmp[l] > best ? tmp[l] : best;
                    hv[m] = best;
                    need &= ~(1u << m);
                }
            }
            S->heights[0][x + z * 16] = hv[0];
            S->heights[1][x + z * 16] = hv[1];
        }
    }
    const uint32_t hb = ceillog2(height + 1), vpl = 64 / hb;
    uint32_t *hdr = out;
    hdr[0] = DP_BLOCKS_MAGIC;
    hdr[1] = nsec;
    hdr[2] = hb;
    hdr[3] = (256 + vpl - 1) / vpl;
    pack_vec(S->heights[0], 0, 256, hb, hm_longs(out, nsec, 0), tmp);
    pack_vec(S->heights[1], 0, 256, hb, hm_longs(out, nsec, 1), tmp);
    return 0;
}

int dp_blocks_chunk(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out)
{
    if (!args_ok(p, cls, scratch, out)) return -3;
    for (uint32_t s = 0; s < p->height / 16; s++) {
        const int r = dp_blocks_section(p, cls, s, scratch, out);
        if (r) return r;
    }
    return dp_blocks_heightmaps(p, cls, scratch, out);
}
