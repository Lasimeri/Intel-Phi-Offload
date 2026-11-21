/* noise.c: the noise samplers of Minecraft 26.3 (front `noise`), one source for the host (clang) and the
 * card (Intel-Phi-LLVM clang, -DKNCV_CARD), written on kncv.h and noise_knc.h. What each kernel
 * reproduces and why it is shaped so: docs/fronts/noise.md. The double precision coordinate work of the
 * game (multiply, wrap, add the offset, floor, subtract, round to float) runs in float64 lanes; the
 * gradient and blend arithmetic runs in float32 lanes, in the bytecode's order, with no fused multiply
 * add (the one fma is the division of the smeared noise, see div_fudge). There is no scalar float or
 * double variable in this file: every float64 value is a v8d, every constant a broadcast from memory.
 *
 * The lattice kernels build the game's per-axis tables on the card (what the host does in
 * card/FillBlock.java today) and hand each tile to the proven fill kernel mc_perlin_fill
 * (src/card/mcperlin.c, request kind 48); the point kernels evaluate 16 independent points a register. */
#include "noise.h"
#include "noise_knc.h"
#include "mcperlin.h"
#include <stddef.h>

typedef uint32_t __attribute__((may_alias)) u32a;

/* ---------------------------------------------------------------- constants, always read from memory */
static const double NC_H = 0x1.fffffffffffffp+23;  /* GradientNoise.HALF_ROUND_OFF = Math.nextDown(16777216.0) */
static const double NC_NH = -0x1.fffffffffffffp+23;
static const double NC_RM = 0x1p-25;               /* 1 / 33554432.0, exact */
static const double NC_M = 33554432.0;
static const double NC_HALF = 0.5;
static const double NC_ZERO = 0.0;
static const double NC_EPS = 1.0000000116860974E-7; /* (double)1.0E-7f */
static const float NC_6 = 6.0f, NC_15 = 15.0f, NC_10 = 10.0f, NC_1 = 1.0f;
static const int32_t NC_255 = 255, NC_15I = 15, NC_1I = 1;
static const int32_t IOTA16[16] __attribute__((aligned(64))) = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
/* GradientNoise.GRADIENT of 26.3, component by component */
static const float GX[16] __attribute__((aligned(64))) = { 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 };
static const float GY[16] __attribute__((aligned(64))) = { 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 };
static const float GZ[16] __attribute__((aligned(64))) = { 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 };

/* ---------------------------------------------------------------- double precision axis work */

/* GradientNoise.wrap: d inside [-H, H) is unchanged, else d - Math.floor(d / 33554432.0 + 0.5) * 33554432.0.
 * d / 2^25 is d * 2^-25 exactly. The floor goes through int32, so it needs |d| < 2^56 (the game's inputs are far below). */
KV_INLINE v8d wrap8(v8d d)
{
    const dmask in = nd_and(nd_le(nd_bc(&NC_NH), d), nd_lt(d, nd_bc(&NC_H)));
    const v8d q = d * nd_bc(&NC_RM) + nd_bc(&NC_HALF);
    const v8d w = d - nd_cvt_i(nd_floor_i(q)) * nd_bc(&NC_M);
    return nd_sel(in, d, w);
}

/* Mth.smoothstep: ((t*t)*t) * ((t*((t*6)-15))+10), every operation a rounded float operation */
KV_INLINE v16f smooth16(v16f t)
{
    return ((t * t) * t) * ((t * ((t * bc_f(&NC_6)) - bc_f(&NC_15))) + bc_f(&NC_10));
}

struct ax { v16i k; v16f f; v16f sm; }; /* floor, (float) fraction, smoothstep of it, sixteen lanes */

/* one axis, two halves of eight coordinates (already multiplied by their scales): wrap, add the offset, floor, fraction */
KV_INLINE struct ax axis16(v8d c0, v8d c1, v8d off)
{
    const v8d v0 = wrap8(c0) + off, v1 = wrap8(c1) + off;
    const v16i k0 = nd_floor_i(v0), k1 = nd_floor_i(v1);
    struct ax a;
    a.k = nd_join_i(k0, k1);
    a.f = nd_join_f(nd_to_f(v0 - nd_cvt_i(k0)), nd_to_f(v1 - nd_cvt_i(k1)));
    a.sm = smooth16(a.f);
    return a;
}

/* t / fudgeYScale correctly rounded without a divide: y = RN(1 / b) from the host, q0 = RN(t * y), the exact residual
 * r = t - b * q0 by one fma, q = RN(q0 + r * y) (Markstein); proven against the game's division by the gates */
KV_INLINE v8d div_fudge(v8d t, const struct dp_noise_layer *L)
{
    const v8d y = nd_bc(&L->rfudge);
    const v8d q0 = t * y;
    return nd_fma(nd_fma(nd_bc(&L->nfudge), q0, t), y, q0);
}

/* the y axis of a SmearedPerlinNoise: in is the coordinate before the wrap; f is the float of (fraction - fudge), sm the
 * smoothstep of the plain float fraction (SmearedPerlinNoise.computeFudgeY and sampleAndLerp's fourth argument) */
KV_INLINE struct ax axis16_smear(v8d c0, v8d c1, v8d off, const struct dp_noise_layer *L)
{
    const v8d zero = nd_bc(&NC_ZERO), eps = nd_bc(&NC_EPS), fudge = nd_bc(&L->fudge);
    const v8d v0 = wrap8(c0) + off, v1 = wrap8(c1) + off;
    const v16i k0 = nd_floor_i(v0), k1 = nd_floor_i(v1);
    const v8d fr0 = v0 - nd_cvt_i(k0), fr1 = v1 - nd_cvt_i(k1);
    const v8d t0 = nd_sel(nd_and(nd_le(zero, c0), nd_lt(c0, fr0)), c0, fr0);
    const v8d t1 = nd_sel(nd_and(nd_le(zero, c1), nd_lt(c1, fr1)), c1, fr1);
    const v8d g0 = nd_cvt_i(nd_floor_i(div_fudge(t0, L) + eps)) * fudge;
    const v8d g1 = nd_cvt_i(nd_floor_i(div_fudge(t1, L) + eps)) * fudge;
    struct ax a;
    a.k = nd_join_i(k0, k1);
    a.f = nd_join_f(nd_to_f(fr0 - g0), nd_to_f(fr1 - g1));
    a.sm = smooth16(nd_join_f(nd_to_f(fr0), nd_to_f(fr1)));
    return a;
}

KV_INLINE struct ax axis_y(v8d c0, v8d c1, const struct dp_noise_layer *L)
{
    const v8d off = nd_bc(&L->oy);
    return L->smeared ? axis16_smear(c0, c1, off, L) : axis16(c0, c1, off);
}

/* ---------------------------------------------------------------- the point form: PerlinNoise.sampleAndLerp */

KV_INLINE v16f lerp(v16f a, v16f b, v16f c) { return b + a * (c - b); } /* Mth.lerp(a, b, c) = b + a * (c - b) */

/* GRADIENT[permute(perm + kz) & 15].dot(a, b, c) = ((x * a) + (y * b)) + (z * c): the point order, not the lattice's dotXz order */
KV_INLINE v16f grad_pt(const int32_t *P, v16i perm, v16i kz, v16f a, v16f b, v16f c)
{
    const v16i h = gather_i(P, (perm + kz) & bc_i(&NC_255)) & bc_i(&NC_15I);
    return ((nd_pick(GX, h) * a) + (nd_pick(GY, h) * b)) + (nd_pick(GZ, h) * c);
}

/* PerlinNoise.get(x, y, z) of one layer (Smeared when the layer says so) for 16 points; coordinates as the game passes them in */
static v16f perlin_pt(const int32_t *P, const struct dp_noise_layer *L, v8d x0, v8d x1, v8d y0, v8d y1, v8d z0, v8d z1)
{
    const v16i m255 = bc_i(&NC_255), one = bc_i(&NC_1I);
    const v16f onef = bc_f(&NC_1);
    const struct ax X = axis16(x0, x1, nd_bc(&L->ox)), Z = axis16(z0, z1, nd_bc(&L->oz)), Y = axis_y(y0, y1, L);
    const v16i p0 = gather_i(P, X.k & m255), p1 = gather_i(P, (X.k + one) & m255);
    const v16i a = gather_i(P, (p0 + Y.k) & m255), b = gather_i(P, ((p0 + Y.k) + one) & m255);
    const v16i c = gather_i(P, (p1 + Y.k) & m255), d = gather_i(P, ((p1 + Y.k) + one) & m255);
    const v16i kz1 = Z.k + one;
    const v16f fx1 = X.f - onef, fy1 = Y.f - onef, fz1 = Z.f - onef;
    const v16f d000 = grad_pt(P, a, Z.k, X.f, Y.f, Z.f), d100 = grad_pt(P, c, Z.k, fx1, Y.f, Z.f);
    const v16f d010 = grad_pt(P, b, Z.k, X.f, fy1, Z.f), d110 = grad_pt(P, d, Z.k, fx1, fy1, Z.f);
    const v16f d001 = grad_pt(P, a, kz1, X.f, Y.f, fz1), d101 = grad_pt(P, c, kz1, fx1, Y.f, fz1);
    const v16f d011 = grad_pt(P, b, kz1, X.f, fy1, fz1), d111 = grad_pt(P, d, kz1, fx1, fy1, fz1);
    /* Mth.lerp3(sx, sy, sz, ...) with the weights smoothstep(fx), smoothstep(fyBlend), smoothstep(fz) */
    const v16f lo = lerp(Y.sm, lerp(X.sm, d000, d100), lerp(X.sm, d010, d110));
    const v16f hi = lerp(Y.sm, lerp(X.sm, d001, d101), lerp(X.sm, d011, d111));
    return lerp(Z.sm, lo, hi);
}

/* NoiseStack.get(x, y, z) for 16 points: acc = acc + amplitude * layer.noise.get(x * f, y * f, z * f), layers in order */
static v16f stack_pt(const uint8_t *pb, const struct dp_noise_params *p, v8d x0, v8d x1, v8d y0, v8d y1, v8d z0, v8d z1)
{
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)(pb + p->layers_off);
    v16f acc = (v16f){ 0 };
    for (uint32_t l = 0; l < p->nlayers; l++) {
        const struct dp_noise_layer *L = Ls + l;
        const v8d f = nd_bc(&L->freq);
        const v16f v = perlin_pt((const int32_t *)(pb + L->perm_off), L, x0 * f, x1 * f, y0 * f, y1 * f, z0 * f, z1 * f);
        acc = acc + bc_f(&L->amp) * v;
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
    const struct dp_noise_layer *L = (const struct dp_noise_layer *)(pb + p->layers_off) + layer;
    const int32_t *P = (const int32_t *)(pb + L->perm_off);
    for (uint32_t g = 0; g < n; g += 16)
        *(v16f *)(out + g) = perlin_pt(P, L, *(const v8d *)(x + g), *(const v8d *)(x + g + 8), *(const v8d *)(y + g), *(const v8d *)(y + g + 8),
            *(const v8d *)(z + g), *(const v8d *)(z + g + 8));
}

void dp_noise_stack_points(const void *params, uint32_t n, const double *x, const double *y, const double *z, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    for (uint32_t g = 0; g < n; g += 16)
        *(v16f *)(out + g) = stack_pt(pb, p, *(const v8d *)(x + g), *(const v8d *)(x + g + 8), *(const v8d *)(y + g), *(const v8d *)(y + g + 8),
            *(const v8d *)(z + g), *(const v8d *)(z + g + 8));
}

/* (double)i * scale for the low and the high half of sixteen ints */
KV_INLINE v8d scaled_lo(v16i i, const double *scale) { return nd_cvt_i(i) * nd_bc(scale); }
KV_INLINE v8d scaled_hi(v16i i, const double *scale) { return nd_cvt_i(nd_hi_i(i)) * nd_bc(scale); }

void dp_noise_sampler_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vy = *(const v16i *)(iy + g), vz = *(const v16i *)(iz + g);
        *(v16f *)(out + g) = stack_pt(pb, p, scaled_lo(vx, &p->xz_scale), scaled_hi(vx, &p->xz_scale), scaled_lo(vy, &p->y_scale),
            scaled_hi(vy, &p->y_scale), scaled_lo(vz, &p->xz_scale), scaled_hi(vz, &p->xz_scale));
    }
}

/* ShiftB$1.sampleValue: noise.get((double)iz * 0.25, (double)ix * 0.25, 0.0) * 4.0f; the scales and the 4.0f are the params' */
void dp_noise_shiftb_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const v8d zero = nd_bc(&NC_ZERO);
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vz = *(const v16i *)(iz + g);
        *(v16f *)(out + g) = stack_pt(pb, p, scaled_lo(vz, &p->xz_scale), scaled_hi(vz, &p->xz_scale), scaled_lo(vx, &p->y_scale),
                                 scaled_hi(vx, &p->y_scale), zero, zero) * bc_f(&p->amp);
    }
}

void dp_noise_shifted_points(const void *params, uint32_t mode, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz,
    const float *sx, const float *sy, const float *sz, float *out)
{
    const uint8_t *pb = (const uint8_t *)params;
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    for (uint32_t g = 0; g < n; g += 16) {
        const v16i vx = *(const v16i *)(ix + g), vy = *(const v16i *)(iy + g), vz = *(const v16i *)(iz + g);
        const v16f hx = *(const v16f *)(sx + g), hz = *(const v16f *)(sz + g);
        const v8d x0 = scaled_lo(vx, &p->xz_scale) + nd_from_f(hx), x1 = scaled_hi(vx, &p->xz_scale) + nd_from_f(nd_hi_f(hx));
        const v8d z0 = scaled_lo(vz, &p->xz_scale) + nd_from_f(hz), z1 = scaled_hi(vz, &p->xz_scale) + nd_from_f(nd_hi_f(hz));
        v8d y0 = scaled_lo(vy, &p->y_scale), y1 = scaled_hi(vy, &p->y_scale);
        if (mode != 0) {
            const v16f hy = *(const v16f *)(sy + g);
            y0 = y0 + nd_from_f(hy);
            y1 = y1 + nd_from_f(nd_hi_f(hy));
        }
        *(v16f *)(out + g) = stack_pt(pb, p, x0, x1, y0, y1, z0, z1);
    }
}

/* ---------------------------------------------------------------- the lattice kernels */

#define NT_Y 128                 /* y entries a tile covers (a multiple of 16) */
#define NT_TILE 1024             /* floats of a tile */
#define NT_XMAX (NT_TILE / 16)   /* columns of a tile at most */

struct nscratch {                /* what a lattice kernel keeps on the caller's stack: DP_NOISE_STACK_BYTES */
    int32_t perm[256];
    uint32_t xt[4 * NT_XMAX];    /* p0, p1, fx, smooth(fx), each `cols` long */
    uint32_t yt[3 * NT_Y];       /* ky, fy, smooth(fy), each `syp` long */
    uint32_t zt[16];             /* kz, fz, smooth(fz) of one row */
    float tile[NT_TILE];
    float acc[NT_TILE];
} __attribute__((aligned(64)));
_Static_assert(sizeof(struct nscratch) <= DP_NOISE_STACK_BYTES, "scratch budget");
_Static_assert(offsetof(struct nscratch, xt) % 64 == 0 && offsetof(struct nscratch, yt) % 64 == 0 && offsetof(struct nscratch, zt) % 64 == 0
        && offsetof(struct nscratch, tile) % 64 == 0 && offsetof(struct nscratch, acc) % 64 == 0, "aligned members");

struct geom { int32_t minx, stepx, miny, stepy, minz, stepz; };

KV_INLINE void copy32(u32a *dst, const u32a *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
}

union v16u32 { v16i v; v16f f; uint32_t u[16]; };

/* forces a vector to exist in full in memory: without it the optimizer, seeing only lane 0 used, narrows the vector arithmetic to a
 * scalar float chain (x87 on the card) */
KV_INLINE void keep_f(v16f v) { __asm__ volatile("" : : "m"(v)); }

/* One tile: `cols` columns of the volume starting at x index xi, row zi, `len` y entries from y index yi, summed over all layers
 * into s->acc (column c at c * syp), the way the game's buffer accumulates: acc = acc + (amp' * value), layer by layer. */
static void lattice_tile(struct nscratch *s, const struct dp_noise_params *p, const uint8_t *pb, const struct geom *g, int32_t xi, uint32_t cols,
    int32_t zi, int32_t yi, uint32_t len)
{
    const struct dp_noise_layer *Ls = (const struct dp_noise_layer *)(pb + p->layers_off);
    const uint32_t syp = (len + 15u) & ~15u;
    const v16i iota = *(const v16i *)IOTA16, m255 = bc_i(&NC_255), one = bc_i(&NC_1I);
    for (uint32_t i = 0; i < cols * syp; i += 16) *(v16f *)(s->acc + i) = (v16f){ 0 };
    for (uint32_t l = 0; l < p->nlayers; l++) {
        const struct dp_noise_layer *L = Ls + l;
        const v8d freq = nd_bc(&L->freq);
        const v8d sxz = nd_bc(&p->xz_scale) * freq, syy = nd_bc(&p->y_scale) * freq; /* sXZ * f, sY * f: the scale product comes first */
        for (uint32_t i = 0; i < 256; i += 16) *(v16i *)(s->perm + i) = *(const v16i *)((const int32_t *)(pb + L->perm_off) + i);
        /* x table: p0 = permute(kx), p1 = permute(kx + 1), fx, smoothstep(fx) */
        for (uint32_t c0 = 0; c0 < cols; c0 += 16) {
            const int32_t first = xi + (int32_t)c0;
            const v16i blk = bc_i(&g->minx) + (bc_i(&first) + iota) * bc_i(&g->stepx);
            const struct ax A = axis16(nd_cvt_i(blk) * sxz, nd_cvt_i(nd_hi_i(blk)) * sxz, nd_bc(&L->ox));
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
        /* z table: one row, raw kz, fz, smoothstep(fz) */
        {
            const v16i blk = bc_i(&g->minz) + (bc_i(&zi) + iota) * bc_i(&g->stepz);
            const struct ax A = axis16(nd_cvt_i(blk) * sxz, nd_cvt_i(nd_hi_i(blk)) * sxz, nd_bc(&L->oz));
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
        /* y table: ky, fy (the smeared one for a smeared noise), smoothstep of the plain fraction */
        for (uint32_t y0 = 0; y0 < syp; y0 += 16) {
            const int32_t first = yi + (int32_t)y0;
            const v16i blk = bc_i(&g->miny) + (bc_i(&first) + iota) * bc_i(&g->stepy);
            const struct ax A = axis_y(nd_cvt_i(blk) * syy, nd_cvt_i(nd_hi_i(blk)) * syy, L);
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

/* NoiseFunction$Sampler.sampleVolume: buf.fill(0), then every layer added in order */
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

/* ShiftNoiseFunction$ShiftB$1.sampleVolume: a 2-D lattice (sizeX' = sizeZ, sizeY' = sizeX, sizeZ' = 1, x' = block z, y' = block x, z' = 0)
 * whose value is broadcast over y. The params carry the scales 0.25 and amp 4.0f. */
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

/* ShiftedXz / ShiftedXyz sampleVolume: X = (double)blockX * xzScale + (double)shiftX[i] and so on, buf[i] = noise.get(X, Y, Z) */
static void shifted_volume(const struct dp_vol *v, const void *params, const float *const *in, float *out, int xyz)
{
    const struct dp_noise_params *p = (const struct dp_noise_params *)params;
    const uint8_t *pb = (const uint8_t *)params;
    const v16i iota = *(const v16i *)IOTA16;
    for (int32_t z = 0; z < v->sz; z++) {
        const int32_t bz = v->z0 + z * v->stepz;
        const v8d BZ = nd_cvt_i(bc_i(&bz)) * nd_bc(&p->xz_scale);
        for (int32_t x = 0; x < v->sx; x++) {
            const int32_t bx = v->x0 + x * v->stepx;
            const v8d BX = nd_cvt_i(bc_i(&bx)) * nd_bc(&p->xz_scale);
            const uint32_t base = dp_index(v, x, 0, z);
            for (int32_t y0 = 0; y0 < v->sy; y0 += 16) {
                const uint32_t r = umin(16, (uint32_t)(v->sy - y0));
                const v16i by = bc_i(&v->y0) + (bc_i(&y0) + iota) * bc_i(&v->stepy);
                union v16u32 tx, ty, tz;
                tx.f = (v16f){ 0 };
                ty.f = (v16f){ 0 };
                tz.f = (v16f){ 0 };
                copy32(tx.u, (const u32a *)(in[0] + base + y0), r);
                copy32(tz.u, (const u32a *)(in[xyz ? 2 : 1] + base + y0), r);
                v8d Y0 = nd_cvt_i(by) * nd_bc(&p->y_scale), Y1 = nd_cvt_i(nd_hi_i(by)) * nd_bc(&p->y_scale);
                if (xyz) {
                    copy32(ty.u, (const u32a *)(in[1] + base + y0), r);
                    Y0 = Y0 + nd_from_f(ty.f);
                    Y1 = Y1 + nd_from_f(nd_hi_f(ty.f));
                }
                const v8d X0 = BX + nd_from_f(tx.f), X1 = BX + nd_from_f(nd_hi_f(tx.f));
                const v8d Z0 = BZ + nd_from_f(tz.f), Z1 = BZ + nd_from_f(nd_hi_f(tz.f));
                union v16u32 res;
                res.f = stack_pt(pb, p, X0, X1, Y0, Y1, Z0, Z1);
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
