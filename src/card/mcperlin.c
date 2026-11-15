/* mcperlin.c: Minecraft 26.3's PerlinNoise.addToVolume on the card's vector unit, sixteen y points a
 * register. Every float operation is a separate vector multiply, add or subtract in the order the
 * game's bytecode has them (docs/perlin-volume.md); there is no scalar float in this file. Built
 * freestanding: it runs inside the worker.
 *
 * Two bodies for the vector operations, one source: with MC_BUILTINS the compiler's explicit KNC
 * builtins, without it the language's own vector operators. The second depends on the compiler
 * selecting vector instructions for generic float32 code (Intel-Phi-LLVM, X86InstrKNCGeneric.td);
 * a compiler without that expands them lane by lane onto the x87 stack, which is both slow and
 * wrong in the last bit. The two builds must give the same bits. */
#include "mcperlin.h"
#include <immintrin.h>

typedef int v16i __attribute__((vector_size(64), aligned(64)));
typedef float v16f __attribute__((vector_size(64), aligned(64)));

#ifdef MC_BUILTINS
#define UF ((v16f)__builtin_ia32_undef512())
#define UI ((v16i)__builtin_ia32_undef512())
static inline v16f f_add(v16f a, v16f b) { return __builtin_ia32_knc_vaddps_zzz(UF, 0xFFFF, a, b, 0); }
static inline v16f f_sub(v16f a, v16f b) { return __builtin_ia32_knc_vsubps_zzz(UF, 0xFFFF, a, b, 0); }
static inline v16f f_mul(v16f a, v16f b) { return __builtin_ia32_knc_vmulps_zzz(UF, 0xFFFF, a, b, 0); }
static inline v16i i_add(v16i a, v16i b) { return __builtin_ia32_knc_vpaddd_zzz(UI, 0xFFFF, a, b, 0); }
static inline v16i i_and(v16i a, v16i b) { return __builtin_ia32_knc_vpandd_zzz(UI, 0xFFFF, a, b, 0); }
#else
static inline v16f f_add(v16f a, v16f b) { return a + b; }
static inline v16f f_sub(v16f a, v16f b) { return a - b; }
static inline v16f f_mul(v16f a, v16f b) { return a * b; }
static inline v16i i_add(v16i a, v16i b) { return a + b; }
static inline v16i i_and(v16i a, v16i b) { return a & b; }
#endif

/* GradientNoise.GRADIENT of 26.3, component by component; 1, -1 and 0 are exact as floats. */
static const float GX[16] __attribute__((aligned(64))) = { 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 };
static const float GY[16] __attribute__((aligned(64))) = { 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 };
static const float GZ[16] __attribute__((aligned(64))) = { 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 };

/* mcgather.S: out[i] = table[idx[i]] for 16 lanes; a call, so the compiler saves its own vector registers. */
void mc_gather16(int32_t *out, const int32_t *table, const int32_t *idx);

static inline v16i ibc(int32_t i) { return (v16i)_mm512_set1_epi32(i); }
/* a float broadcast straight from memory (vbroadcastss): a float held as a scalar would travel through the x87 stack */
static const float ONE = 1.0f;
static inline v16f fbc(const void *p) { return __builtin_ia32_knc_vbroadcastss_zm((v16f)__builtin_ia32_undef512(), 0xFFFF, p, 0); }

static inline v16i gather(const int32_t *table, v16i idx)
{
    v16i in = idx, out;
    mc_gather16((int32_t *)&out, table, (const int32_t *)&in);
    return out;
}

/* table[h] for 16 lanes, h in 0..15: a vector permute of the 16-entry table */
static inline v16f pick(const float *table, v16i h)
{
    v16i f = __builtin_ia32_knc_vpermd_zzm((v16i){ 0 }, 0xFFFF, h, table, 0);
    return (v16f)_mm512_castsi512_ps((__m512i)f);
}

/* Mth.lerp(a, b, c) = b + a * (c - b) */
static inline v16f lerp(v16f a, v16f b, v16f c) { return f_add(b, f_mul(a, f_sub(c, b))); }

/* One corner: Gradient.dotXz(fx, fz) + (float)y * fy with the gradient of permute(perm + kz) & 15:
 * ((x * fx) + (z * fz)) + (y * fy). */
static inline v16f corner(const int32_t *P, v16i perm, v16i kz, v16f fx, v16f fy, v16f fz)
{
    v16i h = i_and(gather(P, i_and(i_add(perm, kz), ibc(255))), ibc(15));
    return f_add(f_add(f_mul(pick(GX, h), fx), f_mul(pick(GZ, h), fz)), f_mul(pick(GY, h), fy));
}

void mc_perlin_fill(const uint8_t *base, const struct mc_fill *f, float *out)
{
    const int32_t *P = (const int32_t *)(base + f->noise_off);
    const uint32_t *xt = (const uint32_t *)(base + f->xtab_off);
    const uint32_t *yt = (const uint32_t *)(base + f->ytab_off);
    const uint32_t *zt = (const uint32_t *)(base + f->ztab_off);
    const uint32_t sx = f->sx, sz = f->sz, syp = f->syp;
    const v16i m255 = ibc(255), one = ibc(1);
    const v16f onef = fbc(&ONE), amp = fbc(&f->amp_bits);
    v16f *o = (v16f *)(out + f->out_index);

    for (uint32_t z = 0; z < sz; z++) {
        const v16i kz = ibc((int32_t)zt[z]), kz1 = i_add(kz, one);
        const v16f fz = fbc(&zt[sz + z]), sm_z = fbc(&zt[2 * sz + z]), fz1 = f_sub(fz, onef);
        for (uint32_t x = 0; x < sx; x++) {
            const v16i p0 = ibc((int32_t)xt[x]), p1 = ibc((int32_t)xt[sx + x]);
            const v16f fx = fbc(&xt[2 * sx + x]), sm_x = fbc(&xt[3 * sx + x]), fx1 = f_sub(fx, onef);
            for (uint32_t y = 0; y < syp; y += 16) {
                const v16i ky = *(const v16i *)(yt + y), ky1 = i_add(ky, one);
                const v16f fy = *(const v16f *)(yt + syp + y), sm_y = *(const v16f *)(yt + 2 * syp + y), fy1 = f_sub(fy, onef);
                const v16i a = gather(P, i_and(i_add(p0, ky), m255)), b = gather(P, i_and(i_add(p0, ky1), m255));
                const v16i c = gather(P, i_and(i_add(p1, ky), m255)), d = gather(P, i_and(i_add(p1, ky1), m255));
                const v16f c000 = corner(P, a, kz, fx, fy, fz), c100 = corner(P, c, kz, fx1, fy, fz);
                const v16f c010 = corner(P, b, kz, fx, fy1, fz), c110 = corner(P, d, kz, fx1, fy1, fz);
                const v16f c001 = corner(P, a, kz1, fx, fy, fz1), c101 = corner(P, c, kz1, fx1, fy, fz1);
                const v16f c011 = corner(P, b, kz1, fx, fy1, fz1), c111 = corner(P, d, kz1, fx1, fy1, fz1);
                /* Mth.lerp3(sx, sy, sz, ...) = lerp(sz, lerp2(sx, sy, 000, 100, 010, 110), lerp2(sx, sy, 001, 101, 011, 111)) */
                const v16f lo = lerp(sm_y, lerp(sm_x, c000, c100), lerp(sm_x, c010, c110));
                const v16f hi = lerp(sm_y, lerp(sm_x, c001, c101), lerp(sm_x, c011, c111));
                *o++ = f_mul(amp, lerp(sm_z, lo, hi));
            }
        }
    }
}
