/* gameplay.h: Phase 4 unified MVEX Gameplay & Feature Engine dispatcher (K_MC_GAMEPLAY, kind 52).
 *
 * Dispatches batched jobs across up to 240 KNC worker threads with live per-thread KNC PMU
 * telemetry (0x2016 / 0x2018) and zero-upload GDDR5 WorldStore chunk slab integration:
 *   GP_OP_FEATURES (1): 16-lane ellipsoid ore blobs & 16-column vegetation/feature masks
 *   GP_OP_ENTITY   (2): 16-entity padded-FP16->FP32 gravity/drag/voxel-AABB sweep + entity push
 *   GP_OP_MOB      (3): 16-mob target scoring, 16-ray 3D DDA LOS, despawn matrix, CombatRules
 *   GP_OP_PATH     (4): 16-voxel PathType classifier + 16-neighbor lockstep 3D A* pathfinder
 *   GP_OP_FLUID    (5): 16-voxel water & lava cellular automaton + obsidian/cobble/stone reactions
 *   GP_OP_INV      (6): 16-slot Hillis-Steele prefix-sum stack merge, comparator, batch crafting
 *   GP_OP_VILLAGER (7): 16-offer MerchantOffer pricing, Hero discount, demand restock, trade lock
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef GAMEPLAY_H
#define GAMEPLAY_H
#include <stdint.h>

#define GP_MAGIC    0x3150474Du /* "MGP1" */
#define GP_VERSION  1u
#define GP_MAX_JOBS 4096u

enum gp_op {
    GP_OP_FEATURES = 1u,
    GP_OP_ENTITY   = 2u,
    GP_OP_MOB      = 3u,
    GP_OP_PATH     = 4u,
    GP_OP_FLUID    = 5u,
    GP_OP_INV        = 6u,
    GP_OP_VILLAGER   = 7u,
    GP_OP_F16_STREAM = 8u
};

struct gp_head { /* 64 bytes */
    uint32_t magic, version;
    uint32_t njobs, jobs_off;
    uint32_t total_bytes;
    uint32_t out_bytes;
    uint32_t slice_scratch; /* scratch bytes per slice (multiple of 64) */
    uint32_t flags;
    uint32_t pad[8];
};
_Static_assert(sizeof(struct gp_head) == 64, "gp_head is 1 cache line");

struct gp_job { /* 64 bytes */
    uint32_t op;          /* GP_OP_* */
    uint32_t flags;       /* bit 0: read/write chunk blocks from GDDR5 WorldStore(dim,cx,cz) */
    int32_t  dim, cx, cz; /* optional WorldStore chunk key (GP_OP_FEATURES) */
    uint32_t req_off, req_len;   /* sub-op request header + payload inside request block */
    uint32_t aux_off, aux_len;   /* optional secondary payload (e.g. sim_voxel_grid or inline blocks) */
    uint32_t out_off, out_len;   /* output region in out_buf (past status[njobs]) */
    uint32_t pad[5];
};
_Static_assert(sizeof(struct gp_job) == 64, "gp_job is 1 cache line");

struct gp_ctx {
    const uint8_t *base;
    uint8_t *out;
    uint8_t *scratch;
    uint64_t scratch_bytes;
};

static inline uint64_t gp_status_bytes(uint32_t njobs) { return ((uint64_t)njobs * 4u + 63u) & ~(uint64_t)63u; }

int gp_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices);
void gp_slice(void *ctx, int slice, int nslices);
#endif
