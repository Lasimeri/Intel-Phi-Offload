/* mcperlin_scalar.c: the card kernel of src/card/mcperlin.c written one float at a time, for the
 * host: the same operations in the same order, so with float contraction off it gives the card's
 * bits. It exists for mcsoft.c, the software stand-in of the worker; it is never the reference
 * (that is the game's own code, which every gate compares against). */
#include "mcperlin.h"
#include <string.h>

static const float GX[16] = { 1, -1, 1, -1, 1, -1, 1, -1, 0, 0, 0, 0, 1, 0, -1, 0 };
static const float GY[16] = { 1, 1, -1, -1, 0, 0, 0, 0, 1, -1, 1, -1, 1, -1, 1, -1 };
static const float GZ[16] = { 0, 0, 0, 0, 1, 1, -1, -1, 1, 1, -1, -1, 0, 1, 0, -1 };

static inline float f32(const uint32_t *p) { float v; memcpy(&v, p, 4); return v; }
static inline float lerp(float a, float b, float c) { return b + a * (c - b); }
static inline float corner(const uint32_t *P, uint32_t perm, uint32_t kz, float fx, float fy, float fz)
{
    const uint32_t h = P[(perm + kz) & 255] & 15;
    return ((GX[h] * fx) + (GZ[h] * fz)) + (GY[h] * fy);
}

void mc_perlin_fill(const uint8_t *base, const struct mc_fill *f, float *out)
{
    const uint32_t *P = (const uint32_t *)(base + f->noise_off);
    const uint32_t *xt = (const uint32_t *)(base + f->xtab_off);
    const uint32_t *yt = (const uint32_t *)(base + f->ytab_off);
    const uint32_t *zt = (const uint32_t *)(base + f->ztab_off);
    const uint32_t sx = f->sx, sz = f->sz, syp = f->syp;
    const float amp = f32(&f->amp_bits);
    float *o = out + f->out_index;

    for (uint32_t z = 0; z < sz; z++) {
        const uint32_t kz = zt[z], kz1 = kz + 1;
        const float fz = f32(&zt[sz + z]), sm_z = f32(&zt[2 * sz + z]), fz1 = fz - 1.0f;
        for (uint32_t x = 0; x < sx; x++) {
            const uint32_t p0 = xt[x], p1 = xt[sx + x];
            const float fx = f32(&xt[2 * sx + x]), sm_x = f32(&xt[3 * sx + x]), fx1 = fx - 1.0f;
            for (uint32_t y = 0; y < syp; y++) {
                const uint32_t ky = yt[y], ky1 = ky + 1;
                const float fy = f32(&yt[syp + y]), sm_y = f32(&yt[2 * syp + y]), fy1 = fy - 1.0f;
                const uint32_t a = P[(p0 + ky) & 255], b = P[(p0 + ky1) & 255];
                const uint32_t c = P[(p1 + ky) & 255], d = P[(p1 + ky1) & 255];
                const float c000 = corner(P, a, kz, fx, fy, fz), c100 = corner(P, c, kz, fx1, fy, fz);
                const float c010 = corner(P, b, kz, fx, fy1, fz), c110 = corner(P, d, kz, fx1, fy1, fz);
                const float c001 = corner(P, a, kz1, fx, fy, fz1), c101 = corner(P, c, kz1, fx1, fy, fz1);
                const float c011 = corner(P, b, kz1, fx, fy1, fz1), c111 = corner(P, d, kz1, fx1, fy1, fz1);
                const float lo = lerp(sm_y, lerp(sm_x, c000, c100), lerp(sm_x, c010, c110));
                const float hi = lerp(sm_y, lerp(sm_x, c001, c101), lerp(sm_x, c011, c111));
                *o++ = amp * lerp(sm_z, lo, hi);
            }
        }
    }
}
