/* mcperlin.c: Phase 2 register-resident KNC MVEX Perlin volume fill (0 spills, 4-line uint8 perm).
 * Packs perm[256] int32 -> uint8_t[256] (4 cache lines) once via 16x vmovdqa32 {uint8}, then runs
 * mc_perlin_col_u8_fma (Option A) or mc_perlin_col_u8_strict (-DKV32_STRICT_FP32 Option C). */
#include "mcperlin.h"
#include <immintrin.h>

typedef int v16i __attribute__((vector_size(64), aligned(64)));

struct mc_col_args {
    const uint8_t *pu8;
    const uint32_t *yt;
    const float *grads;
    float *out;
    uint32_t syp;
    int32_t p0;
    int32_t p1;
    int32_t kz;
    uint32_t fx_bits;
    uint32_t smx_bits;
    uint32_t fz_bits;
    uint32_t smz_bits;
    uint32_t amp_bits;
    uint32_t pad[3];
};

void mc_perlin_col_u8_fma(const struct mc_col_args *a);
void mc_perlin_col_u8_strict(const struct mc_col_args *a);

/* GradientNoise.GRADIENT of 26.3: GX (+0), GY (+64), GZ (+128), 64-byte aligned */
static const float GRADS[48] __attribute__((aligned(64))) = {
     1, -1,  1, -1,  1, -1,  1, -1,  0,  0,  0,  0,  1,  0, -1,  0,
     1,  1, -1, -1,  0,  0,  0,  0,  1, -1,  1, -1,  1, -1,  1, -1,
     0,  0,  0,  0,  1,  1, -1, -1,  1,  1, -1, -1,  0,  1,  0, -1
};

void mc_perlin_fill(const uint8_t *base, const struct mc_fill *f, float *out)
{
    const int32_t *P = (const int32_t *)(base + f->noise_off);
    const uint32_t *xt = (const uint32_t *)(base + f->xtab_off);
    const uint32_t *yt = (const uint32_t *)(base + f->ytab_off);
    const uint32_t *zt = (const uint32_t *)(base + f->ztab_off);
    const uint32_t sx = f->sx, sz = f->sz, syp = f->syp;

    /* Pack 256 int32 perms -> 256 uint8 bytes (4 cache lines!) in 16 MVEX vmovdqa32 {uint8} ops */
    uint8_t pu8[256] __attribute__((aligned(64)));
    for (uint32_t i = 0; i < 256u; i += 16u) {
        __builtin_ia32_knc_vmovdqa32_mz(0xFFFF, pu8 + i, *(const v16i *)(P + i), 4);
    }

    struct mc_col_args a;
    a.pu8 = pu8;
    a.yt = yt;
    a.grads = GRADS;
    a.syp = syp;
    a.amp_bits = f->amp_bits;

    float *o = out + f->out_index;
    for (uint32_t z = 0; z < sz; z++) {
        a.kz = (int32_t)zt[z];
        a.fz_bits = zt[sz + z];
        a.smz_bits = zt[2u * sz + z];
        for (uint32_t x = 0; x < sx; x++) {
            a.p0 = (int32_t)xt[x];
            a.p1 = (int32_t)xt[sx + x];
            a.fx_bits = xt[2u * sx + x];
            a.smx_bits = xt[3u * sx + x];
            a.out = o;
#ifdef KV32_STRICT_FP32
            mc_perlin_col_u8_strict(&a);
#else
            mc_perlin_col_u8_fma(&a);
#endif
            o += syp;
        }
    }
}
