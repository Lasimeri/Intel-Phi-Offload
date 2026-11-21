/* blocks.h: the block-storage and heightmap kernel of the terrain stage (front "blocks").
 *
 * WHAT IT REPLACES. In Minecraft 26.3 NoiseBasedChunkGenerator.doFill walks z (0..15), x (0..15),
 * y from the top block down, asks the aquifer for the block, skips a block that is exactly the
 * generator's AIR state, and otherwise calls LevelChunkSection.setBlockState(x, y, z, state, false)
 * and Heightmap.update(x, y, z, state) for OCEAN_FLOOR_WG and WORLD_SURFACE_WG (and, when the aquifer
 * schedules fluid updates and the state holds a fluid, ChunkAccess.markPosForPostProcessing). This
 * kernel produces, from one byte a block (the class of the state), exactly what that loop leaves in
 * a fresh chunk: per section the palette (kind, entries in order), the bit width, the packed longs and
 * the four counters; the raw longs of both heightmaps; the post-processing positions. The contract
 * of "exactly" is docs/fronts/blocks.md section 5.
 *
 * INPUT. cls[(x + z * 16) * height + y]: one byte a block, y counted from min_y (the order of a
 * DensityVolume with sx = sz = 16: index y + (x + z * 16) * height). cls is 64-byte aligned.
 * A class is an index 0..nclasses-1 into params.flags; a byte >= nclasses is an error (-2).
 *
 * PRECONDITION. The sections and heightmaps being replaced are fresh (the state right after
 * ProtoChunk construction): every section holds only the container's initial state, no heightmap has
 * been written. The kernel does not read the chunk.
 *
 * THREADS. dp_blocks_section is one section on one thread (sections are independent), dp_blocks_heightmaps
 * is the two heightmaps on one thread; dp_blocks_chunk runs all of them in turn. Each caller thread
 * passes a scratch of DP_BLOCKS_SCRATCH bytes, 64-byte aligned. Nothing is global, nothing is allocated,
 * no libc is used. Integer code only.
 *
 * Two bodies per hot loop, one result: dp_blocks_*_ref are the scalar reference (the game's algorithm,
 * step for step); dp_blocks_section / dp_blocks_heightmaps use the vectors of kncv.h and fall back to
 * the reference when a section needs a palette resize (more than 16 distinct states). */
#ifndef BLOCKS_H
#define BLOCKS_H
#include <stdint.h>
#include "kncv.h"
#include "mcdensity.h"

#define DP_BLOCKS_MAGIC 0x314b4c42u /* "BLK1" little-endian */
#define DP_BLOCKS_VERSION 1u
#define DP_BLOCKS_MAX_CLASSES 254u  /* 255 names the container's initial state when it is not a class */
#define DP_BLOCKS_FOREIGN 255u
#define DP_BLOCKS_MAX_HEIGHT 1024u  /* blocks; 64 sections */
#define DP_BLOCKS_MAX_SECTIONS 64u

/* class flags, one byte a class */
#define DP_BF_SKIP 0x01u  /* the state is the generator's AIR: doFill never writes it */
#define DP_BF_AIR 0x02u   /* BlockState.isAir() */
#define DP_BF_FLUID 0x04u /* !getFluidState().isEmpty() */
#define DP_BF_TICK 0x08u  /* BlockState.isRandomlyTicking() */
#define DP_BF_FTICK 0x10u /* getFluidState().isRandomlyTicking() */
#define DP_BF_OF 0x20u    /* Heightmap.Types.OCEAN_FLOOR_WG.isOpaque() */
#define DP_BF_WS 0x40u    /* Heightmap.Types.WORLD_SURFACE_WG.isOpaque() */
#define DP_BF_USED 0x7fu

struct dp_blocks_params { /* 320 bytes, little-endian, no pointers */
    uint32_t magic;       /* DP_BLOCKS_MAGIC */
    uint32_t version;     /* DP_BLOCKS_VERSION */
    uint32_t nclasses;    /* 1..254 */
    uint32_t height;      /* blocks, a multiple of 16, 16..1024 */
    int32_t min_y;        /* a multiple of 16 (informational: heights are relative to it) */
    uint32_t init_class;  /* class of the container's initial state, or DP_BLOCKS_FOREIGN */
    uint32_t init_flags;  /* flags of the initial state (must equal flags[init_class] when it is a class) */
    uint32_t schedule_fluid; /* Aquifer.shouldScheduleFluidUpdate() for the whole chunk: 0 or 1 (must be 0 when post_bit is 1) */
    uint32_t post_bit;    /* 0: a class byte is a class. 1: bit 7 of a class byte is that block's shouldScheduleFluidUpdate() (the aquifer's own byte),
                           * the class is the low 7 bits (nclasses 1..127), and a written block of a FLUID class with bit 7 set is marked for
                           * post-processing. A class byte whose low 7 bits are >= nclasses (the aquifer's 0x40 UNRESOLVED bit) is -2. */
    uint32_t reserved[7];
    uint8_t flags[256];   /* flags[c] for c < nclasses, 0 beyond */
};
_Static_assert(sizeof(struct dp_blocks_params) == 320, "params size");

/* One section's result: 32 bytes. kind and bits are the game's: kind 0 SingleValuePalette (bits 0, no
 * longs), 1 LinearPalette (bits 4), 2 HashMapPalette (bits 5..8). counts: nonEmptyBlockCount,
 * fluidCount, tickingBlockCount, tickingFluidCount as the game's shorts. */
struct dp_blocks_sec {
    uint32_t kind;
    uint32_t bits;
    uint32_t npal;      /* palette entries; palette[i] is a class, DP_BLOCKS_FOREIGN for the initial state when it is no class */
    uint32_t nlongs;    /* longs of the packed storage (SimpleBitStorage.getRaw().length), 0 for kind 0 */
    int16_t counts[4];
    uint32_t npost;     /* post-processing positions of this section, in doFill order */
    uint32_t pad;
};
_Static_assert(sizeof(struct dp_blocks_sec) == 32, "section record size");

/* Output block, every region 64-byte aligned:
 *   0                  header: u32 magic, nsec, hm_bits, hm_nlongs
 *   64                 struct dp_blocks_sec [nsec]
 *   pal_off            u8 palette[nsec][256]
 *   longs_off          u64 longs[nsec][512]   (little-endian: low word first)
 *   post_off           u16 post[nsec][4096]   (packOffsetCoordinates: x | (y & 15) << 4 | z << 8)
 *   hm_off             u64 hm[2][64]          ([0] OCEAN_FLOOR_WG, [1] WORLD_SURFACE_WG)
 */
#define DP_BLOCKS_ALIGN(n) (((n) + 63u) & ~(uint64_t)63u)
#define DP_BLOCKS_PAL_STRIDE 256u
#define DP_BLOCKS_LONGS_STRIDE 512u
#define DP_BLOCKS_POST_STRIDE 4096u
#define DP_BLOCKS_HM_STRIDE 64u

static inline uint64_t dp_blocks_pal_off(uint32_t nsec) { return DP_BLOCKS_ALIGN(64u + 32u * (uint64_t)nsec); }
static inline uint64_t dp_blocks_longs_off(uint32_t nsec) { return dp_blocks_pal_off(nsec) + DP_BLOCKS_ALIGN(256u * (uint64_t)nsec); }
static inline uint64_t dp_blocks_post_off(uint32_t nsec) { return dp_blocks_longs_off(nsec) + 4096u * (uint64_t)nsec; }
static inline uint64_t dp_blocks_hm_off(uint32_t nsec) { return dp_blocks_post_off(nsec) + 8192u * (uint64_t)nsec; }
static inline uint64_t dp_blocks_out_bytes(uint32_t nsec) { return dp_blocks_hm_off(nsec) + 2u * 512u; }

#define DP_BLOCKS_SCRATCH 40960u /* bytes, 64-byte aligned */

/* 0 when the params block is safe to follow, else -1. len is the byte length of the block. */
int dp_blocks_check(const void *params, uint64_t len);

/* The three below return 0, -2 (a class byte >= nclasses), -3 (misaligned scratch, cls or out), -4 (section out of range). */
int dp_blocks_section(const struct dp_blocks_params *p, const uint8_t *cls, uint32_t s, void *scratch, void *out);
int dp_blocks_section_ref(const struct dp_blocks_params *p, const uint8_t *cls, uint32_t s, void *scratch, void *out);
int dp_blocks_heightmaps(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out);
int dp_blocks_heightmaps_ref(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out);
/* header, every section, both heightmaps; out has dp_blocks_out_bytes(height / 16) bytes */
int dp_blocks_chunk(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out);
int dp_blocks_chunk_ref(const struct dp_blocks_params *p, const uint8_t *cls, void *scratch, void *out);
#endif
