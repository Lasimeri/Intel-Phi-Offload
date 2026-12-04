/* dpworker.c: the worker's side of request kind 49 (K_MC_DP): the check of the request block before
 * any thread follows its offsets, and the function the pool runs, one slice a thread, job i on slice
 * i mod nslices. Two job kinds: DPW_J_DENSITY (dp_density over a volume, the floats go back) and
 * DPW_J_TERRAIN (dp_density over a chunk volume into the slice's scratch, then dp_terrain_chunk on
 * those floats, the output block goes back). Integer code only; freestanding; no global is written.
 * See dpworker.h and docs/fronts/cardterrain.md. */
#include "dpworker.h"
#include "kncv32.h"
#include "link.h"
#include "terrain.h"

_Static_assert(DP_BLOCKS_SCRATCH == 40960u, "dpw_terrain_scratch (dpworker.h) assumes the blocks kernel's scratch");

static inline int aligned64(uint64_t v) { return (v & 63) == 0; }

/* The checks a density job and a terrain job share (volume sanity). 0, or -1; *n gets sx * sy * sz. */
static int vol_ok(const struct dp_vol *v, uint64_t *n)
{
    if (v->sx <= 0 || v->sy <= 0 || v->sz <= 0 || v->sx > 4096 || v->sy > 4096 || v->sz > 4096) return -1;
    *n = (uint64_t)v->sx * (uint64_t)v->sy * (uint64_t)v->sz;
    if (*n > (1u << 24) || v->n != *n || v->npad != ((*n + 15) & ~(uint64_t)15)) return -1;
    return 0;
}

/* One terrain job: the part of the check that reads the params block. 0, or -1. */
static int terrain_job_ok(const uint8_t *base, uint64_t total, const struct dpw_job *j, const struct dp_vol *v, uint32_t *proven_off, uint32_t *proven_len)
{
    if (!aligned64((uintptr_t)base)) return -1; /* the kernels refuse an unaligned params block: refuse the request, not the chunk */
    if (j->height < 16 || j->height > DP_BLOCKS_MAX_HEIGHT || (j->height & 15u)) return -1;
    for (int i = 0; i < 6; i++) if (j->rsv[i]) return -1;
    if (!aligned64(j->terr_off) || !aligned64(j->terr_len) || j->terr_len < sizeof(struct dp_terrain_params)) return -1;
    if ((uint64_t)j->terr_off + j->terr_len > total) return -1;
    if (v->sx != 16 || v->sz != 16 || (uint32_t)v->sy != j->height || v->stepx != 1 || v->stepy != 1 || v->stepz != 1) return -1;
    const uint8_t *tp = base + j->terr_off;
    if (j->terr_off != *proven_off || j->terr_len != *proven_len) { /* a block shared by several jobs is proven once */
        if (dp_terrain_check(tp, j->terr_len) != 0) return -1;
        *proven_off = j->terr_off;
        *proven_len = j->terr_len;
    }
    /* what dp_terrain_check proved is the block; what it cannot know is that the density volume is this block's chunk */
    const struct dp_terrain_params *t = (const struct dp_terrain_params *)tp;
    const struct dp_aquifer_params *a = (const struct dp_aquifer_params *)(tp + t->off_aq);
    if (t->height != j->height) return -1;
    if (a->x0 != v->x0 || a->y0 != v->y0 || a->z0 != v->z0) return -1;
    if (j->out_len < dp_blocks_out_bytes(j->height / 16)) return -1;
    return 0;
}

/* The arena a job needs is found by a planning pass over its program (dp_density_arena_bytes). Measured on the card: about 0.14 ms a
 * job on the worker's one main thread, 15 to 17 ms for a request of 112 to 120 jobs, before any slice starts. The plan depends on the
 * program, the volume's sizes and steps and where its origin lies on the cell grid, not on which chunk it is, so jobs that agree in those
 * share one pass. The origin's class is taken modulo 64 blocks; should a program have cells that do not divide 64, a shared value could be
 * too small for one job, and that job then ends with DP_E_ARENA from dp_density, which proves its arena itself: a job fails, memory does
 * not. */
#define DPW_ARENA_MEMO 32u
struct arena_memo {
    uint32_t prog_off, prog_len;
    int32_t sx, sy, sz, stepx, stepy, stepz;
    uint32_t ax, ay, az;
    int64_t arena;
};

static int64_t arena_of(const uint8_t *prog, uint32_t prog_off, uint32_t prog_len, const struct dp_vol *v, struct arena_memo *memo, uint32_t *nmemo)
{
    const uint32_t ax = (uint32_t)v->x0 & 63u, ay = (uint32_t)v->y0 & 63u, az = (uint32_t)v->z0 & 63u;
    for (uint32_t i = 0; i < *nmemo; i++) {
        const struct arena_memo *m = &memo[i];
        if (m->prog_off == prog_off && m->prog_len == prog_len && m->sx == v->sx && m->sy == v->sy && m->sz == v->sz && m->stepx == v->stepx
            && m->stepy == v->stepy && m->stepz == v->stepz && m->ax == ax && m->ay == ay && m->az == az)
            return m->arena;
    }
    const int64_t arena = dp_density_arena_bytes(prog, prog_len, v);
    if (*nmemo < DPW_ARENA_MEMO)
        memo[(*nmemo)++] = (struct arena_memo){ prog_off, prog_len, v->sx, v->sy, v->sz, v->stepx, v->stepy, v->stepz, ax, ay, az, arena };
    return arena;
}

int dpw_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices)
{
    const struct dpw_head *h = (const struct dpw_head *)base;
    if (len < sizeof *h || h->magic != DPW_MAGIC || h->version != DPW_VERSION) return -1;
    const uint64_t total = h->total_bytes;
    if (total > len || total < sizeof *h) return -1;
    if (h->njobs == 0 || h->njobs > DPW_MAX_JOBS || nslices == 0) return -1;
    if (!aligned64(h->jobs_off) || (uint64_t)h->jobs_off + (uint64_t)h->njobs * sizeof(struct dpw_job) > total) return -1;
    if (h->out_bytes > out_bytes) return -1;
    const uint64_t status = dpw_status_bytes(h->njobs);
    if (status > h->out_bytes) return -1;
    if (!aligned64(h->slice_scratch) || (uint64_t)h->slice_scratch * nslices > scratch_bytes) return -1;
    const struct dpw_job *j = (const struct dpw_job *)(base + h->jobs_off);
    uint32_t checked_off = 0, checked_len = 0; /* the last program proven, so a shared one is proven once */
    uint32_t terr_off = 0, terr_len = 0;       /* the last terrain params block proven */
    struct arena_memo memo[DPW_ARENA_MEMO];
    uint32_t nmemo = 0;
    for (uint32_t i = 0; i < h->njobs; i++) {
        if ((j[i].kind != DPW_J_DENSITY && j[i].kind != DPW_J_TERRAIN && j[i].kind != DPW_J_DENSITY_F16) || j[i].nhost != 0) return -1;
        if (!aligned64(j[i].vol_off) || (uint64_t)j[i].vol_off + sizeof(struct dp_vol) > total) return -1;
        struct dp_vol v = *(const struct dp_vol *)(base + j[i].vol_off);
        uint64_t n;
        if (vol_ok(&v, &n) != 0) return -1;
        if (!aligned64(j[i].out_off) || j[i].out_off < status) return -1;
        if ((uint64_t)j[i].out_off + j[i].out_len > h->out_bytes) return -1;
        if (j[i].kind == DPW_J_DENSITY) {
            if (j[i].out_len < 4 * (uint64_t)v.npad) return -1;
        } else if (j[i].kind == DPW_J_DENSITY_F16) {
            if (j[i].out_len < dpw_density_f16_out_bytes(n)) return -1;
        } else if (terrain_job_ok(base, total, &j[i], &v, &terr_off, &terr_len) != 0) {
            return -1;
        }
        int64_t arena;
        if (j[i].prog_off == DPW_PROG_RESIDENT) {
            const uint32_t slot_id = dpw_res_slot(j[i].prog_len);
            const uint32_t gen_id = dpw_res_gen(j[i].prog_len);
            uint32_t plen = 0;
            const uint8_t *prog = ws_get_dp_prog(slot_id, gen_id, &plen);
            if (!prog) return -1;
            const uint32_t ax = (uint32_t)v.x0 & 63u, ay = (uint32_t)v.y0 & 63u, az = (uint32_t)v.z0 & 63u;
            arena = ws_arena_get(slot_id, gen_id, v.sx, v.sy, v.sz, v.stepx, v.stepy, v.stepz, ax, ay, az);
            if (arena < 0) {
                arena = dp_density_arena_bytes(prog, plen, &v);
                if (arena >= 0) {
                    ws_arena_put(slot_id, gen_id, v.sx, v.sy, v.sz, v.stepx, v.stepy, v.stepz, ax, ay, az, arena);
                }
            }
        } else {
            if (!aligned64(j[i].prog_off) || j[i].prog_len == 0 || (uint64_t)j[i].prog_off + j[i].prog_len > total) return -1;
            const uint8_t *prog = base + j[i].prog_off;
            if (j[i].prog_off != checked_off || j[i].prog_len != checked_len) {
                if (dp_program_check_kernels(prog, j[i].prog_len, dp_link_checks) != 0) return -1;
                checked_off = j[i].prog_off;
                checked_len = j[i].prog_len;
            }
            arena = arena_of(prog, j[i].prog_off, j[i].prog_len, &v, memo, &nmemo);
        }
        if (arena < 0) return -1;
        const uint64_t need = j[i].kind == DPW_J_DENSITY ? (uint64_t)arena
            : (j[i].kind == DPW_J_DENSITY_F16 ? dpw_density_f16_scratch((uint64_t)arena, v.npad)
                                              : dpw_terrain_job_scratch((uint64_t)arena, j[i].height));
        if (need > h->slice_scratch) return -1;
    }
    return 0;
}

#ifdef KNCV_CARD
/* Live per-thread KNC hardware VPU PMU counter (327357-001):
 * KNC supports 1 VPU PMU event per hardware thread, so even OS worker threads measure
 * 0x2016 (VPU_INSTRUCTIONS_EXECUTED) and odd OS worker threads measure 0x2018 (VPU_ELEMENTS_ACTIVE).
 * Thread identity comes from worker.S TLS_INDEX (%fs:8: -1 dispatcher, 0..254 pool threads). */
struct knc_perf_attr {
    uint32_t type;
    uint32_t size;
    uint64_t config;
    uint64_t sample_period;
    uint64_t sample_type;
    uint64_t read_format;
    uint64_t flags;
    uint32_t wakeup_events;
    uint32_t bp_type;
    uint64_t config1;
    uint64_t config2;
    uint64_t branch_sample_type;
    uint64_t sample_regs_user;
    uint32_t sample_stack_user;
    uint32_t clockid;
    uint64_t sample_regs_intr;
    uint32_t aux_watermark;
    uint16_t sample_max_stack;
    uint16_t reserved_2;
};

static int g_pmu_fd[256]; /* 0 = unopened, >0 = fd+1, -1 = unavailable */

static inline int64_t dp_sys5(int64_t nr, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5)
{
    int64_t ret;
    register int64_t r10 __asm__("r10") = a4;
    register int64_t r8  __asm__("r8")  = a5;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8)
                         : "rcx", "r11", "memory");
    return ret;
}

static inline uint32_t knc_thread_slot(void)
{
    int64_t idx;
    __asm__("movq %%fs:8, %0" : "=r"(idx));
    return (uint32_t)(idx + 1);
}

static inline int knc_pmu_get_fd(uint32_t slot)
{
    if (slot >= 256u) return -1;
    int st = g_pmu_fd[slot];
    if (st > 0) return st - 1;
    if (st < 0) return -1;
    struct knc_perf_attr attr;
    uint64_t *aw = (uint64_t *)&attr;
    for (uint32_t k = 0; k < sizeof(attr) / 8u; k++) aw[k] = 0;
    attr.type = 4u; /* PERF_TYPE_RAW */
    attr.size = 64u; /* PERF_ATTR_SIZE_VER0: accepted by every Linux kernel */
    attr.config = (slot & 1u) ? 0x2018ULL : 0x2016ULL;
    attr.flags = (1ULL << 5) | (1ULL << 6); /* exclude_kernel | exclude_hv */
    int64_t fd = dp_sys5(298, (int64_t)(uintptr_t)&attr, 0, -1, -1, 0);
    if (fd < 0) {
        g_pmu_fd[slot] = -1;
        return -1;
    }
    g_pmu_fd[slot] = (int)fd + 1;
    return (int)fd;
}

static inline uint64_t knc_pmu_read(int fd)
{
    uint64_t val = 0;
    if (fd >= 0) (void)dp_sys5(0, fd, (int64_t)(uintptr_t)&val, 8, 0, 0);
    return val;
}
#endif

void dpw_pmu_begin(uint32_t *out_slot, int *out_fd, uint64_t *out_p0)
{
#ifdef KNCV_CARD
    const uint32_t tslot = knc_thread_slot();
    const int pfd = knc_pmu_get_fd(tslot);
    *out_slot = tslot;
    *out_fd = pfd;
    *out_p0 = knc_pmu_read(pfd);
#else
    *out_slot = 0u;
    *out_fd = -1;
    *out_p0 = 0ULL;
#endif
}

void dpw_pmu_end(uint32_t slot, int fd, uint64_t p0, uint64_t jobs_done, uint64_t res_hits)
{
#ifdef KNCV_CARD
    const uint64_t p1 = knc_pmu_read(fd);
    const uint64_t pd = (fd >= 0 && p1 >= p0) ? (p1 - p0) : 0ULL;
    ws_pmu_record((slot & 1u) ? 0ULL : pd, (slot & 1u) ? pd : 0ULL, jobs_done, res_hits);
#else
    (void)slot; (void)fd; (void)p0;
    ws_pmu_record(0ULL, 0ULL, jobs_done, res_hits);
#endif
}

void dpw_slice(void *arg, uint32_t slice, uint32_t nslices)
{
    const struct dpw_ctx *c = arg;
    const struct dpw_head *h = (const struct dpw_head *)c->base;
    const struct dpw_job *j = (const struct dpw_job *)(c->base + h->jobs_off);
    int32_t *status = (int32_t *)c->out;
    uint8_t *arena = c->scratch + (uint64_t)slice * h->slice_scratch;
    uint64_t jobs_done = 0, res_hits = 0;
#ifdef KNCV_CARD
    const uint32_t tslot = knc_thread_slot();
    const int pfd = knc_pmu_get_fd(tslot);
    const uint64_t p0 = knc_pmu_read(pfd);
#endif
    for (uint32_t i = slice; i < h->njobs; i += nslices) {
        struct dp_vol v = *(const struct dp_vol *)(c->base + j[i].vol_off);
        const uint8_t *prog;
        uint32_t plen;
        int is_res = 0;
        uint32_t rslot = 0, rgen = 0;
        if (j[i].prog_off == DPW_PROG_RESIDENT) {
            rslot = dpw_res_slot(j[i].prog_len);
            rgen = dpw_res_gen(j[i].prog_len);
            prog = ws_get_dp_prog(rslot, rgen, &plen);
            if (!prog) { status[i] = DP_E_CHECK; continue; }
            is_res = 1;
            res_hits++;
        } else {
            prog = c->base + j[i].prog_off;
            plen = j[i].prog_len;
        }
        jobs_done++;
        if (j[i].kind == DPW_J_DENSITY) {
            status[i] = dp_density_checked(prog, plen, &v, 0, arena, h->slice_scratch, (float *)(c->out + j[i].out_off));
            continue;
        }
        if (j[i].kind == DPW_J_DENSITY_F16) {
            int64_t ab = -1;
            if (is_res) {
                const uint32_t ax = (uint32_t)v.x0 & 63u, ay = (uint32_t)v.y0 & 63u, az = (uint32_t)v.z0 & 63u;
                ab = ws_arena_get(rslot, rgen, v.sx, v.sy, v.sz, v.stepx, v.stepy, v.stepz, ax, ay, az);
            }
            if (ab < 0) ab = dp_density_arena_bytes(prog, plen, &v);
            if (ab < 0) { status[i] = (int32_t)ab; continue; }
            float *density = (float *)(arena + ab);
            int rc = dp_density_checked(prog, plen, &v, 0, arena, (uint64_t)ab, density);
            if (rc != 0) { status[i] = rc; continue; }
            /* Hardware KNC CV_F16 streaming downcast: 16 FP32 ZMM -> 32B FP16 non-temporal store (2x lighter PCIe D2H!) */
            uint16_t *dst16 = (uint16_t *)(c->out + j[i].out_off);
            const uint32_t np16 = KV32_PAD_F16(v.n);
            static const float KF_ZERO = 0.0f;
            const v16f vz = bc_f(&KF_ZERO);
            uint32_t k = 0;
            for (; k + 16u <= v.npad; k += 16u) {
                st_f16_nrngo(dst16 + k, *(const v16f *)(density + k));
            }
            for (; k < np16; k += 16u) {
                st_f16_nrngo(dst16 + k, vz);
            }
            kv32_fence();
            status[i] = 0;
            continue;
        }
        /* DPW_J_TERRAIN: [arena][density floats][terrain scratch] in this slice's scratch, all 64-byte aligned */
        int64_t ab = -1;
        if (is_res) {
            const uint32_t ax = (uint32_t)v.x0 & 63u, ay = (uint32_t)v.y0 & 63u, az = (uint32_t)v.z0 & 63u;
            ab = ws_arena_get(rslot, rgen, v.sx, v.sy, v.sz, v.stepx, v.stepy, v.stepz, ax, ay, az);
        }
        if (ab < 0) ab = dp_density_arena_bytes(prog, plen, &v);
        if (ab < 0) { status[i] = (int32_t)ab; continue; }
        float *density = (float *)(arena + ab);
        void *tscratch = arena + ab + 4ull * v.npad;
        int rc = dp_density_checked(prog, plen, &v, 0, arena, (uint64_t)ab, density);
        if (rc != 0) { status[i] = rc; continue; }
        ws_zero_mvex(c->out + j[i].out_off, j[i].out_len);
        rc = dp_terrain_chunk(c->base + j[i].terr_off, density, tscratch, c->out + j[i].out_off);
        status[i] = rc ? DPW_E_TERRAIN_BASE + rc : 0;
    }
#ifdef KNCV_CARD
    const uint64_t p1 = knc_pmu_read(pfd);
    const uint64_t pd = (pfd >= 0 && p1 >= p0) ? (p1 - p0) : 0ULL;
    ws_pmu_record((tslot & 1u) ? 0ULL : pd, (tslot & 1u) ? pd : 0ULL, jobs_done, res_hits);
#else
    ws_pmu_record(0ULL, 0ULL, jobs_done, res_hits);
#endif
}
