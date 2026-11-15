/* mcperlin.h: the request block of the Perlin volume-fill operator, shared by the card kernel and
 * the host. Little-endian, every offset in bytes from the block's start and a multiple of 64.
 *
 *   head (64 B) | fills (64 B each) | noise tables, axis tables ...
 *
 * A fill reproduces Minecraft 26.3's PerlinNoise.addToVolume without the final add: its output is
 * amp * noise for every grid point, one column (x, z) after another, each column padded to a
 * multiple of 16 floats: out[out_index + (z * sx + x) * syp + y]. The host has done the double
 * precision work (wrap, floor, the float fractions, smoothstep) per axis; the card does the
 * permutation lookups and the float32 arithmetic. See docs/perlin-volume.md. */
#ifndef MCPERLIN_H
#define MCPERLIN_H
#include <stdint.h>

#define MC_MAGIC 0x434D4850u /* "PHMC" */
#define MC_VERSION 1u

struct mc_head {
    uint32_t magic, version, nfills, out_floats, fills_off, total_bytes;
    uint32_t pad[10];
};

struct mc_fill {
    uint32_t noise_off; /* 256 x int32: perms[i] & 255 */
    uint32_t sx, sy, sz;
    uint32_t syp;       /* sy rounded up to 16 */
    uint32_t amp_bits;  /* the amplitude's float bits */
    uint32_t xtab_off;  /* sx x { int32 p0, int32 p1, float fx, float smooth(fx) }, as four arrays */
    uint32_t ytab_off;  /* syp x { int32 ky, float fy, float smooth(fy) }, as three arrays, zero padded */
    uint32_t ztab_off;  /* sz x { int32 kz, float fz, float smooth(fz) }, as three arrays */
    uint32_t out_index; /* in floats, a multiple of 16 */
    uint32_t pad[6];
};

_Static_assert(sizeof(struct mc_head) == 64, "head is one line");
_Static_assert(sizeof(struct mc_fill) == 64, "a fill is one line");

/* One fill. base and out are 64-byte aligned. */
void mc_perlin_fill(const uint8_t *base, const struct mc_fill *f, float *out);
#endif
