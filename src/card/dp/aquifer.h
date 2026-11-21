/* aquifer.h: the per-block substance decision of Minecraft 26.3 (Aquifer.computeSubstance and
 * shouldScheduleFluidUpdate), as a batch over one chunk. Decode notes: docs/fronts/aquifer.md.
 *
 * OUTPUT: one byte per block, same index as the density volume (y + (x + z * sx) * sy):
 *   bits 0..1  class: 0 default block (the game returned null), 1 air, 2 water, 3 lava
 *   bit 6      0x40 UNRESOLVED: the block needs a table entry that is out of range (a block with this
 *              bit is wrong; the caller must treat the whole chunk as failed). Never set by a valid block.
 *   bit 7      0x80 the game's shouldScheduleFluidUpdate() after that block.
 *
 * STAGES. (1) the host builds a params block (AquiferTables.java): constants, the aquifer's sampler
 * values at the points the decision reads, the division tables. (2) dp_aquifer_prepare (HOST ONLY,
 * scalar double, about 300 cells a chunk) turns the samples of each grid cell into its fluid status
 * and writes the cell arrays into the same block. (3) dp_aquifer_chunk (the kernel, kncv vectors,
 * one source for host and card) decides every block. dp_aquifer_chunk_ref is the plain scalar form
 * of stage 3 (host only), the reference the kernel is compared with.
 *
 * Params block layout: struct dp_aquifer_params at offset 0, then sections at the byte offsets it
 * names, each offset a multiple of 64, all inside `size`. Little endian, no pointers. */
#ifndef AQUIFER_H
#define AQUIFER_H
#include <stdint.h>
#include "mcdensity.h"

#define DP_AQUIFER_MAGIC 0x41514631u /* "AQF1" */
#define DP_AQUIFER_MAXCELLS 4096u
#define DP_AQUIFER_NSURF 13

#define AQ_DEFAULT 0
#define AQ_AIR 1
#define AQ_WATER 2
#define AQ_LAVA 3
#define AQ_UNRESOLVED 0x40
#define AQ_FLAG 0x80

/* One grid cell of the aquifer, in the game's cache order: index = ((gy - min_gy) * gsz + (gz - min_gz)) * gsx + (gx - min_gx).
 * Host fills the sample fields (stage 1); dp_aquifer_prepare writes cx..type (stage 2). */
struct dp_aquifer_cell {
    int32_t cx, cy, cz;       /* the cell's centre block (prepare) */
    int32_t level, type;      /* the fluid status: fluid level and class AQ_AIR/WATER/LAVA (prepare) */
    float excl, flood, spread, lava;      /* sampler values at the centre (spread, lava: at the game's coarse coordinates) */
    int32_t surf[DP_AQUIFER_NSURF];       /* Mth.floor(surfaceLevel) at the 13 sampling columns, game cache semantics */
    int32_t pad[2];
};
_Static_assert(sizeof(struct dp_aquifer_cell) == 96, "cell layout");

struct dp_aquifer_params {
    uint32_t magic, size;            /* size: bytes of the whole block */
    int32_t mode;                    /* 0 createDisabled, 1 NoiseBasedAquifer */
    int32_t rand_mode;               /* 0 XoroshiroPositionalRandomFactory, 1 LegacyPositionalRandomFactory */
    int64_t seed_lo, seed_hi;        /* xoroshiro: seedLo, seedHi; legacy: seed_lo = seed */
    int32_t sx, sy, sz;              /* the density volume: 16, height, 16 */
    int32_t x0, y0, z0;              /* block position of lattice point (0, 0, 0) */
    int32_t sea_level, sea_type;     /* global picker: status (sea_level, sea_type) at and above min(-54, sea_level) */
    int32_t lava_level;              /* global picker: status (lava_level, lava) below min(-54, sea_level); -54 */
    int32_t way_below_min_y;         /* DimensionType.WAY_BELOW_MIN_Y */
    int32_t skip_above_y;            /* NoiseBasedAquifer.skipSamplingAboveY */
    int32_t min_gx, min_gy, min_gz, gsx, gsy, gsz;
    int32_t ncells;                  /* gsx * gsy * gsz */
    int32_t kmax;                    /* pressure tables cover kv in [-kmax, kmax] */
    uint32_t off_cells;              /* struct dp_aquifer_cell[ncells] */
    uint32_t off_barrier;            /* float[sx * sy * sz], barrier noise at every block, index as the density */
    uint32_t off_p;                  /* double[2 * n], n = 2 * kmax + 1: pressure term p of kv, branch 0 (o > 0) then branch 1 (o <= 0) */
    uint32_t off_in;                 /* int32[2 * n]: -1 when p is inside [-2, 2] (the barrier is then added), else 0 */
    uint32_t off_sim;                /* double[25]: 1.0 - i / 25.0 */
    uint32_t off_cx, off_cy, off_cz, off_clevel, off_ctype; /* int32[ncells] each, written by prepare (struct of arrays for the kernel) */
    uint32_t off_ytab;               /* int32[sy]: floorDiv(y0 + i + 1, 12) - min_gy, written by prepare */
    uint32_t pad[9];
};
_Static_assert(sizeof(struct dp_aquifer_params) % 64 == 0, "params head is whole lines");

int dp_aquifer_check(const void *params, uint64_t len);

/* Host only (scalar double). Fills cx..type of every cell and the struct-of-arrays sections. Returns 0, or a
 * negative number when a cell's fluid type is not air, water or lava. */
int dp_aquifer_prepare(void *params);

/* The kernel: density[sx * sy * sz] (float32, padded to 16), out[sx * sy * sz] bytes. */
void dp_aquifer_chunk(const struct dp_aquifer_params *p, const float *density, uint8_t *out);

/* Host only: the whole decision in scalar C double, with real divisions. */
void dp_aquifer_chunk_ref(const struct dp_aquifer_params *p, const float *density, uint8_t *out);

/* Host only, for the gate: the position hash alone. Writes the centre of grid cell (gx, gy, gz). */
void dp_aquifer_center(const struct dp_aquifer_params *p, int32_t gx, int32_t gy, int32_t gz, int32_t *cx, int32_t *cy, int32_t *cz);
#endif
