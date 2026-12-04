/* dpworker.h: the worker's request of the density program (request kind 49, K_MC_DP): one block that
 * carries many jobs, each job one run of dp_density (src/card/dp/link.h) over one volume, job i on
 * pool slice i mod nslices. Little-endian; every offset is in bytes from the block's start and a
 * multiple of 64.
 *
 * The request (wrapper/card/vpu/vpu_proto.h, struct vpu_request):
 *     kernel   49
 *     aux_off, aux_len   the block below, in the window
 *     in_off   the bytes of the output (as kind 48 uses the field)
 *     out_off  where the output goes in the window
 *     n        the bytes of scratch the card reserves for the whole request:
 *              slices * head.slice_scratch at least
 *     threads  the slices asked for (the worker runs min(threads, pool threads + 1))
 *
 * The block:
 *     struct dpw_head (64 bytes)
 *     struct dpw_job  (64 bytes each), njobs of them at jobs_off
 *     programs (the blocks of src/card/dp/flatten.h; several jobs may name the same one)
 *     volumes (struct dp_vol, 64 bytes each)
 *
 * The output (in_off bytes):
 *     int32 status[njobs], padded to a multiple of 64: 0, or the DP_E_* code of dp_density
 *     then each job's floats at its out_off: vol.n float32, index y + (x + z * sx) * sy
 *
 * A second job kind, DPW_J_TERRAIN (2), runs on the same pool slice: dp_density over the chunk volume into the slice's scratch, then
 * dp_terrain_chunk (src/card/dp/terrain.h) on those floats, and writes only the finished output block (the blocks.h format) at the job's
 * out_off (zeroed first: the blocks kernel writes only the bytes its counts name). The density floats never leave the card. The job names a terrain params block inside the request block (terr_off, terr_len)
 * that the host built (AquiferTables, then dp_aquifer_prepare). Status word of a terrain job: 0; a DP_E_* code of dp_density (-1 to -6);
 * or DPW_E_TERRAIN_BASE + rc for the terrain kernel return rc (-2 unresolved: -18, the host runs the game's own doFill). Design and
 * sizes: docs/fronts/cardterrain.md. A density job's record is unchanged.
 *
 * A job with host registers (a program that holds DP_OP_HOST nodes) is refused by the check in this
 * version: a folded program of the Flattener for finalDensity has none (docs/fronts/link.md). */
#ifndef DPWORKER_H
#define DPWORKER_H
#include <stdint.h>
#include "worldstore.h"

#define DPW_MAGIC 0x52444850u /* "PHDR" */
#define DPW_VERSION 1u
#define DPW_MAX_JOBS 4096u
#define DPW_J_DENSITY 1u
#define DPW_J_TERRAIN 2u
#define DPW_J_DENSITY_F16 3u /* Compute FP32 in ZMM, downcast directly to 64B-padded FP16 (2x lighter PCIe D2H!) */

/* Resident program handle encoding when dpw_job.prog_off == DPW_PROG_RESIDENT (0xFFFFFFFFu):
 * prog_len = (gen_id << 16) | (slot_id & 0xFFFFu). Eliminates per-request PCIe DMA and verification. */
static inline uint32_t dpw_pack_res(uint32_t slot_id, uint32_t gen_id)
{
    return (gen_id << 16) | (slot_id & 0xFFFFu);
}
static inline uint32_t dpw_res_slot(uint32_t prog_len) { return prog_len & 0xFFFFu; }
static inline uint32_t dpw_res_gen(uint32_t prog_len)  { return prog_len >> 16; }
/* The status word of a terrain job whose terrain kernel returned rc (-2 .. -5) is DPW_E_TERRAIN_BASE + rc, so that it never equals a
 * DP_E_* code of the density (-1 to -6, -2 being DP_E_VOL). rc -2 (unresolved) is DPW_ST_UNRESOLVED. */
#define DPW_E_TERRAIN_BASE (-16)
#define DPW_ST_UNRESOLVED (-18)

struct dpw_head {
    uint32_t magic, version;
    uint32_t njobs, jobs_off;
    uint32_t total_bytes;   /* of the block */
    uint32_t out_bytes;     /* of the output: status words, then every job's floats */
    uint32_t slice_scratch; /* scratch bytes one slice needs: the largest of its jobs (density job: the arena; terrain job: dpw_terrain_job_scratch), a multiple of 64 */
    uint32_t pad[9];
};

struct dpw_job {
    uint32_t kind;                /* DPW_J_DENSITY or DPW_J_TERRAIN */
    uint32_t prog_off, prog_len;  /* the program block */
    uint32_t vol_off;             /* struct dp_vol (a terrain job: 16 x height x 16, steps 1, origin = the aquifer's) */
    uint32_t nhost;               /* must be 0 */
    uint32_t out_off, out_len;    /* in the output: a multiple of 64 past the status words; a density job: at least 4 * vol.npad bytes;
                                   * a terrain job: at least dp_blocks_out_bytes(height / 16) bytes */
    union {
        uint32_t pad[9];          /* zero in a density job */
        struct {                  /* a terrain job (the same 36 bytes) */
            uint32_t terr_off;    /* the terrain params block (terrain.h) inside the request block: a multiple of 64 */
            uint32_t terr_len;    /* its bytes: a multiple of 64, equal to its own size field */
            uint32_t height;      /* blocks: equal to vol.sy and to the params' height */
            uint32_t rsv[6];      /* zero */
        };
    };
};

_Static_assert(sizeof(struct dpw_head) == 64, "head is one line");
_Static_assert(sizeof(struct dpw_job) == 64, "a job is one line");

/* What the worker hands the slices: the pulled block, the output buffer, the scratch and its size. */
struct dpw_ctx {
    const uint8_t *base;
    uint8_t *out;
    uint8_t *scratch;
    uint64_t scratch_bytes;
};

/* 0 when every offset, size, program and arena of the block is safe to follow with nslices slices,
 * out_bytes of output and scratch_bytes of scratch; else -1. Runs before any thread touches the block. */
int dpw_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices);

/* vpu_pool_map's function: (arg = struct dpw_ctx *, slice, nslices). */
void dpw_slice(void *arg, uint32_t slice, uint32_t nslices);

/* Shared per-thread KNC hardware PMU helpers (0x2016 even / 0x2018 odd) for dpworker + pipeline */
void dpw_pmu_begin(uint32_t *out_slot, int *out_fd, uint64_t *out_p0);
void dpw_pmu_end(uint32_t slot, int fd, uint64_t p0, uint64_t jobs_done, uint64_t res_hits);

static inline uint32_t dpw_status_bytes(uint32_t njobs) { return (4u * njobs + 63u) & ~63u; }

/* Scratch one slice needs for a terrain job: [density arena][the chunk's density floats, 4 * npad bytes][dp_terrain_scratch_bytes(height)].
 * arena = dp_density_arena_bytes (a multiple of 64); npad = 256 * height; the terrain part equals dp_terrain_scratch_bytes
 * (256 * height + DP_BLOCKS_SCRATCH, asserted in dpworker.c). Written here without terrain.h so that scalar code can use it. */
static inline uint64_t dpw_terrain_scratch(uint32_t height) { return 256ull * height + 40960ull; }
static inline uint64_t dpw_terrain_job_scratch(uint64_t arena, uint32_t height) { return arena + 4ull * 256ull * height + dpw_terrain_scratch(height); }
static inline uint64_t dpw_density_f16_out_bytes(uint64_t n) { return 2ull * ((n + 31ull) & ~31ull); }
static inline uint64_t dpw_density_f16_scratch(uint64_t arena, uint64_t npad) { return arena + 4ull * npad; }
#endif
