/* pipeline.h: Phase 3 fused worldgen pipeline (K_MC_PIPELINE, request kind 51).
 *
 * Executes up to 5 fused stages per chunk on a single card worker thread with zero intermediate
 * PCIe round-trips:
 *   1. PIP_F_DENSITY  : dp_density_checked() from GDDR5 WorldStore resident program slot
 *   2. PIP_F_AQUIFER  : dp_aquifer_chunk() -> uint8_t cls[256 * H] in slice scratch
 *   3. PIP_F_SURFACE  : 16-lane MVEX cls->u16 state unpack + dp_surface_run() (pure FP32 MVEX)
 *   4. PIP_F_CARVE    : dp_carve_chunk() 16-lane MVEX ellipsoid carving over uint16_t blocks
 *   5. PIP_F_PIN_GDDR : ws_chunk_alloc(dim, cx, cz) + ws_copy_mvex() pins final blocks & heightmap
 *                       into the 12 GiB hugepage GDDR5 WorldStore slab cache for Phases 4-7!
 *   6. PIP_F_PACK_OUT : emits either compact dp_blocks_chunk() sections or (if PIP_F_EMIT_U16)
 *                       final uint16_t blocks + int32_t heightmap into out_buf.
 *
 * Little-endian, 64-byte aligned, freestanding, 0 x87, 0 FP64 (*pd), 0 host SSE/AVX. */
#ifndef PIPELINE_H
#define PIPELINE_H
#include <stdint.h>
#include "worldstore.h"
#include "dpworker.h"

#define PIP_MAGIC    0x31504950u /* "PIP1" */
#define PIP_VERSION  1u
#define PIP_MAX_JOBS 4096u

/* Stage flags (pip_job.flags) */
#define PIP_F_DENSITY  (1u << 0)
#define PIP_F_AQUIFER  (1u << 1)
#define PIP_F_SURFACE  (1u << 2)
#define PIP_F_CARVE    (1u << 3)
#define PIP_F_PIN_GDDR (1u << 4)
#define PIP_F_PACK_OUT (1u << 5)
#define PIP_F_EMIT_U16 (1u << 6) /* with PIP_F_PACK_OUT: write hm[256] + u16 blocks[256*H] instead of dp_blocks */

/* Resident GDDR5 chunk slab layout (lives inside 256 KiB WorldStore slab; leaves 62 KiB for Phase 5 light!) */
#define WS_SLAB_MAGIC 0x31424C53u /* "SLB1" */
struct ws_chunk_slab_hdr { /* 64 bytes */
    uint32_t magic;
    int32_t  dim, cx, cz;
    uint32_t height;
    int32_t  min_y;
    uint32_t flags;
    uint32_t gen;
    uint32_t hm_off;     /* 64 */
    uint32_t blocks_off; /* 1088 (= 64 + 1024, 64-byte aligned!) */
    uint32_t light_off;  /* reserved for Phase 5 */
    uint32_t pad[5];
};
_Static_assert(sizeof(struct ws_chunk_slab_hdr) == 64, "slab header is 1 cache line");

static inline uint64_t ws_chunk_slab_bytes(uint32_t height)
{
    return 64u + 1024u + (uint64_t)256u * (uint64_t)height * 2u;
}

struct pip_head { /* 64 bytes */
    uint32_t magic, version;
    uint32_t njobs, jobs_off;
    uint32_t total_bytes;
    uint32_t out_bytes;
    uint32_t slice_scratch; /* scratch bytes per slice, multiple of 64 */
    uint32_t flags;
    uint32_t pad[8];
};
_Static_assert(sizeof(struct pip_head) == 64, "pip_head is 1 cache line");

struct pip_job { /* 128 bytes */
    uint32_t flags;        /* PIP_F_* */
    int32_t  dim, cx, cz;  /* chunk key for GDDR5 WorldStore slab pinning */
    uint32_t height;       /* 16..4096, multiple of 16 */
    uint32_t prog_off, prog_len;     /* density program (DPW_PROG_RESIDENT or inline) */
    uint32_t vol_off;                /* struct dp_vol (64B) */
    uint32_t terr_off, terr_len;     /* struct dp_terrain_params (aquifer + blocks) */
    uint32_t sparam_off, sparam_len; /* surface PARAMS (DPW_PROG_RESIDENT or inline) */
    uint32_t schunk_off, schunk_len; /* surface CHUNK block (inline) */
    uint32_t carve_off, carve_len;   /* struct dp_carve_params (inline) */
    uint32_t out_off, out_len;       /* output offset past status[] */
    uint16_t cls_to_state[4];        /* maps aquifer class [0..3] -> surface state id */
    uint32_t pad[12];
};
_Static_assert(sizeof(struct pip_job) == 128, "pip_job is 2 cache lines");

struct pip_ctx {
    const uint8_t *base;
    uint8_t *out;
    uint8_t *scratch;
    uint64_t scratch_bytes;
};

static inline uint64_t pip_status_bytes(uint32_t njobs) { return ((uint64_t)njobs * 4u + 63u) & ~(uint64_t)63u; }

/* Scratch layout per slice (all 64-byte aligned):
 *   [0]               density float[256*H]   (or arena if larger)
 *   [off_arena]       density arena (arena_bytes)
 *   [off_cls]         uint8_t cls[256*H]
 *   [off_blocks]      uint16_t blocks[256*H]
 *   [off_bscr]        DP_BLOCKS_SCRATCH (40960 B)
 */
static inline uint64_t pip_job_scratch(uint64_t arena_bytes, uint32_t height)
{
    const uint64_t n = 256u * (uint64_t)height;
    const uint64_t dens = (n * 4u + 63u) & ~(uint64_t)63u;
    const uint64_t aren = (arena_bytes + 63u) & ~(uint64_t)63u;
    const uint64_t cls  = (n + 63u) & ~(uint64_t)63u;
    const uint64_t blks = (n * 2u + 63u) & ~(uint64_t)63u;
    return dens + aren + cls + blks + 40960u;
}

int pip_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices);
void pip_slice(void *ctx, int slice, int nslices);
#endif
