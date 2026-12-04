/* sim_entity.h: Phase 4 16-Entity Padded-FP16 -> FP32 MVEX Entity Physics & AABB Collision Engine.
 *
 * Implements Minecraft 26.3 Entity.move() + LivingEntity.travel() + pushEntities() in 16-lane
 * FP32 MVEX registers backed by 64-byte-padded FP16 (CV_F16, KV32_PAD_F16) SoA state arrays:
 *   - Gravity (-0.08 air, -0.02 water/lava, 0 no-gravity), drag (air/water/lava/ground friction),
 *     terminal velocity clamp, and MC |v| < 0.003f zero-velocity deadzone.
 *   - Axis-separated Y -> X -> Z voxel AABB sweep against a local 3D solid-voxel bitmap (or
 *     GDDR5-resident chunk blocks) setting ON_GROUND, COLLIDED_HORIZ, COLLIDED_VERT flags.
 *   - 16-way entity-vs-entity AABB overlap + Minecraft cramming push impulse + VPACKSTORELD
 *     compacted colliding pair list (a << 16 | b).
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_ENTITY_H
#define SIM_ENTITY_H
#include <stdint.h>
#include "dp/kncv32.h"

#define SIM_ENT_MAGIC   0x31544E45u /* "ENT1" */
#define SIM_ENT_VERSION 1u
#define SIM_ENT_MAX     65536u

/* Entity physics flags (uint32_t flags[n]) */
#define ENT_F_ON_GROUND      (1u << 0)
#define ENT_F_IN_WATER       (1u << 1)
#define ENT_F_IN_LAVA        (1u << 2)
#define ENT_F_NO_GRAVITY     (1u << 3)
#define ENT_F_NO_CLIP        (1u << 4)
#define ENT_F_PUSHABLE       (1u << 5)
#define ENT_F_COLLIDED_HORIZ (1u << 6)
#define ENT_F_COLLIDED_VERT  (1u << 7)

/* SoA entity physics block: all FP16 arrays are KV32_PAD_F16(n) elements (64B-aligned multiples of 32). */
struct sim_ent_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t n_ent;       /* entity count (1..SIM_ENT_MAX) */
    uint32_t npad_f16;    /* KV32_PAD_F16(n_ent) */
    uint32_t npad_i32;    /* KV32_PAD_F32(n_ent) */
    /* Offsets from start of state buffer (all 64-byte aligned) */
    uint32_t off_x, off_y, off_z;      /* f16_t[npad_f16]: chunk-local position */
    uint32_t off_vx, off_vy, off_vz;   /* f16_t[npad_f16]: velocity (blocks/tick) */
    uint32_t off_hw, off_hh;           /* f16_t[npad_f16]: half-width & height */
    uint32_t off_slip;                 /* f16_t[npad_f16]: block slipperiness (e.g. 0.6f, ice 0.98f) */
    uint32_t off_flags;                /* uint32_t[npad_i32]: ENT_F_* */
};
_Static_assert(sizeof(struct sim_ent_req) == 64, "sim_ent_req is 1 cache line");

/* Local voxel collision grid: nx * ny * nz uint8_t solidity map (0=passable, 1=solid), origin (ox,oy,oz). */
struct sim_voxel_grid { /* 64 bytes */
    int32_t ox, oy, oz;
    int32_t nx, ny, nz;
    uint32_t solid_off;   /* 64B-aligned offset of uint8_t solid[nz][nx][ny] (0 = flat floor at y=oy) */
    uint32_t pad[9];
};
_Static_assert(sizeof(struct sim_voxel_grid) == 64, "sim_voxel_grid is 1 cache line");

struct sim_ent_out_hdr { /* 64 bytes */
    uint32_t n_stepped;
    uint32_t n_pairs;
    uint32_t n_grounded;
    uint32_t pad[13];
};
_Static_assert(sizeof(struct sim_ent_out_hdr) == 64, "sim_ent_out_hdr is 1 cache line");

int sim_ent_check(const struct sim_ent_req *req, uint64_t state_bytes);
/* Steps all n_ent entities in-place (16-lane FP32 MVEX from/to padded FP16), resolves voxel AABB
 * sweep and entity-vs-entity push, and writes up to max_pairs (+16 slack) colliding (i<<16|j) pairs. */
int sim_ent_step(const struct sim_ent_req *req, uint8_t *state_buf,
                 const struct sim_voxel_grid *grid, const uint8_t *grid_base,
                 struct sim_ent_out_hdr *hdr, int32_t *out_pairs, uint32_t max_pairs);
#endif
