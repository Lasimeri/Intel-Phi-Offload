/* interp.c: the geometry kernels of the density program, one source for the host (clang) and the card.
 * See interp.h for the contracts and docs/fronts/interp.md for the decode of every game routine.
 * Built on kncv.h only. There is no scalar float variable in this file: floats live in vector
 * registers or in memory and meet the scalar side only as int32 bit patterns (i32a copies).
 *
 * Techniques, each measured against the plain form in docs/fronts/interp.md or stated as unmeasured:
 *   - float32 square root with no sqrt instruction: an integer digit recurrence on the mantissa, 26 steps
 *     over 16 lanes, correctly rounded (equal to Java's (float)Math.sqrt((double)x), checked over all 2^32 patterns);
 *   - the lane position tracker: the (x, y, z) of 16 consecutive buffer indices advanced by 16 with mask
 *     selects and no division, for any sy including sy < 16;
 *   - the interpolation runs 16 columns (x) in the lanes, so the game's accumulated y chain (value, value + step,
 *     value + step + step, each addition rounded) is reproduced exactly: a closed form would differ in the last bit. */
#include "interp.h"
#include "kncv.h"

typedef int32_t __attribute__((may_alias)) i32a;

#define NAN_BITS 0x7FC00000

KV_INLINE v16i splat(int32_t s) { return bc_i(&s); }
KV_INLINE v16f cvt_if(v16i i) { return __builtin_convertvector(i, v16f); }
KV_INLINE v16f ld_f(const float *p) { return *(const v16f *)p; }
KV_INLINE v16i ld_i(const int32_t *p) { return *(const v16i *)p; }
KV_INLINE int32_t imin(int32_t a, int32_t b) { return a < b ? a : b; }
KV_INLINE int32_t imax(int32_t a, int32_t b) { return a > b ? a : b; }
KV_INLINE uint32_t pad16(uint32_t n) { return (n + 15u) & ~15u; }

/* Math.floorDiv and Math.floorMod for a positive divisor */
KV_INLINE int32_t fdiv_p(int32_t a, int32_t b) { int32_t q = a / b; return q - ((a % b) < 0); }
KV_INLINE int32_t fmod_p(int32_t a, int32_t b) { int32_t r = a % b; return r + (b & -(r < 0)); }
/* Math.floorDiv for any nonzero divisor, with Java's int wrap (MIN / -1 = MIN) */
KV_INLINE int32_t fdiv_g(int32_t a, int32_t b)
{
    if (b == -1)
        return (int32_t)(0u - (uint32_t)a);
    int32_t q = a / b;
    return q - (((a % b) != 0) & ((a ^ b) < 0));
}

KV_INLINE int vol_valid(const struct dp_vol *v)
{
    if (v->sx < 1 || v->sy < 1 || v->sz < 1 || v->stepx < 1 || v->stepy < 1 || v->stepz < 1)
        return 0;
    if (v->sx > (1 << 20) || v->sy > (1 << 20) || v->sz > (1 << 20))
        return 0;
    if (v->stepx > (1 << 20) || v->stepy > (1 << 20) || v->stepz > (1 << 20))
        return 0;
    int64_t n = (int64_t)v->sx * v->sy * v->sz;
    if (n > (1 << 28))
        return 0;
    if (v->n != (uint32_t)n || v->npad != pad16((uint32_t)n))
        return 0;
    if (v->x0 > (1 << 29) || v->x0 < -(1 << 29) || v->y0 > (1 << 29) || v->y0 < -(1 << 29) || v->z0 > (1 << 29) || v->z0 < -(1 << 29))
        return 0;
    /* the block extent sx * stepx must keep every block coordinate inside int32 */
    if ((int64_t)v->sx * v->stepx > (1 << 29) || (int64_t)v->sy * v->stepy > (1 << 29) || (int64_t)v->sz * v->stepz > (1 << 29))
        return 0;
    return 1;
}

KV_INLINE int vol_same(const struct dp_vol *a, const struct dp_vol *b)
{
    return a->sx == b->sx && a->sy == b->sy && a->sz == b->sz && a->x0 == b->x0 && a->y0 == b->y0 && a->z0 == b->z0 && a->stepx == b->stepx
        && a->stepy == b->stepy && a->stepz == b->stepz && a->n == b->n && a->npad == b->npad;
}

KV_INLINE void vol_set(struct dp_vol *v, int32_t sx, int32_t sy, int32_t sz, int32_t x0, int32_t y0, int32_t z0, int32_t stx, int32_t sty, int32_t stz)
{
    v->sx = sx; v->sy = sy; v->sz = sz; v->x0 = x0; v->y0 = y0; v->z0 = z0;
    v->stepx = stx; v->stepy = sty; v->stepz = stz;
    v->n = (uint32_t)((int64_t)sx * sy * sz);
    v->npad = pad16(v->n);
    for (int i = 0; i < 5; i++)
        v->pad[i] = 0;
}

/* out[n, npad) = 0 (the padding lanes must be written) */
KV_INLINE void zero_pad(float *out, uint32_t n, uint32_t npad)
{
    i32a *o = (i32a *)out;
    for (uint32_t i = n; i < npad; i++)
        o[i] = 0;
}

/* copy and fill runs of float bit patterns: whole registers when both ends are 64-byte aligned, int32 moves otherwise */
KV_INLINE void copy_run(float *dst, const float *src, uint32_t n)
{
    uint32_t i = 0;
    if ((((uintptr_t)dst | (uintptr_t)src) & 63u) == 0) {
        for (; i + 16 <= n; i += 16)
            *(v16f *)(dst + i) = ld_f(src + i);
    }
    i32a *d = (i32a *)dst;
    const i32a *s = (const i32a *)src;
    for (; i < n; i++)
        d[i] = s[i];
}

KV_INLINE void fill_run(float *dst, int32_t bits, uint32_t n)
{
    uint32_t i = 0;
    if (((uintptr_t)dst & 63u) == 0) {
        v16i b = splat(bits);
        for (; i + 16 <= n; i += 16)
            *(v16i *)(dst + i) = b;
    }
    i32a *d = (i32a *)dst;
    for (; i < n; i++)
        d[i] = bits;
}

/* ================================================================================================
 * float32 square root, correctly rounded. x * 2^t with M the 24-bit mantissa: sqrt = sqrt(M * 2^S) * 2^((t - S) / 2)
 * where S is 28 for even t and 27 for odd t, the radicand a 52-bit string fed two bits a step to a restoring
 * digit recurrence (26 steps, 26 root bits: 24 of mantissa, a guard bit, a round bit, and the remainder as sticky). */
static const float K_2P48 = 281474976710656.0f;
static const float K_2M24 = 5.9604644775390625e-08f;

KV_INLINE v16f sqrt_f(v16f x)
{
    v16i zero = splat(0), one = splat(1), three = splat(3);
    v16i bits = (v16i)x;
    v16i absb = bits & splat(0x7FFFFFFF);
    v16i e0 = (bits >> 23) & splat(255);
    kmask isZero = k_eq_i(absb, zero);
    kmask isSub = k_and(k_eq_i(e0, zero), k_not(isZero));
    v16f xs = sel_f(isSub, x * bc_f(&K_2P48), x);
    v16i b = (v16i)xs;
    v16i e = (b >> 23) & splat(255);
    v16i M = (b & splat(0x7FFFFF)) | splat(0x800000);
    v16i t = e - splat(150);
    v16i odd = t & one;
    v16i Mx = M << (splat(2) - odd);
    v16i rem = zero, root = zero;
    for (int j = 0; j < 26; j++) {
        v16i pair = j < 13 ? ((Mx >> splat(24 - 2 * j)) & three) : zero;
        rem = (rem << splat(2)) | pair;
        v16i trial = (root << splat(2)) | one;
        kmask ge = k_not(k_lt_i(rem, trial));
        rem = sel_i(ge, rem - trial, rem);
        root = (root << one) | sel_i(ge, one, zero);
    }
    v16i mant = root >> splat(2);
    v16i guard = (root >> one) & one;
    v16i sticky = (root & one) | sel_i(k_eq_i(rem, zero), zero, one);
    v16i up = guard & (sticky | (mant & one));
    mant = mant + up;
    v16i q = (t - splat(28) + odd) >> one;
    v16i rb = ((splat(152) + q) << splat(23)) + (mant - splat(0x800000));
    v16f r = (v16f)rb;
    r = sel_f(isSub, r * bc_f(&K_2M24), r);
    v16f nanv = (v16f)splat(NAN_BITS);
    kmask neg = k_and(k_lt_i(bits, zero), k_not(isZero));
    kmask isInfNan = k_eq_i(e0, splat(255));
    kmask posInf = k_eq_i(bits, splat(0x7F800000));
    kmask nanIn = k_and(isInfNan, k_not(posInf));
    r = sel_f(posInf, x, r);
    r = sel_f(k_or(neg, nanIn), nanv, r);
    r = sel_f(isZero, x, r);
    return r;
}

void dp_interp_sqrt_test(const float *in, float *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16)
        *(v16f *)(out + i) = sqrt_f(ld_f(in + i));
}

/* ================================================================================================
 * Mth.lerp(t, a, b) = a + t * (b - a), one rounding a step, in this order */
KV_INLINE v16f lerp_v(v16f t, v16f a, v16f b) { return a + t * (b - a); }

/* ================================================================================================
 * InterpolatedFunction$Sampler.sampleVolume */
KV_INLINE int cell_plan(const struct dp_vol *v, int32_t cxz, int32_t cy, struct dp_vol *corner)
{
    if (cxz < 1 || cxz > 4096 || cy < 1 || cy > 4096 || !vol_valid(v))
        return -1;
    if ((v->stepx == cxz || v->sx == 1) && (v->stepy == cy || v->sy == 1) && (v->stepz == cxz || v->sz == 1) && fmod_p(v->x0, cxz) == 0
        && fmod_p(v->y0, cy) == 0 && fmod_p(v->z0, cxz) == 0) {
        *corner = *v;
        return 1;
    }
    /* the block volume of the game: sx * stepx, ... points at step 1 (the same volume when every step is 1) */
    int32_t maxx = v->x0 + v->sx * v->stepx - 1, maxy = v->y0 + v->sy * v->stepy - 1, maxz = v->z0 + v->sz * v->stepz - 1;
    int32_t mincx = fdiv_p(v->x0, cxz), mincy = fdiv_p(v->y0, cy), mincz = fdiv_p(v->z0, cxz);
    int32_t ncx = fdiv_p(maxx, cxz) - mincx + 1, ncy = fdiv_p(maxy, cy) - mincy + 1, ncz = fdiv_p(maxz, cxz) - mincz + 1;
    ncx += fmod_p(maxx, cxz) != 0;
    ncy += fmod_p(maxy, cy) != 0;
    ncz += fmod_p(maxz, cxz) != 0;
    if ((int64_t)ncx * ncy * ncz > (1 << 28))
        return -1;
    vol_set(corner, ncx, ncy, ncz, mincx * cxz, mincy * cy, mincz * cxz, cxz, cy, cxz);
    return 0;
}

int dp_interp_cell_plan(const struct dp_vol *v, int32_t cxz, int32_t cy, struct dp_vol *corner) { return cell_plan(v, cxz, cy, corner); }

int dp_interp_cell_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_cell))
        return -1;
    const struct dp_interp_cell *p = (const struct dp_interp_cell *)params;
    if (p->cell_xz < 1 || p->cell_xz > 4096 || p->cell_y < 1 || p->cell_y > 4096)
        return -1;
    if (!vol_valid(&p->corner))
        return -1;
    return 0;
}

void dp_interp_cell(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const struct dp_interp_cell *p = (const struct dp_interp_cell *)params;
    struct dp_vol c;
    int pass = cell_plan(v, p->cell_xz, p->cell_y, &c);
    if (pass < 0 || !vol_same(&c, &p->corner)) { /* a mismatch is a caller bug: defined output, no read of the input */
        for (uint32_t i = 0; i < v->npad; i += 16)
            *(v16f *)(out + i) = (v16f)splat(NAN_BITS);
        return;
    }
    const float *cin = in[0];
    if (pass == 1) {
        if (cin != out)
            for (uint32_t i = 0; i < v->npad; i += 16)
                *(v16f *)(out + i) = ld_f(cin + i);
        return;
    }
    const int32_t C = p->cell_xz, CY = p->cell_y;
    const int32_t sx = v->sx, sy = v->sy, sz = v->sz, stx = v->stepx, sty = v->stepy, stz = v->stepz;
    const int32_t ncx = c.sx, ncy = c.sy, ncz = c.sz;
    const int32_t mincx = c.x0 / C, mincy = c.y0 / CY, mincz = c.z0 / C;
    const int32_t byb = sy * sty; /* block volume height */
    const int32_t maxy = v->y0 + byb - 1;
    const int32_t ncells_y = ncy - (fmod_p(maxy, CY) != 0);
    i32a *oi = (i32a *)out;
    const v16f INVXZ = bc_f(&p->inv_xz), INVY = bc_f(&p->inv_y);
    int32_t cxl[16] __attribute__((aligned(64))), fxl[16] __attribute__((aligned(64))), col[16] __attribute__((aligned(64)));
    float sv[16] __attribute__((aligned(64)));
    for (int32_t g = 0; g < sx; g += 16) {
        const int32_t nl = imin(16, sx - g);
        for (int l = 0; l < 16; l++) {
            if (l < nl) {
                int32_t ax = v->x0 + (g + l) * stx;
                int32_t q = fdiv_p(ax, C);
                cxl[l] = q - mincx;
                fxl[l] = ax - q * C;
            } else {
                cxl[l] = 0;
                fxl[l] = 0;
            }
        }
        const v16i CXL = ld_i(cxl);
        const v16i CX1 = __builtin_elementwise_min(CXL + splat(1), splat(ncx - 1));
        const v16f TX = cvt_if(ld_i(fxl)) * INVXZ;
        const v16i NCY = splat(ncy);
        for (int32_t iz = 0; iz < sz; iz++) {
            int32_t az = v->z0 + iz * stz;
            int32_t qz = fdiv_p(az, C);
            int32_t cz = qz - mincz, fz = az - qz * C;
            int32_t cz1 = imin(cz + 1, ncz - 1);
            const v16f TZ = cvt_if(splat(fz)) * INVXZ;
            const v16i IX0 = (CXL + splat(cz * ncx)) * NCY, IX1 = (CX1 + splat(cz * ncx)) * NCY;
            const v16i IZ0 = (CXL + splat(cz1 * ncx)) * NCY, IZ1 = (CX1 + splat(cz1 * ncx)) * NCY;
            for (int l = 0; l < 16; l++)
                col[l] = (iz * sx + g + l) * sy;
            v16f a = gather_f(cin, IX0), b = gather_f(cin, IX1), e = gather_f(cin, IZ0), f = gather_f(cin, IZ1);
            for (int32_t cyi = 0; cyi < ncells_y; cyi++) {
                const v16i Y1 = splat(imin(cyi + 1, ncy - 1));
                v16f cc = gather_f(cin, IX0 + Y1), d = gather_f(cin, IX1 + Y1), gg = gather_f(cin, IZ0 + Y1), h = gather_f(cin, IZ1 + Y1);
                v16f l27 = lerp_v(TZ, a, e), l28 = lerp_v(TZ, cc, gg), l29 = lerp_v(TZ, b, f), l30 = lerp_v(TZ, d, h);
                v16f l34 = lerp_v(TX, l27, l29), l35 = lerp_v(TX, l28, l30);
                v16f l36 = (l35 - l34) * INVY;
                int32_t oy = (mincy + cyi) * CY - v->y0; /* the cell's first block y, relative to the volume */
                int32_t ylo = imax(0, -oy), yhi = imin(CY, byb - oy) - 1;
                if (ylo <= yhi) {
                    v16f S = l34 + l36 * cvt_if(splat(ylo));
                    int32_t yb = oy + ylo;
                    int32_t iy = yb / sty, rem = yb % sty;
                    for (int32_t j = ylo; j <= yhi; j++) {
                        if (rem == 0) {
                            *(v16f *)sv = S;
                            const i32a *si = (const i32a *)sv;
                            for (int l = 0; l < nl; l++)
                                oi[col[l] + iy] = si[l];
                        }
                        if (++rem == sty) {
                            rem = 0;
                            iy++;
                        }
                        S = S + l36;
                    }
                }
                a = cc; b = d; e = gg; f = h;
            }
        }
    }
    zero_pad(out, v->n, v->npad);
}

/* ================================================================================================
 * InterpolatedFunction$Sampler.sampleValue over a lattice */
int dp_interp_value_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_value))
        return -1;
    const struct dp_interp_value *p = (const struct dp_interp_value *)params;
    if (p->cell_xz < 1 || p->cell_xz > 4096 || p->cell_y < 1 || p->cell_y > 4096)
        return -1;
    if (p->off_frac_xz < (int32_t)sizeof(*p) || p->off_frac_y < (int32_t)sizeof(*p) || (p->off_frac_xz & 3) || (p->off_frac_y & 3))
        return -1;
    if ((uint64_t)p->off_frac_xz + 4ull * (uint64_t)p->cell_xz > len || (uint64_t)p->off_frac_y + 4ull * (uint64_t)p->cell_y > len)
        return -1;
    return 0;
}

void dp_interp_value(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const struct dp_interp_value *p = (const struct dp_interp_value *)params;
    const float *fxz = (const float *)((const char *)params + p->off_frac_xz);
    const float *fy = (const float *)((const char *)params + p->off_frac_y);
    const int32_t C = p->cell_xz, CY = p->cell_y;
    int32_t ix = 0, iy = 0, iz = 0;
    int32_t mx[16] __attribute__((aligned(64))), my[16] __attribute__((aligned(64))), mz[16] __attribute__((aligned(64)));
    for (uint32_t s = 0; s < v->npad; s += 16) {
        for (int l = 0; l < 16; l++) {
            mx[l] = fmod_p(v->x0 + ix * v->stepx, C);
            my[l] = fmod_p(v->y0 + iy * v->stepy, CY);
            mz[l] = fmod_p(v->z0 + iz * v->stepz, C);
            if (++iy == v->sy) {
                iy = 0;
                if (++ix == v->sx) {
                    ix = 0;
                    iz++;
                }
            }
        }
        const v16i MX = ld_i(mx), MY = ld_i(my), MZ = ld_i(mz);
        const v16f FX = gather_f(fxz, MX), FY = gather_f(fy, MY), FZ = gather_f(fxz, MZ);
        v16f v000 = ld_f(in[0] + s), v100 = ld_f(in[1] + s), v010 = ld_f(in[2] + s), v110 = ld_f(in[3] + s);
        v16f v001 = ld_f(in[4] + s), v101 = ld_f(in[5] + s), v011 = ld_f(in[6] + s), v111 = ld_f(in[7] + s);
        v16f lo = lerp_v(FY, lerp_v(FX, v000, v100), lerp_v(FX, v010, v110));
        v16f hi = lerp_v(FY, lerp_v(FX, v001, v101), lerp_v(FX, v011, v111));
        v16f r = lerp_v(FZ, lo, hi);
        kmask on = k_eq_i(MX | MY | MZ, splat(0));
        *(v16f *)(out + s) = sel_f(on, v000, r);
    }
}

/* ================================================================================================
 * SliceFunction */
void dp_interp_slice_vol(const struct dp_vol *v, int32_t mode, int32_t ca, int32_t cb, struct dp_vol *s)
{
    int32_t sx = v->sx, sy = v->sy, sz = v->sz, x0 = v->x0, y0 = v->y0, z0 = v->z0;
    switch (mode) {
    case DP_SLICE_X: sx = 1; x0 = ca; break;
    case DP_SLICE_Y: sy = 1; y0 = ca; break;
    case DP_SLICE_Z: sz = 1; z0 = ca; break;
    default: sx = 1; sz = 1; x0 = ca; z0 = cb; break;
    }
    vol_set(s, sx, sy, sz, x0, y0, z0, v->stepx, v->stepy, v->stepz);
}

int dp_interp_slice_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_slice))
        return -1;
    const struct dp_interp_slice *p = (const struct dp_interp_slice *)params;
    return p->mode >= DP_SLICE_X && p->mode <= DP_SLICE_XZ ? 0 : -1;
}

void dp_interp_slice(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const struct dp_interp_slice *p = (const struct dp_interp_slice *)params;
    const float *src = in[0];
    const uint32_t sx = (uint32_t)v->sx, sy = (uint32_t)v->sy, sz = (uint32_t)v->sz;
    switch (p->mode) {
    case DP_SLICE_X: /* out(x, y, z) = in(0, y, z): a column of the slice per (z, x) */
        for (uint32_t z = 0; z < sz; z++)
            for (uint32_t x = 0; x < sx; x++)
                copy_run(out + (z * sx + x) * sy, src + z * sy, sy);
        break;
    case DP_SLICE_Y: /* out(x, y, z) = in(x, 0, z): one value over a column */
        for (uint32_t c = 0; c < sx * sz; c++)
            fill_run(out + c * sy, ((const i32a *)src)[c], sy);
        break;
    case DP_SLICE_Z: /* out(x, y, z) = in(x, y, 0): the slice repeated over z */
        for (uint32_t z = 0; z < sz; z++)
            copy_run(out + z * sx * sy, src, sx * sy);
        break;
    default: /* out(x, y, z) = in(0, y, 0) */
        for (uint32_t c = 0; c < sx * sz; c++)
            copy_run(out + c * sy, src, sy);
        break;
    }
    zero_pad(out, v->n, v->npad);
}

/* ================================================================================================
 * GradientFunction samplers: compute(int coordinate) per axis position, broadcast over the other two axes */
int dp_interp_gradient_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_gradient))
        return -1;
    const struct dp_interp_gradient *p = (const struct dp_interp_gradient *)params;
    if (p->mode < DP_GRAD_CLAMPED || p->mode > DP_GRAD_MIRRORED || p->axis < 0 || p->axis > 2)
        return -1;
    if (p->mode != DP_GRAD_CLAMPED && p->a == 0)
        return -1;
    return 0;
}

/* the integer the game converts to float: clamp, floorMod or the mirrored remainder, all with Java's int wrap */
KV_INLINE int32_t grad_k(const struct dp_interp_gradient *p, int32_t c)
{
    if (p->mode == DP_GRAD_CLAMPED) {
        int32_t k = imin(imax(c, p->a), p->b);
        return (int32_t)((uint32_t)k - (uint32_t)p->from);
    }
    int32_t d = (int32_t)((uint32_t)c - (uint32_t)p->from);
    int32_t q = fdiv_g(d, p->a);
    int32_t r = (int32_t)((uint32_t)d - (uint32_t)q * (uint32_t)p->a);
    if (p->mode == DP_GRAD_REPEAT)
        return r;
    return (q & 1) == 0 ? r : (int32_t)((uint32_t)p->a - (uint32_t)r);
}

void dp_interp_gradient(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    (void)in;
    const struct dp_interp_gradient *p = (const struct dp_interp_gradient *)params;
    const uint32_t sx = (uint32_t)v->sx, sy = (uint32_t)v->sy, sz = (uint32_t)v->sz;
    const int32_t len = p->axis == 0 ? v->sx : p->axis == 1 ? v->sy : v->sz;
    const int32_t cmin = p->axis == 0 ? v->x0 : p->axis == 1 ? v->y0 : v->z0;
    const int32_t step = p->axis == 0 ? v->stepx : p->axis == 1 ? v->stepy : v->stepz;
    int32_t k[16] __attribute__((aligned(64)));
    float tab[16] __attribute__((aligned(64)));
    for (int32_t b0 = 0; b0 < len; b0 += 16) {
        const int32_t cnt = imin(16, len - b0);
        for (int l = 0; l < 16; l++)
            k[l] = grad_k(p, (int32_t)((uint32_t)cmin + (uint32_t)(b0 + l) * (uint32_t)step));
        v16f val = bc_f(&p->from_value) + cvt_if(ld_i(k)) * bc_f(&p->factor);
        *(v16f *)tab = val;
        const i32a *tb = (const i32a *)tab;
        if (p->axis == 0) {
            for (int32_t j = 0; j < cnt; j++)
                for (uint32_t z = 0; z < sz; z++)
                    fill_run(out + ((uint32_t)(b0 + j) + z * sx) * sy, tb[j], sy);
        } else if (p->axis == 1) {
            for (uint32_t c = 0; c < sx * sz; c++) {
                float *dst = out + c * sy + (uint32_t)b0;
                if (cnt == 16 && (((uintptr_t)dst) & 63u) == 0) {
                    *(v16f *)dst = val;
                } else {
                    i32a *d = (i32a *)dst;
                    for (int32_t j = 0; j < cnt; j++)
                        d[j] = tb[j];
                }
            }
        } else {
            for (int32_t j = 0; j < cnt; j++)
                fill_run(out + (uint32_t)(b0 + j) * sx * sy, tb[j], sx * sy);
        }
    }
    zero_pad(out, v->n, v->npad);
}

/* ================================================================================================
 * DistanceToPointFunction$Sampler */
int dp_interp_distance_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_distance))
        return -1;
    const struct dp_interp_distance *p = (const struct dp_interp_distance *)params;
#ifdef DP_INTERP_NO_SQRT /* a build that leaves the square root out: the coordinator may choose this after measuring the card */
    if (p->metric == DP_DIST_EUCLIDEAN)
        return -1;
#endif
    return p->metric >= DP_DIST_EUCLIDEAN && p->metric <= DP_DIST_CHEBYSHEV ? 0 : -1;
}

void dp_interp_distance(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    (void)in;
    const struct dp_interp_distance *p = (const struct dp_interp_distance *)params;
    int32_t xs[16] __attribute__((aligned(64))), ys[16] __attribute__((aligned(64))), zs[16] __attribute__((aligned(64)));
    int32_t ix = 0, iy = 0, iz = 0;
    for (int l = 0; l < 16; l++) { /* the position of buffer indices 0..15 */
        xs[l] = ix; ys[l] = iy; zs[l] = iz;
        if (++iy == v->sy) {
            iy = 0;
            if (++ix == v->sx) {
                ix = 0;
                iz++;
            }
        }
    }
    v16i X = ld_i(xs), Y = ld_i(ys), Z = ld_i(zs);
    const v16i SX = splat(v->sx), SY = splat(v->sy), ONE = splat(1), SIXTEEN = splat(16);
    const v16i X0 = splat(v->x0), Y0 = splat(v->y0), Z0 = splat(v->z0), STX = splat(v->stepx), STY = splat(v->stepy), STZ = splat(v->stepz);
    const v16i PX = splat(p->x), PY = splat(p->y), PZ = splat(p->z);
    for (uint32_t s = 0; s < v->npad; s += 16) {
        v16f dx = cvt_if(PX - (X0 + X * STX)), dy = cvt_if(PY - (Y0 + Y * STY)), dz = cvt_if(PZ - (Z0 + Z * STZ));
        v16f r;
        switch (p->metric) {
        case DP_DIST_EUCLIDEAN: r = sqrt_f(dx * dx + dy * dy + dz * dz); break;
        case DP_DIST_EUCLIDEAN_SQUARED: r = dx * dx + dy * dy + dz * dz; break;
        case DP_DIST_MANHATTAN: r = __builtin_elementwise_abs(dx) + __builtin_elementwise_abs(dy) + __builtin_elementwise_abs(dz); break;
        default: r = jmax_f(jmax_f(__builtin_elementwise_abs(dx), __builtin_elementwise_abs(dy)), __builtin_elementwise_abs(dz)); break;
        }
        *(v16f *)(out + s) = r;
        /* advance the lane positions by 16 buffer indices: wrap y into x into z with masks, no division */
        Y = Y + SIXTEEN;
        for (;;) {
            kmask my = k_not(k_lt_i(Y, SY));
            Y = sel_i(my, Y - SY, Y);
            X = sel_i(my, X + ONE, X);
            kmask mx = k_not(k_lt_i(X, SX));
            X = sel_i(mx, X - SX, X);
            Z = sel_i(mx, Z + ONE, Z);
            if (!k_any(k_or(k_not(k_lt_i(Y, SY)), k_not(k_lt_i(X, SX)))))
                break;
        }
    }
}

/* ================================================================================================
 * FindTopSurfaceFunction$Sampler.sampleVolume (+ findSurfaceFrom) */

/* Mth.floor(u / (float)ch) for the float whose bits are ub: floor of the correctly rounded float quotient, saturated like
 * (int)Math.floor((double)q): NaN gives 0. Pure integer arithmetic on the bit pattern (u = M * 2^E, quotient by long division). */
KV_INLINE int32_t floor_quot(uint32_t ub, int32_t ch)
{
    const uint32_t sign = ub >> 31, ex = (ub >> 23) & 255u, mf = ub & 0x7FFFFFu;
    if (ex == 255u)
        return mf ? 0 : (sign ? INT32_MIN : INT32_MAX);
    if ((ub & 0x7FFFFFFFu) == 0)
        return 0;
    uint64_t M = ex ? (uint64_t)(mf | 0x800000u) : (uint64_t)mf;
    int32_t E = ex ? (int32_t)ex - 150 : -149;
    if (sign && (uint64_t)(E + 150) < 40 && (M << (E + 150)) <= (uint64_t)ch)
        return 0; /* the float quotient underflows to -0.0, and floor(-0.0) is 0 */
    int bl = 32 - __builtin_clz((uint32_t)ch);
    int s = 25 + bl;
    uint64_t num = M << s;
    uint64_t Q = num / (uint64_t)ch, R = num % (uint64_t)ch;
    int L = 64 - __builtin_clzll(Q);
    int shift = L - 24; /* >= 1: Q has at least 26 bits */
    uint64_t mant = Q >> shift;
    uint64_t guard = (Q >> (shift - 1)) & 1u;
    uint64_t sticky = ((Q & ((1ull << (shift - 1)) - 1ull)) != 0) | (R != 0);
    mant += guard & (sticky | (mant & 1u));
    int ee = E - s + shift; /* |q| = mant * 2^ee, mant <= 2^24 */
    if (ee >= 0) {
        if (ee >= 8)
            return sign ? INT32_MIN : INT32_MAX;
        uint64_t m = mant << ee;
        if (sign)
            return m >= 2147483648ull ? INT32_MIN : -(int32_t)m;
        return m >= 2147483648ull ? INT32_MAX : (int32_t)m;
    }
    int sh = -ee;
    if (sh >= 40)
        return sign ? -1 : 0; /* 0 < |q| < 1 */
    uint64_t ip = mant >> sh;
    uint64_t frac = mant & ((1ull << sh) - 1ull);
    if (!sign)
        return (int32_t)ip;
    return -(int32_t)(ip + (frac != 0));
}

int dp_interp_top_plan(const struct dp_vol *v, int32_t lower, int32_t ch, int32_t ytop, struct dp_interp_top *p, struct dp_vol *levels)
{
    if (ch < 1 || ch > 4096 || !vol_valid(v) || v->sy != 1 || lower < -(1 << 29) || lower > (1 << 29) || ytop < -(1 << 29) || ytop > (1 << 29))
        return -1;
    int32_t first = fdiv_p(lower, ch) * ch;
    if (first < lower)
        first += ch;
    if (ytop < first)
        ytop = first;
    int32_t nl = (ytop - first) / ch + 1;
    if ((int64_t)nl * v->sx * v->sz > (1 << 28))
        return -1;
    p->lower_bound = lower;
    p->cell_height = ch;
    p->first_level_y = first;
    p->nlevels = nl;
    vol_set(levels, v->sx, nl, v->sz, v->x0, first, v->z0, v->stepx, ch, v->stepz);
    return 0;
}

int dp_interp_top_check(const void *params, uint64_t len)
{
    if (len < sizeof(struct dp_interp_top))
        return -1;
    const struct dp_interp_top *p = (const struct dp_interp_top *)params;
    if (p->cell_height < 1 || p->cell_height > 4096 || p->nlevels < 1 || p->nlevels > (1 << 24))
        return -1;
    if (p->lower_bound < -(1 << 29) || p->lower_bound > (1 << 29) || p->first_level_y < -(1 << 29) || p->first_level_y > (1 << 29))
        return -1;
    if (fmod_p(p->first_level_y, p->cell_height) != 0 || p->first_level_y < p->lower_bound || p->first_level_y - p->cell_height >= p->lower_bound)
        return -1;
    return 0;
}

void dp_interp_top(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const struct dp_interp_top *p = (const struct dp_interp_top *)params;
    const i32a *up = (const i32a *)in[0];
    const i32a *dens = (const i32a *)in[1];
    const int32_t ch = p->cell_height, lb = p->lower_bound, nl = p->nlevels;
    const int32_t lvl0 = p->first_level_y / ch;
    int32_t res[16] __attribute__((aligned(64))), bad[16] __attribute__((aligned(64)));
    const uint32_t ncol = v->n;
    if (v->sy != 1) { /* the game throws; the kernel answers NaN */
        for (uint32_t s = 0; s < v->npad; s += 16)
            *(v16f *)(out + s) = (v16f)splat(NAN_BITS);
        return;
    }
    for (uint32_t s = 0; s < v->npad; s += 16) {
        for (int l = 0; l < 16; l++) {
            uint32_t c = s + (uint32_t)l;
            res[l] = 0;
            bad[l] = 0;
            if (c >= ncol)
                continue;
            int32_t start = (int32_t)((uint32_t)floor_quot((uint32_t)up[c], ch) * (uint32_t)ch);
            if (start <= lb) {
                res[l] = lb;
                continue;
            }
            res[l] = lb;
            for (int32_t y = start; y >= lb; y -= ch) {
                int32_t li = y / ch - lvl0; /* y is a multiple of ch (start is) and y >= lb */
                if (li < 0 || li >= nl) {
                    if (li >= nl)
                        bad[l] = 1; /* the register does not hold this level */
                    else
                        break; /* below the lowest level: only lb is left */
                    break;
                }
                int32_t d = (int32_t)dens[(uint32_t)li + c * (uint32_t)nl];
                if (d > 0 && d <= 0x7F800000) { /* d > 0.0f: positive, nonzero, not NaN */
                    res[l] = y;
                    break;
                }
            }
        }
        v16f r = cvt_if(ld_i(res));
        r = sel_f(k_eq_i(ld_i(bad), splat(1)), (v16f)splat(NAN_BITS), r);
        *(v16f *)(out + s) = r;
    }
}
