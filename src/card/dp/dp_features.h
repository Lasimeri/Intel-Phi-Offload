/* features.h: Phase 4 16-lane MVEX ellipsoid ore blobs (OreFeature) & 16-column batchable
 * vegetation/surface feature placement masks with VPACKSTORELD stream-compacted edit queues.
 *
 * Operates directly on GDDR5-resident chunk slabs (ws_chunk_find) or inline uint16_t[256*H]
 * grids. 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef FEATURES_H
#define FEATURES_H
#include <stdint.h>

#define DP_FEAT_MAGIC    0x31544546u /* "FET1" */
#define DP_FEAT_VERSION  1u
#define DP_FEAT_MAX_BLOBS 2048u

/* Block class flags for ore target replacement & surface feature eligibility */
#define DP_FF_STONE_ORE_REPL   (1u << 0) /* stone/granite/diorite/andesite */
#define DP_FF_DEEP_ORE_REPL    (1u << 1) /* deepslate/tuff */
#define DP_FF_NETHER_ORE_REPL  (1u << 2) /* netherrack/basalt/blackstone */
#define DP_FF_SURFACE_SOIL     (1u << 3) /* grass/dirt/podzol/moss/mud */
#define DP_FF_SURFACE_SAND     (1u << 4) /* sand/red_sand */
#define DP_FF_AIR              (1u << 5) /* air/cave_air */

/* Compacted edit word: bits [0..3]=lx, [4..7]=lz, [8..19]=row (0..4095), [20..31]=block_id_low12
 * Full edit record: 2 x uint32_t (pos_packed, state_id) emitted via packstore_i32. */
struct dp_ore_blob { /* 64 bytes */
    float cx, cy, cz;       /* world-space ellipsoid center */
    float inv_rx, inv_ry, inv_rz; /* positive reciprocal radii */
    int32_t min_lx, max_lx; /* chunk-local inclusive X [0..15] */
    int32_t min_ly, max_ly; /* chunk-local inclusive row [0..H-1] */
    int32_t min_lz, max_lz; /* chunk-local inclusive Z [0..15] */
    uint16_t ore_stone_id;  /* block state written when DP_FF_STONE_ORE_REPL */
    uint16_t ore_deep_id;   /* block state written when DP_FF_DEEP_ORE_REPL */
    uint32_t target_mask;   /* bitmask of replaceable DP_FF_* flags */
    uint32_t pad[2];
};
_Static_assert(sizeof(struct dp_ore_blob) == 64, "dp_ore_blob is 1 cache line");

struct dp_veg_rule { /* 64 bytes */
    uint32_t biome_mask[4]; /* 128-bit allowed biome bitmask */
    int32_t  min_y, max_y;  /* inclusive world Y bounds */
    uint32_t soil_mask;     /* required DP_FF_* flag on block at y-1 */
    uint32_t chance_u24;    /* Xoroshiro next24 < chance_u24 places feature (0..16777216) */
    uint64_t seed_lo, seed_hi; /* positional Xoroshiro128++ seed */
    uint16_t feature_id;    /* feature tag emitted into placement list */
    uint16_t min_headroom;  /* required air blocks above surface (1..16) */
    uint32_t pad[3];
};
_Static_assert(sizeof(struct dp_veg_rule) == 64, "dp_veg_rule is 1 cache line");

struct dp_feat_params { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t height;
    int32_t  min_y, x0, z0;
    uint32_t n_blobs, blobs_off;
    uint32_t n_veg, veg_off;
    uint32_t nstates, classes_off;
    uint32_t biomes_off;    /* uint8_t[256] top-of-column biome id (64B-aligned) */
    uint32_t hm_off;        /* int32_t[256] WORLD_SURFACE_WG first free y (64B-aligned) */
    uint32_t max_edits;     /* capacity of out_pos / out_state arrays (must have +16 slack) */
};
_Static_assert(sizeof(struct dp_feat_params) == 64, "dp_feat_params is 1 cache line");

struct dp_feat_out_hdr { /* 64 bytes */
    uint32_t n_ore_edits;
    uint32_t n_veg_spots;
    uint32_t overflow;
    uint32_t pad[13];
};
_Static_assert(sizeof(struct dp_feat_out_hdr) == 64, "dp_feat_out_hdr is 1 cache line");

int dp_feat_check(const void *params, uint64_t len);
/* Runs ore blobs (mutating blocks in place + emitting compacted pos/state lists) and 16-column
 * vegetation placement masks. out_pos and out_state must have (max_edits + 16) int32 capacity. */
int dp_feat_run(const void *params, uint16_t *blocks, struct dp_feat_out_hdr *hdr,
                int32_t *out_pos, int32_t *out_state, int32_t *out_veg_pos, int32_t *out_veg_id);
#endif
