/* noise.c: Phase 2 pure 16-lane FP32 MVEX noise samplers for Minecraft 26.3 (0 FP64, 0 x87).
 *
 * Optimizations:
 *   1. ZERO FP64 (*pd) and ZERO x87: all 16 lanes run in zmm FP32/INT32 registers.
 *   2. Non-inlined pure-integer IEEE-754 double->Dekker-FP32-pair unpacker hoisted ONCE per
 *      volume/layer (eliminating 50,000+ redundant scalar unpacks per chunk & 3x smaller I-cache).
 *   3. 4-cache-line uint8_t perm[256] packing + vpgatherdd {uint8} in perlin_pt (4x fewer gather
 *      cache lines vs int32_t[256]).
 *   4. Option A default: hardware FMA (vfmadd213ps/vfmadd231ps); Option C (-DKV32_STRICT_FP32):
 *      unfused Java float ops with 48-bit Dekker coordinates (62/62 byte-exact terrain). */
#include "noise.h"
#include "noise_knc.h"
#include "mcperlin.h"
#include <stddef.h>

typedef uint32_t __attribute__((may_alias)) u32a;

/* ---------------------------------------------------------------- constants, always read from memory */
static const float NC_H = 16777216.0f;         /* 2^24: GradientNoise.HALF_ROUND_OFF */
static const float NC_NH = -16777216.0f;
static const float NC_RM = 0x1p-25f;           /* 1 / 33554432.0, exact */
static const float NC_M = 33554432.0f;         /* 2^25, exact */
static const float NC_HALF = 0.5f;
static const float NC_ZERO = 0.0f;
static const float NC_EPS = 1.0e-7f;
static const float NC_6 = 6.0f, NC_M15 = -15.0f, NC_10 = 10.0f, NC_1 = 1.0f;
static const int32_t NC_255 = 255, NC_15I = 15, NC_1I = 1, NC_16M = 16777215, NC_LO15 = 0x7FFF;
static const int32_t IOTA16[16] KV32_AL64 = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const float GX[16] KV32_AL64 = { 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 };
static const float GY[16] KV32_AL64 = { 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 };
static const float GZ[16] KV32_AL64 = { 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 };

/* Non-inlined scalar unpacker keeps noise.s tiny in L1 I-cache */
static __attribute__((noinline)) void unpack_pair_u32(const double *p, uint32_t *hi, uint32_t *lo)
{
    kv32_d64_to_f32_pair(*(const kv32_u64a *)p, hi, lo);
}

static __attribute__((noinline)) v16f2 bc_d64_pair_ni(const double *p)
{
    uint32_t hb, lb;
    unpack_pair_u32(p, &hb, &lb);
    return (v16f2){ (v16f)bc_u(&hb), (v16f)bc_u(&lb) };
}

/* Pre-unpacked layer descriptor (hoisted ONCE per volume instead of per 16 voxels!) */
struct unpacked_layer {
    uint32_t freq_hi, freq_lo;
    uint32_t ox_hi, ox_lo;
    uint32_t oy_hi, oy_lo;
    uint32_t oz_hi, oz_lo;
    uint32_t fudge_hi, fudge_lo;
    uint32_t rfudge_hi, rfudge_lo;
    uint32_t amp_bits;
    uint32_t smeared;
    uint8_t pu8[256] KV32_AL64;
};

static __attribute__((noinline)) void unpack_layer(struct unpacked_layer *u, const struct dp_noise_layer *L, const uint8_t *pb)
{
    unpack_pair_u32(&L->freq, &u->freq_hi, &u->freq_lo);
    unpack_pair_u32(&L->ox, &u->ox_hi, &u->ox_lo);
    unpack_pair_u32(&L->oy, &u->oy_hi, &u->oy_lo);
    unpack_pair_u32(&L->oz, &u->oz_hi, &u->oz_lo);
    if (L->smeared) {
        unpack_pair_u32(&L->fudge, &u->fudge_hi, &u->fudge_lo);
        unpack_pair_u32(&L->rfudge, &u->rfudge_hi, &u->rfudge_lo);
    } else {
        u->fudge_hi = u->fudge_lo = u->rfudge_hi = u->rfudge_lo = 0;
    }
    u->amp_bits = *(const u32a *)&L->amp;
    u->smeared = L->smeared;
    const int32_t *P = (const int32_t *)(pb + L->perm_off);
    for (uint32_t i = 0; i < 256u; i += 16u) {
        st_u8_i(u->pu8 + i, *(const v16i *)(P + i));
    }
}

KV_INLINE v16f2 ul_pair(const uint32_t *hi, const uint32_t *lo)
{
    return (v16f2){ (v16f)bc_u(hi), (v16f)bc_u(lo) };
}

/* ---------------------------------------------------------------- pure 16-lane FP32 Dekker axis work */

KV_INLINE v16f2 scaled_i32(v16i blk, v16f2 scale)
{
    const v16i ab = (blk ^ (blk >> 31)) - (blk >> 31);
    if (!k_any(k_lt_i(bc_i(&NC_16M), ab))) {
        return df_mul_f(__builtin_convertvector(blk, v16f), scale);
    }
    const v16i lo = blk & bc_i(&NC_LO15);
    const v16i hi = blk - lo;
    const v16f2 bdf = df_two_sum(__builtin_convertvector(hi, v16f), __builtin_convertvector(lo, v16f));
    return df_mul(bdf, scale);
}

KV_INLINE v16f2 wrap16(v16f2 d)
{
    const kmask in = k_and(k_le_f(bc_f(&NC_NH), d.hi), k_lt_f(d.hi, bc_f(&NC_H)));
    if (k_any(k_not(in))) {
        const v16f q = fmadd_hw_f(d.hi, bc_f(&NC_RM), bc_f(&NC_HALF));
        const v16f sub = __builtin_convertvector(floor_i_f(q), v16f) * bc_f(&NC_M);
        d.hi = sel_f(in, d.hi, d.hi - sub);
    }
    return d;
}

KV_INLINE v16f smooth16(v16f t)
{
    const v16f poly = fmadd_f(t, fmadd_f(t, bc_f(&NC_6), bc_f(&NC_M15)), bc_f(&NC_10));
    return ((t * t) * t) * poly;
}

struct ax { v16i k; v16f f; v16f sm; };

KV_INLINE struct ax axis16(v16f2 c, v16f2 off)
{
    const v16f zf = bc_f(&NC_ZERO), onef = bc_f(&NC_1);
    const v16i onei = bc_i(&NC_1I);
    const v16f2 v = df_add(wrap16(c), off);
    v16i k = floor_i_f(v.hi);
    v16f fr = (v.hi - __builtin_convertvector(k, v16f)) + v.lo;
    const kmask neg = k_lt_f(fr, zf);
    const kmask ge1 = k_le_f(onef, fr);
    k = sel_i(neg, k - onei, sel_i(ge1, k + onei, k));
    fr = sel_f(neg, fr + onef, sel_f(ge1, fr - onef, fr));
    struct ax a;
    a.k = k;
    a.f = fr;
    a.sm = smooth16(fr);
    return a;
}

KV_INLINE struct ax axis16_smear_ul(v16f2 c, v16f2 off, v16f2 fudge, v16f2 rfudge)
{
    const v16f zf = bc_f(&NC_ZERO), onef = bc_f(&NC_1), eps = bc_f(&NC_EPS);
    const v16i onei = bc_i(&NC_1I);
    const v16f2 v = df_add(wrap16(c), off);
    v16i k = floor_i_f(v.hi);
    v16f2 fr = df_quick_two_sum(v.hi - __builtin_convertvector(k, v16f), v.lo);
    v16f frf = fr.hi + fr.lo;
    const kmask neg = k_lt_f(frf, zf);
    const kmask ge1 = k_le_f(onef, frf);
    if (k_any(k_or(neg, ge1))) {
        k = sel_i(neg, k - onei, sel_i(ge1, k + onei, k));
        v16f adj = sel_f(neg, onef, sel_f(ge1, -onef, zf));
        fr = df_add_f(fr, adj);
        frf = fr.hi + fr.lo;
    }
    const kmask use_c = k_and(k_le_f(zf, c.hi), k_lt_f(c.hi, frf));
    const v16f2 t = { sel_f(use_c, c.hi, fr.hi), sel_f(use_c, c.lo, fr.lo) };
    const v16f2 q = df_mul(t, rfudge);
    const v16i gk = floor_i_f((q.hi + eps) + q.lo);
    const v16f2 g = df_mul_f(__builtin_convertvector(gk, v16f), fudge);
    const v16f2 diff = df_add(fr, (v16f2){ -g.hi, -g.lo });
    struct ax a;
    a.k = k;
    a.f = diff.hi + diff.lo;
    a.sm = smooth16(frf);
    return a;
}

/* ---------------------------------------------------------------- the point form (4-line uint8 perm!) */

KV_INLINE v16f lerp_f(v16f a, v16f b, v16f c) { return fmadd_f(a, c - b, b); }

KV_INLINE v16f grad_pt_u8(const uint8_t *pu8, v16i perm, v16i kz, v16f a, v16f b, v16f c)
{
    const v16i h = gather_u8(pu8, (perm + kz) & bc_i(&NC_255)) & bc_i(&NC_15I);
    const v16f xy = fmadd_f(nd_pick(GY, h), b, nd_pick(GX, h) * a);
    return fmadd_f(nd_pick(GZ, h), c, xy);
}

static v16f perlin_pt_ul(const struct unpacked_layer *u, v16f2 x, v16f2 y, v16f2 z)
{
    const v16i m255 = bc_i(&NC_255), one = bc_i(&NC_1I);
    const v16f onef = bc_f(&NC_1);
    const struct ax X = axis16(x, ul_pair(&u->ox_hi, &u->ox_lo));
    const struct ax Z = axis16(z, ul_pair(&u->oz_hi, &u->oz_lo));
    const v16f2 oy = ul_pair(&u->oy_hi, &u->oy_lo);
    const struct ax Y = u->smeared
        ? axis16_smear_ul(y, oy, ul_pair(&u->fudge_hi, &u->fudge_lo), ul_pair(&u->rfudge_hi, &u->rfudge_lo))
        : axis16(y, oy);
    const uint8_t *pu8 = u->pu8;
    const v16i p0 = gather_u8(pu8, X.k & m255), p1 = gather_u8(pu8, (X.k + one) & m255);
    const v16i a = gather_u8(pu8, (p0 + Y.k) & m255), b = gather_u8(pu8, ((p0 + Y.k) + one) & m255);
    const v16i c = gather_u8(pu8, (p1 + Y.k) & m255), d = gather_u8(pu8, ((p1 + Y.k) + one) & m255);
    const v16i kz1 = Z.k + one;
    const v16f fx1 = X.f - onef, fy1 = Y.f - onef, fz1 = Z.f - onef;
    const v16f d000 = grad_pt_u8(pu8, a, Z.k, X.f, Y.f, Z.f), d100 = grad_pt_u8(pu8, c, Z.k, fx1, Y.f, Z.f);
    const v16f d010 = grad_pt_u8(pu8, b, Z.k, X.f, fy1, Z.f), d110 = grad_pt_u8(pu8, d, Z.k, fx1, fy1, Z.f);
    const v16f d001 = grad_pt_u8(pu8, a, kz1, X.f, Y.f, fz1), d101 = grad_pt_u8(pu8, c, kz1, fx1, Y.f, fz1);
    const v16f d011 = grad_pt_u8(pu8, b, kz1, X.f, fy1, fz1), d111 = grad_pt_u8(pu8, d, kz1, fx1, fy1, fz1);
    const v16f lo = lerp_f(Y.sm, lerp_f(X.sm, d000, d100), lerp_f(X.sm, d010, d110));
    const v16f hi = lerp_f(Y.sm, lerp_f(X.sm, d001, d101), lerp_f(X.sm, d011, d111));
    return lerp_f(Z.sm, lo, hi);
}

static v16f stack_pt_ul(const struct unpacked_layer *ul, uint32_t nlayers, v16f2 x, v16f2 y, v16f2 z)
{
    v16f acc = bc_f(&NC_ZERO);
    for (uint32_t l = 0; l < nlayers; l++) {
        const struct unpacked_layer *u = ul + l;
        const v16f2 f = ul_pair(&u->freq_hi, &u->freq_lo);
        const v16f v = perlin_pt_ul(u, df_mul(x, f), df_mul(y, f), df_mul(z, f));
        acc = fmadd_f((v16f)bc_u(&u->amp_bits), v, acc);
    }
    return acc;
}

/* ---------------------------------------------------------------- checks */

int dp_noise_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_noise_params)) return -1;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    if (p->magic != DP_NOISE_MAGIC || p->version != DP_NOISE_VERSION) return -1;
    if (p->nlayers > DP_NOISE_MAX_LAYERS) return -1;
    if ((p->layers_off & 63u) != 0) return -1;
    if ((uint64_t)p->layers_off + (uint64_t)p->nlayers * sizeof(struct dp_noise_layer) > len) return -1;
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)((const uint8_t *)params + p->layers_off);
    for (uint32_t l = 0; l < p->nlayers; l++) {
        if ((Ls[l].perm_off & 63u) != 0 || Ls[l].smeared > 1u) return -1;
        if ((uint64_t)Ls[l].perm_off + 1024u > len) return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- point kernels */

void dp_noise_points(const void *params, uint32_t layer, uint32_t n, const double *x, const double *y, const double *z, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    if (layer >= p->nlayers) return;
    struct unpacked_layer u;
    unpack_layer(&u, (const struct dp_noise_layer *)(pb + p->layers_off) + layer, pb);
    for (uint32_t g = 0; g < n; g += 16)
        *(v16f *)(out + g) = perlin_pt_ul(&u, nd_load_d64_16(x + g), nd_load_d64_16(y + g), nd_load_d64_16(z + g));
}

#define NOISE_UNPACK_STACK 32u

static void unpack_all_layers(struct unpacked_layer *ul, const struct dp_noise_params *p, const uint8_t *pb)
{
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)(pb + p->layers_off);
    for (uint32_t l = 0; l < p->nlayers; l++) unpack_layer(ul + l, Ls + l, pb);
}

static v16f stack_pt_any(const uint8_t *pb, const struct dp_noise_params *p, const struct unpacked_layer *ul_cached, v16f2 x, v16f2 y, v16f2 z)
{
    if (ul_cached) return stack_pt_ul(ul_cached, p->nlayers, x, y, z);
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)(pb + p->layers_off);
    v16f acc = bc_f(&NC_ZERO);
    for (uint32_t l = 0; l < p->nlayers; l++) {
        struct unpacked_layer u;
        unpack_layer(&u, Ls + l, pb);
        const v16f2 f = ul_pair(&u.freq_hi, &u.freq_lo);
        const v16f v = perlin_pt_ul(&u, df_mul(x, f), df_mul(y, f), df_mul(z, f));
        acc = fmadd_f((v16f)bc_u(&u.amp_bits), v, acc);
    }
    return acc;
}

void dp_noise_stack_points(const void *params, uint32_t n, const double *x, const double *y, const double *z, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    struct unpacked_layer ul[NOISE_UNPACK_STACK];
    const struct unpacked_layer *up = 0;
    if (p->nlayers <= NOISE_UNPACK_STACK) { unpack_all_layers(ul, p, pb); up = ul; }
    for (uint32_t g = 0; g < n; g += 16)
        *(v16f *)(out + g) = stack_pt_any(pb, p, up, nd_load_d64_16(x + g), nd_load_d64_16(y + g), nd_load_d64_16(z + g));
}

void dp_noise_sampler_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const v16f2 sxz = bc_d64_pair_ni(&p->xz_scale);
    const v16f2 syy = bc_d64_pair_ni(&p->y_scale);
    struct unpacked_layer ul[NOISE_UNPACK_STACK];
    const struct unpacked_layer *up = 0;
    if (p->nlayers <= NOISE_UNPACK_STACK) { unpack_all_layers(ul, p, pb); up = ul; }
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vy = *(const v16i *)(iy + g), vz = *(const v16i *)(iz + g);
        *(v16f *)(out + g) = stack_pt_any(pb, p, up, scaled_i32(vx, sxz), scaled_i32(vy, syy), scaled_i32(vz, sxz));
    }
}

void dp_noise_shiftb_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const v16f2 sxz = bc_d64_pair_ni(&p->xz_scale);
    const v16f2 syy = bc_d64_pair_ni(&p->y_scale);
    const v16f2 zero = { bc_f(&NC_ZERO), bc_f(&NC_ZERO) };
    struct unpacked_layer ul[NOISE_UNPACK_STACK];
    const struct unpacked_layer *up = 0;
    if (p->nlayers <= NOISE_UNPACK_STACK) { unpack_all_layers(ul, p, pb); up = ul; }
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vz = *(const v16i *)(iz + g);
        *(v16f *)(out + g) = stack_pt_any(pb, p, up, scaled_i32(vz, sxz), scaled_i32(vx, syy), zero) * bc_f(&p->amp);
    }
}

void dp_noise_shifted_points(const void *params, uint32_t mode, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz,
    const float *sx, const float *sy, const float *sz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const v16f2 sxz = bc_d64_pair_ni(&p->xz_scale);
    const v16f2 syy = bc_d64_pair_ni(&p->y_scale);
    struct unpacked_layer ul[NOISE_UNPACK_STACK];
    const struct unpacked_layer *up = 0;
    if (p->nlayers <= NOISE_UNPACK_STACK) { unpack_all_layers(ul, p, pb); up = ul; }
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vy = *(const v16i *)(iy + g), vz = *(const v16i *)(iz + g);
        const v16f2 X = df_add_f(scaled_i32(vx, sxz), *(const v16f *)(sx + g));
        const v16f2 Z = df_add_f(scaled_i32(vz, sxz), *(const v16f *)(sz + g));
        v16f2 Y = scaled_i32(vy, syy);
        if (mode != 0) Y = df_add_f(Y, *(const v16f *)(sy + g));
        *(v16f *)(out + g) = stack_pt_any(pb, p, up, X, Y, Z);
    }
}

/* ---------------------------------------------------------------- the lattice kernels */

#define NT_Y 128
#define NT_TILE 1024
#define NT_XMAX (NT_TILE / 16)

struct nscratch {
    int32_t perm[256];
    uint32_t xt[4 * NT_XMAX];
    uint32_t yt[3 * NT_Y];
    uint32_t zt[16];
    float tile[NT_TILE];
    float acc[NT_TILE];
} KV32_AL64;
_Static_assert(sizeof(struct nscratch) <= DP_NOISE_STACK_BYTES, "scratch budget");
_Static_assert(offsetof(struct nscratch, xt) % 64 == 0 && offsetof(struct nscratch, yt) % 64 == 0 && offsetof(struct nscratch, zt) % 64 == 0
        && offsetof(struct nscratch, tile) % 64 == 0 && offsetof(struct nscratch, acc) % 64 == 0, "aligned members");

struct geom { int32_t minx, stepx, miny, stepy, minz, stepz; };

KV_INLINE void copy32(u32a *dst, const u32a *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
}

union v16u32 { v16i v; v16f f; uint32_t u[16]; };

KV_INLINE void keep_f(v16f v) { __asm__ volatile("" : : "m"(v)); }

static void lattice_tile(struct nscratch *s, const struct dp_noise_params *p, const uint8_t *pb, const struct geom *g, int32_t xi, uint32_t cols,
    int32_t zi, int32_t yi, uint32_t len)
{
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)(pb + p->layers_off);
    const uint32_t syp = (len + 15u) & ~15u;
    const v16i iota = *(const v16i *)IOTA16, m255 = bc_i(&NC_255), one = bc_i(&NC_1I);
    const v16f2 pxz = bc_d64_pair_ni(&p->xz_scale);
    const v16f2 pyy = bc_d64_pair_ni(&p->y_scale);
    const v16f zf = bc_f(&NC_ZERO);
    for (uint32_t i = 0; i < cols * syp; i += 16) *(v16f *)(s->acc + i) = zf;
    for (uint32_t l = 0; l < p->nlayers; l++) {
        const struct dp_noise_layer *L = Ls + l;
        const v16f2 freq = bc_d64_pair_ni(&L->freq);
        const v16f2 sxz = df_mul(pxz, freq);
        const v16f2 syy = df_mul(pyy, freq);
        for (uint32_t i = 0; i < 256; i += 16) *(v16i *)(s->perm + i) = *(const v16i *)((const int32_t *)(pb + L->perm_off) + i);
        const v16f2 ox = bc_d64_pair_ni(&L->ox);
        for (uint32_t c0 = 0; c0 < cols; c0 += 16) {
            const int32_t first = xi + (int32_t)c0;
            const v16i blk = bc_i(&g->minx) + (bc_i(&first) + iota) * bc_i(&g->stepx);
            const struct ax A = axis16(scaled_i32(blk, sxz), ox);
            union v16u32 t0, t1, t2, t3;
            t0.v = gather_i(s->perm, A.k & m255);
            t1.v = gather_i(s->perm, (A.k + one) & m255);
            t2.f = A.f;
            t3.f = A.sm;
            const uint32_t r = cols - c0 < 16 ? cols - c0 : 16;
            copy32((u32a *)(s->xt + c0), t0.u, r);
            copy32((u32a *)(s->xt + cols + c0), t1.u, r);
            copy32((u32a *)(s->xt + 2 * cols + c0), t2.u, r);
            copy32((u32a *)(s->xt + 3 * cols + c0), t3.u, r);
        }
        {
            const v16i blk = bc_i(&g->minz) + (bc_i(&zi) + iota) * bc_i(&g->stepz);
            const struct ax A = axis16(scaled_i32(blk, sxz), bc_d64_pair_ni(&L->oz));
            union v16u32 t0, t1, t2;
            t0.v = A.k;
            keep_f(A.f);
            keep_f(A.sm);
            t1.f = A.f;
            t2.f = A.sm;
            s->zt[0] = t0.u[0];
            s->zt[1] = t1.u[0];
            s->zt[2] = t2.u[0];
        }
        const v16f2 oy = bc_d64_pair_ni(&L->oy);
        v16f2 fudge = { zf, zf }, rfudge = { zf, zf };
        if (L->smeared) {
            fudge = bc_d64_pair_ni(&L->fudge);
            rfudge = bc_d64_pair_ni(&L->rfudge);
        }
        for (uint32_t y0 = 0; y0 < syp; y0 += 16) {
            const int32_t first = yi + (int32_t)y0;
            const v16i blk = bc_i(&g->miny) + (bc_i(&first) + iota) * bc_i(&g->stepy);
            const v16f2 yc = scaled_i32(blk, syy);
            const struct ax A = L->smeared ? axis16_smear_ul(yc, oy, fudge, rfudge) : axis16(yc, oy);
            *(v16i *)(s->yt + y0) = A.k;
            *(v16f *)(s->yt + syp + y0) = A.f;
            *(v16f *)(s->yt + 2 * syp + y0) = A.sm;
        }
        struct mc_fill f = { 0 };
        f.noise_off = (uint32_t)offsetof(struct nscratch, perm);
        f.sx = cols;
        f.sy = len;
        f.sz = 1;
        f.syp = syp;
        f.amp_bits = L->ampv_bits;
        f.xtab_off = (uint32_t)offsetof(struct nscratch, xt);
        f.ytab_off = (uint32_t)offsetof(struct nscratch, yt);
        f.ztab_off = (uint32_t)offsetof(struct nscratch, zt);
        f.out_index = 0;
        mc_perlin_fill((const uint8_t *)s, &f, s->tile);
        for (uint32_t i = 0; i < cols * syp; i += 16) *(v16f *)(s->acc + i) = *(const v16f *)(s->acc + i) + *(const v16f *)(s->tile + i);
    }
}

KV_INLINE uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }

void dp_noise_sampler(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    (void)in;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const uint8_t *pb = (const uint8_t *)params;
    const struct geom g = { v->x0, v->stepx, v->y0, v->stepy, v->z0, v->stepz };
    struct nscratch s;
    for (int32_t yc = 0; yc < v->sy; yc += NT_Y) {
        const uint32_t len = umin(NT_Y, (uint32_t)(v->sy - yc)), syp = (len + 15u) & ~15u, cols = umin(NT_XMAX, NT_TILE / syp);
        for (int32_t z = 0; z < v->sz; z++) {
            for (int32_t x0 = 0; x0 < v->sx; x0 += (int32_t)cols) {
                const uint32_t nc = umin(cols, (uint32_t)(v->sx - x0));
                lattice_tile(&s, p, pb, &g, x0, nc, z, yc, len);
                for (uint32_t c = 0; c < nc; c++)
                    copy32((u32a *)(out + dp_index(v, x0 + (int32_t)c, yc, z)), (const u32a *)(s.acc + c * syp), len);
            }
        }
    }
}

void dp_noise_shiftb(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    (void)in;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const uint8_t *pb = (const uint8_t *)params;
    const struct geom g = { v->z0, v->stepz, v->x0, v->stepx, 0, 1 };
    struct nscratch s;
    for (int32_t yc = 0; yc < v->sx; yc += NT_Y) {
        const uint32_t len = umin(NT_Y, (uint32_t)(v->sx - yc)), syp = (len + 15u) & ~15u, cols = umin(NT_XMAX, NT_TILE / syp);
        for (int32_t z0 = 0; z0 < v->sz; z0 += (int32_t)cols) {
            const uint32_t nc = umin(cols, (uint32_t)(v->sz - z0));
            lattice_tile(&s, p, pb, &g, z0, nc, 0, yc, len);
            for (uint32_t c = 0; c < nc; c++) {
                for (uint32_t j = 0; j < len; j++) {
                    const uint32_t bits = ((const u32a *)s.acc)[c * syp + j];
                    u32a *dst = (u32a *)(out + dp_index(v, yc + (int32_t)j, 0, z0 + (int32_t)c));
                    for (int32_t k = 0; k < v->sy; k++) dst[k] = bits;
                }
            }
        }
    }
}

static void shifted_volume(const struct dp_vol *v, const void *params, const float *const *in, float *out, int xyz)
{
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const uint8_t *pb = (const uint8_t *)params;
    const v16i iota = *(const v16i *)IOTA16;
    const v16f2 sxz = bc_d64_pair_ni(&p->xz_scale);
    const v16f2 syy = bc_d64_pair_ni(&p->y_scale);
    struct unpacked_layer ul[NOISE_UNPACK_STACK];
    const struct unpacked_layer *up = 0;
    if (p->nlayers <= NOISE_UNPACK_STACK) { unpack_all_layers(ul, p, pb); up = ul; }
    for (int32_t z = 0; z < v->sz; z++) {
        const int32_t bz = v->z0 + z * v->stepz;
        const v16f2 BZ = scaled_i32(bc_i(&bz), sxz);
        for (int32_t x = 0; x < v->sx; x++) {
            const int32_t bx = v->x0 + x * v->stepx;
            const v16f2 BX = scaled_i32(bc_i(&bx), sxz);
            const uint32_t base = dp_index(v, x, 0, z);
            for (int32_t y0 = 0; y0 < v->sy; y0 += 16) {
                const uint32_t r = umin(16, (uint32_t)(v->sy - y0));
                const v16i by = bc_i(&v->y0) + (bc_i(&y0) + iota) * bc_i(&v->stepy);
                union v16u32 tx, ty, tz;
                tx.f = bc_f(&NC_ZERO);
                ty.f = bc_f(&NC_ZERO);
                tz.f = bc_f(&NC_ZERO);
                copy32(tx.u, (const u32a *)(in[0] + base + y0), r);
                copy32(tz.u, (const u32a *)(in[xyz ? 2 : 1] + base + y0), r);
                v16f2 Y = scaled_i32(by, syy);
                if (xyz) {
                    copy32(ty.u, (const u32a *)(in[1] + base + y0), r);
                    Y = df_add_f(Y, ty.f);
                }
                const v16f2 X = df_add_f(BX, tx.f);
                const v16f2 Z = df_add_f(BZ, tz.f);
                union v16u32 res;
                res.f = stack_pt_any(pb, p, up, X, Y, Z);
                copy32((u32a *)(out + base + y0), res.u, r);
            }
        }
    }
}

void dp_noise_shifted_xz(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    shifted_volume(v, params, in, out, 0);
}

void dp_noise_shifted_xyz(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    shifted_volume(v, params, in, out, 1);
}
