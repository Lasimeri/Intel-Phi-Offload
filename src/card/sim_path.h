/* sim_path.h: Phase 4 16-Lane MVEX Mob/Entity Pathfinding Engine (WalkNodeEvaluator + 3D A*).
 *
 * Evaluates all 16 3D neighbor transitions of the active frontier node in ONE 16-lane MVEX pass
 * (4 cardinal, 4 diagonal, 4 step-up +1Y, 4 drop-down -1Y), applying per-mob PathType malus costs
 * (WALKABLE, WATER, LAVA, DANGER_FIRE, FENCE, BLOCKED) via hardware VPERMD, computing octile/
 * Euclidean f = g + h via VFMADD231PS, and reconstructing compacted 3D waypoint paths.
 *
 * Also includes a 16-voxel MVEX WalkNodeEvaluator classifier converting raw chunk block classes
 * into local 16x16x16 (or 32x16x32) PathType grids.
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_PATH_H
#define SIM_PATH_H
#include <stdint.h>
#include "dp/kncv32.h"

#define SIM_PATH_MAGIC     0x31485450u /* "PTH1" */
#define SIM_PATH_VERSION   1u
#define SIM_PATH_MAX_DIM   32u
#define SIM_PATH_MAX_CELLS (32u * 16u * 32u) /* 16,384 cells max per local nav window */
#define SIM_PATH_MAX_WP    128u

/* Minecraft WalkNodeEvaluator PathType enum (0..15 -> fits directly in 16-lane VPERMD LUT!) */
enum sim_path_type {
    PT_BLOCKED     = 0,
    PT_OPEN        = 1,
    PT_WALKABLE    = 2,
    PT_WATER       = 3,
    PT_LAVA        = 4,
    PT_DANGER_FIRE = 5,
    PT_DAMAGE_FIRE = 6,
    PT_FENCE       = 7,
    PT_TRAPDOOR    = 8,
    PT_COUNT       = 16
};

/* Raw block nav-class bits for 16-voxel PathType classification */
#define NAV_BF_SOLID  (1u << 0)
#define NAV_BF_WATER  (1u << 1)
#define NAV_BF_LAVA   (1u << 2)
#define NAV_BF_FIRE   (1u << 3)
#define NAV_BF_FENCE  (1u << 4)

struct sim_path_agent { /* 64 bytes: one pathfinding request inside local nav grid */
    int32_t sx, sy, sz;     /* start grid coords [0..nx-1, 0..ny-1, 0..nz-1] */
    int32_t gx, gy, gz;     /* goal grid coords */
    uint32_t max_expansions;/* A* node budget (e.g. 200..2048) */
    uint32_t max_wp;        /* max waypoints to write (<= SIM_PATH_MAX_WP) */
    uint32_t out_wp_off;    /* offset in out_buf for uint32_t waypoints (x | y<<8 | z<<16) */
    float    malus_water;   /* per-mob malus (<0 = impassable, 0 = normal, >0 = penalty) */
    float    malus_lava;    /* default -1.0f (impassable), 0.0f for Strider */
    float    malus_fire;    /* default 8.0f / -1.0f */
    uint32_t flags;         /* bit 0: can_swim, bit 1: can_walk_lava */
    uint32_t pad[3];
};
_Static_assert(sizeof(struct sim_path_agent) == 64, "sim_path_agent is 1 cache line");

struct sim_path_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t nx, ny, nz;    /* nav grid dims: nx,nz in 1..32, ny in 1..16 (ny multiple of 16 for classifier) */
    uint32_t grid_off;      /* 64B-aligned uint8_t PathType[nz * nx * ny] (or raw NAV_BF_* if flag bit 0 set) */
    uint32_t flags;         /* bit 0: grid holds raw NAV_BF_* flags -> run 16-lane MVEX WalkNodeEvaluator first */
    uint32_t n_agents;
    uint32_t agents_off;    /* 64B-aligned sim_path_agent[n_agents] */
    uint32_t pad[6];
};
_Static_assert(sizeof(struct sim_path_req) == 64, "sim_path_req is 1 cache line");

struct sim_path_result { /* 16 bytes per agent */
    uint32_t reached;       /* 1 = reached goal, 0 = partial/closest path */
    uint32_t n_wp;          /* number of waypoints written */
    uint32_t expanded;      /* frontier nodes expanded */
    float    final_cost;    /* g-cost of best/goal node */
};
_Static_assert(sizeof(struct sim_path_result) == 16, "sim_path_result is 16 bytes");

/* Caller-provided scratch buffer per slice (>= SIM_PATH_SCRATCH_BYTES, 64B-aligned):
 * holds PathType[16384] + g_cost[16384] + f_cost[16384] + parent[16384] + open_list[16384] + state[16384] */
#define SIM_PATH_SCRATCH_BYTES (320u * 1024u)

int sim_path_check(const struct sim_path_req *req, uint64_t bytes);
/* Classifies raw NAV_BF_* grid -> PathType grid in 16-lane MVEX (16 Y-voxels per vector). */
void sim_path_classify_mvex(const uint8_t *raw_flags, uint8_t *pt_out, uint32_t nx, uint32_t ny, uint32_t nz);
/* Solves all n_agents pathfinding queries using 16-neighbor lockstep MVEX 3D A*. */
int sim_path_solve(const struct sim_path_req *req, const uint8_t *req_buf, void *scratch,
                   uint64_t scratch_bytes, struct sim_path_result *results, uint8_t *out_wp_buf, uint64_t out_wp_bytes);
#endif
