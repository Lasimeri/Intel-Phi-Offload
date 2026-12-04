/* worldstore.h: 12 GiB GDDR5 Resident World Program & Chunk Cache Store (K_MC_WORLD_UPLOAD, kind 50).
 *
 * Eliminates repeated per-request PCIe DMA of immutable world state (261 KB finalDensity program,
 * aquifer programs, 57 KB surface rule tree, biome/opacity/AO/UV LUTs) and provides a zero-swap,
 * 2 MiB hugepage-backed resident chunk slab cache (up to 12 GiB = ~49,152 chunks, holding an entire
 * 96-chunk render distance = 37,249 chunks directly inside 174-181 GB/s GDDR5).
 *
 * Freestanding C: 0 x87, 0 FP64 (*pd), 16-lane MVEX streaming copy/zero (vmovnrngoaps). */
#ifndef WORLDSTORE_H
#define WORLDSTORE_H

#include <stdint.h>

#define WS_MAGIC        0x5357434Du /* "MCWS" */
#define WS_VERSION      1u
#define WS_MAX_SLOTS    64u
#define WS_ARENA_MEMO   16u
#define WS_MAX_CACHE_MB          12288u /* Optional upper ceiling: 12 GiB GDDR5, strictly zero swap */
#define WS_DEFAULT_THIN_CACHE_MB 256u   /* Thin streaming ring default: 256 MiB (1,024 slabs, 48x lighter) */

/* Sub-operations for K_MC_WORLD_UPLOAD (kind 50) */
#define WS_OP_PUT_PROG   1u /* Upload immutable program/LUT into slot_id (verified once on upload) */
#define WS_OP_INIT_CACHE 2u /* Allocate/resize resident chunk slab cache up to max_mb (2 MiB hugepages) */
#define WS_OP_QUERY      3u /* Query resident store + chunk cache + PMU telemetry */
#define WS_OP_CLEAR      4u /* Release program slots (and optionally chunk cache if flags & 1) */

/* Flags for WS_OP_PUT_PROG */
#define WS_F_DP_PROG     1u /* Verify payload with dp_program_check_kernels() on upload */

/* Sentinel in struct dpw_job.prog_off meaning "read program from GDDR resident store" */
#define DPW_PROG_RESIDENT 0xFFFFFFFFu

/* Request header (64 bytes, followed by payload at offset 64 for WS_OP_PUT_PROG) */
struct ws_req {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t slot_id;     /* 0..63 for PUT_PROG */
    uint32_t gen_id;      /* monotonic generation id chosen by host */
    uint32_t flags;       /* WS_F_* */
    uint32_t payload_len; /* bytes at +64 (PUT_PROG) */
    uint32_t max_mb;      /* INIT_CACHE: max MiB (<= 12288) */
    uint32_t chunk_bytes; /* INIT_CACHE: bytes per chunk slab (multiple of 64) */
    uint32_t pad[7];
};

/* Reply block (128 bytes, returned in out_buf) */
struct ws_reply {
    int32_t  status;       /* 0 OK, <0 error */
    uint32_t op;
    uint32_t slot_id;
    uint32_t gen_id;
    uint32_t prog_slots_used;
    uint32_t huge_backed;  /* 1 if hugepage-backed, 0 fallback */
    uint64_t fnv1a64;      /* FNV-1a 64-bit integrity hash of uploaded payload */
    uint64_t prog_bytes;   /* total bytes pinned in program store */
    uint64_t cache_cap_bytes;
    uint64_t cache_chunks_cap;
    uint64_t cache_chunks_used;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t resident_prog_hits;
    uint64_t pmu_vpu_inst; /* 0x2016 sum across worker slices */
    uint64_t pmu_vpu_elem; /* 0x2018 sum across worker slices */
    uint64_t pad[3];
};

/* 64-byte hardware PMU & resident telemetry snapshot published at ctrl + VPU_OFF_MC_PMU (512) */
struct mc_pmu_stats {
    uint64_t vpu_inst;          /* 0x2016 VPU_INSTRUCTIONS_EXECUTED (summed across even worker threads) */
    uint64_t vpu_elem;          /* 0x2018 VPU_ELEMENTS_ACTIVE (summed across odd worker threads; elem/inst = avg lanes) */
    uint64_t jobs_done;         /* total DP/terrain/pipeline jobs completed */
    uint64_t resident_hits;     /* jobs served from GDDR resident programs */
    uint64_t ring_completed;    /* requests completed via 4-slot async ring */
    uint64_t gddr_prog_bytes;   /* immutable world state pinned in GDDR5 */
    uint64_t gddr_cache_bytes;  /* chunk cache capacity pinned in GDDR5 */
    uint64_t pad;
};

_Static_assert(sizeof(struct ws_req) == 64, "ws_req is 1 cache line");
_Static_assert(sizeof(struct ws_reply) == 128, "ws_reply is 2 cache lines");
_Static_assert(sizeof(struct mc_pmu_stats) == 64, "mc_pmu_stats is 1 cache line");

/* Main dispatcher entry point for K_MC_WORLD_UPLOAD (kind 50) */
int ws_handle(const uint8_t *req_buf, uint64_t req_len, uint8_t *out_buf, uint64_t out_len);

/* O(1) resident program lookup for dpw_check / dpw_slice / gfx_mvex */
const uint8_t *ws_get_prog(uint32_t slot_id, uint32_t gen_id, uint32_t *out_len);
const uint8_t *ws_get_prog_any(uint32_t slot_id, uint32_t *out_len, uint32_t *out_gen);
/* Same, requiring WS_F_DP_PROG (already verified by dp_program_check_kernels on upload) */
const uint8_t *ws_get_dp_prog(uint32_t slot_id, uint32_t gen_id, uint32_t *out_len);
/* Public 2 MiB hugepage GDDR5 allocator shared with Partition 1 gfx_world resident ring */
void *ws_alloc_gddr_public(uint64_t bytes, uint64_t *actual_cap, uint32_t *is_huge);

/* Per-slot cached dp_density_arena_bytes lookup (returns -1 on miss) */
int64_t ws_arena_get(uint32_t slot_id, uint32_t gen_id, int32_t sx, int32_t sy, int32_t sz,
                     int32_t stepx, int32_t stepy, int32_t stepz, uint32_t ax, uint32_t ay, uint32_t az);
void ws_arena_put(uint32_t slot_id, uint32_t gen_id, int32_t sx, int32_t sy, int32_t sz,
                  int32_t stepx, int32_t stepy, int32_t stepz, uint32_t ax, uint32_t ay, uint32_t az, int64_t arena);

/* O(1) resident chunk slab cache (up to 12 GiB GDDR5, Phases 3/5/6/7) */
uint8_t *ws_chunk_find(int32_t dim, int32_t cx, int32_t cz);
uint8_t *ws_chunk_alloc(int32_t dim, int32_t cx, int32_t cz);
uint32_t ws_chunk_stride(void);

/* 16-lane MVEX streaming zero & copy (vmovnrngoaps, 64-byte aligned, multiple of 64 bytes) */
void ws_zero_mvex(void *dst, uint64_t bytes);
void ws_copy_mvex(void *dst, const void *src, uint64_t bytes);

/* Worker PMU telemetry accumulator (written to ctrl + 512 by worker.S) */
extern struct mc_pmu_stats g_mc_pmu;
void ws_pmu_record(uint64_t vpu_inst_delta, uint64_t vpu_elem_delta, uint64_t jobs_delta, uint64_t res_hits_delta);
void ws_pmu_note_ring(void);
void ws_pmu_snapshot(void *dst64);

#endif /* WORLDSTORE_H */
