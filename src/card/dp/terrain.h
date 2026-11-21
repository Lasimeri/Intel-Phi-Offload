/* terrain.h: the whole tail of NoiseBasedChunkGenerator.doFill as one call (front "terrain").
 *
 * WHAT IT REPLACES. After finalDensity has filled the chunk's density floats, doFill asks the aquifer
 * for the substance of every block, writes it into the chunk's sections, updates both heightmaps and
 * marks fluid blocks for post-processing. dp_terrain_chunk does all of that for one chunk on one thread:
 *     density float32[16 x H x 16]  --dp_aquifer_chunk-->  one byte a block  --dp_blocks_chunk-->  the output block
 * and the host installs the output block (mod/.../dp/terrain/TerrainStage.java, BulkSections.install).
 * Integer glue only: this file holds no vector code of its own and no arithmetic beyond offsets.
 * Decode notes and every mismatch between the two kernels: docs/fronts/terrain.md.
 *
 * THE BYTE BETWEEN THE KERNELS. dp_aquifer_chunk writes class (bits 0..1: 0 default block, 1 air, 2 water,
 * 3 lava), bit 7 (the game's shouldScheduleFluidUpdate() for that block) and bit 6 (UNRESOLVED). The blocks
 * kernel runs in its post_bit mode (struct dp_blocks_params.post_bit = 1): it reads that very byte, the
 * class is the low 7 bits, bit 7 is the per-block fluid-update flag, and a byte with bit 6 set names a class
 * >= 4 = nclasses, which the blocks kernel refuses with -2. So no pass over the bytes, no copy and no
 * stripping: the aquifer's output is the blocks kernel's input as it stands. The class table of the blocks
 * params must be exactly [default block, AIR, water, lava] (classes 0..3 = the aquifer's classes).
 *
 * PARAMS BLOCK (one block, little-endian, no pointers, 64-byte aligned, every section 64-byte aligned):
 *   0                struct dp_terrain_params (64 bytes)
 *   off_aq           the aquifer's own params block (struct dp_aquifer_params, size aq_len), after the
 *                    host-only dp_aquifer_prepare has run on it in place
 *   off_bl           struct dp_blocks_params (320 bytes), post_bit = 1, nclasses >= 4
 * dp_terrain_check proves, before any kernel runs, every offset and the cross conditions (both kernels' own
 * checks run inside it: one check for the request).
 *
 * BUFFERS. density: float32[16 * H * 16], 64-byte aligned, index y + (x + z * 16) * H (a DensityVolume).
 * scratch: dp_terrain_scratch_bytes(H) bytes, 64-byte aligned, one per calling thread: the class bytes
 * (16 * H * 16) then the blocks kernel's DP_BLOCKS_SCRATCH. out: dp_blocks_out_bytes(H / 16) bytes,
 * 64-byte aligned, the format of blocks.h. Nothing is global, nothing is allocated, no libc.
 *
 * RETURN of dp_terrain_chunk: 0, or
 *   DP_TERRAIN_UNRESOLVED (-2): a block needed an aquifer table entry outside the table (bit 6): the output
 *       is wrong; the caller runs the game's own doFill for the chunk instead,
 *   -3 a pointer is null or not 64-byte aligned, -4 / -5: blocks kernel codes (section range, palette
 *       beyond 8 bits: cannot happen with four classes).
 * Not covered, same as the two kernels: a chunk that is not fresh. */
#ifndef TERRAIN_H
#define TERRAIN_H
#include <stdint.h>
#include "aquifer.h"
#include "blocks.h"

#define DP_TERRAIN_MAGIC 0x314e5254u /* "TRN1" little-endian */
#define DP_TERRAIN_VERSION 1u
#define DP_TERRAIN_UNRESOLVED (-2)
#define DP_TERRAIN_CLASSES 4u /* default block, air, water, lava */

struct dp_terrain_params { /* 64 bytes */
    uint32_t magic;        /* DP_TERRAIN_MAGIC */
    uint32_t version;      /* DP_TERRAIN_VERSION */
    uint32_t size;         /* bytes of the whole block, a multiple of 64 (the len given to the check) */
    uint32_t height;       /* blocks: aquifer sy and blocks height */
    uint32_t off_aq, aq_len;  /* the aquifer params block: offset (multiple of 64, >= 64), its own size */
    uint32_t off_bl, bl_len;  /* the blocks params block: offset (multiple of 64), bytes (>= 320) */
    uint32_t reserved[8];
};
_Static_assert(sizeof(struct dp_terrain_params) == 64, "terrain head");

/* 0 when the block is safe to follow, else -1. len is the byte length of the block. */
int dp_terrain_check(const void *params, uint64_t len);

/* scratch bytes of one calling thread for a chunk of this height (a multiple of 16, 16..1024) */
static inline uint64_t dp_terrain_scratch_bytes(uint32_t height) { return 256u * (uint64_t)height + DP_BLOCKS_SCRATCH; }

/* The whole tail of doFill for one chunk. The params block must have passed dp_terrain_check. */
int dp_terrain_chunk(const void *params, const float *density, void *scratch, void *out);
#endif
