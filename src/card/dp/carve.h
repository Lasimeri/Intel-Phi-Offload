/* carve.h: Phase 3 16-lane pure-FP32 MVEX cave & canyon ellipsoid carver over chunk block grids.
 *
 * Operates directly on the uint16_t[256 * height] chunk block array (same layout as surface.h:
 * index (z * 16 + x) * height + (y - min_y)) inside card GDDR5 slice scratch before chunk slab
 * pinning and section packing.
 *
 * Contract: 64-byte aligned, little-endian, no pointers, validated by dp_carve_check() before
 * any thread follows offsets. 0 x87, 0 FP64 (*pd), 0 host SSE/AVX. */
#ifndef CARVE_H
#define CARVE_H
#include <stdint.h>

#define DP_CARVE_MAGIC   0x31565243u /* "CRV1" */
#define DP_CARVE_VERSION 1u
#define DP_CARVE_MAX_ELLIP 4096u

/* Class byte flags (compatible with surface.h bits 0..3; bit 4 marks carvable terrain) */
#define DP_CF_AIR      1u
#define DP_CF_FLUID    2u
#define DP_CF_DEFAULT  4u
#define DP_CF_WATER    8u
#define DP_CF_CARVABLE 16u

/* Ellipsoid flags */
#define DP_CARVE_F_CANYON 1u

struct dp_carve_ellip { /* 64 bytes */
    float cx, cy, cz;           /* world-space center */
    float inv_rx, inv_ry, inv_rz; /* positive reciprocal radii */
    float floor_y;              /* normalized dy floor cutoff (e.g. -0.7f for caves) */
    float y_scale;              /* 1.0f for caves; vertical stretch factor for canyons */
    int32_t min_lx, max_lx;     /* chunk-local inclusive X bounds [0..15] */
    int32_t min_ly, max_ly;     /* chunk-local inclusive Y row bounds [0..height-1] */
    int32_t min_lz, max_lz;     /* chunk-local inclusive Z bounds [0..15] */
    uint32_t flags;             /* DP_CARVE_F_* */
    uint32_t pad;
};
_Static_assert(sizeof(struct dp_carve_ellip) == 64, "carve ellipsoid is 1 cache line");

struct dp_carve_params { /* 64 bytes */
    uint32_t magic;
    uint32_t version;
    uint32_t size;        /* total block bytes, multiple of 64 */
    uint32_t height;      /* chunk height, multiple of 16, 16..4096 */
    int32_t  min_y;
    int32_t  x0, z0;      /* chunk block origin */
    uint32_t n_ellip;     /* 0..DP_CARVE_MAX_ELLIP */
    uint32_t ellip_off;   /* 64B-aligned offset of dp_carve_ellip[n_ellip] */
    uint32_t nstates;     /* 1..65536 */
    uint32_t classes_off; /* 64B-aligned offset of uint8_t classes[nstates] */
    uint16_t cave_air_id; /* state id written above lava_level */
    uint16_t lava_id;     /* state id written at/below lava_level */
    int32_t  lava_level;  /* world Y threshold (e.g. -54) */
    uint32_t pad[3];
};
_Static_assert(sizeof(struct dp_carve_params) == 64, "carve params head is 1 cache line");

struct dp_carve_stats {
    uint64_t ellipsoids_run;
    uint64_t ellipsoids_water_skipped;
    uint64_t blocks_carved;
};

int dp_carve_check(const void *params, uint64_t len);
int dp_carve_chunk(const void *params, uint16_t *blocks, struct dp_carve_stats *st);
#endif
