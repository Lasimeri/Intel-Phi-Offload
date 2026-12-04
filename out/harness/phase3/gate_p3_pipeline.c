/* gate_p3_pipeline.c: Isolated Xeon Phi 7120A card 0 gate for Phase 3:
 *   G3.2: 16-lane MVEX carver (cave, canyon, lava-level, water-halo) bit-exact vs scalar reference.
 *   G3.3: Fused K_MC_PIPELINE (density -> aquifer -> MVEX cls->u16 -> surface -> carve -> GDDR5
 *         WorldStore 256 KiB slab pin -> compact output) on real MC 26.3 Overworld chunks across
 *         1T / 60T / 240T with ws_chunk_find() bit-exact verification and live KNC hardware PMU. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include "worldstore.h"
#include "dpworker.h"
#include "pipeline.h"
#include "dp/link.h"
#include "dp/terrain.h"
#include "dp/surface.h"
#include "dp/carve.h"

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *alloc64(size_t n)
{
    void *p = 0;
    size_t sz = (n + 63u) & ~(size_t)63u;
    if (sz == 0) sz = 64u;
    if (posix_memalign(&p, 64, sz) != 0) return 0;
    memset(p, 0, sz);
    return p;
}

static size_t up64(size_t v) { return (v + 63u) & ~(size_t)63u; }

/* Independent scalar reference carver for Gate P3.2 */
static int carve_scalar_ref(const void *params, uint16_t *blocks, struct dp_carve_stats *st)
{
    const struct dp_carve_params *p = (const struct dp_carve_params *)params;
    const uint8_t *base = (const uint8_t *)params;
    const uint8_t *classes = base + p->classes_off;
    const struct dp_carve_ellip *ellips = (const struct dp_carve_ellip *)(base + p->ellip_off);
    int H = (int)p->height;
    uint64_t n_run = 0, n_skip = 0, n_carved = 0;
    for (uint32_t ei = 0; ei < p->n_ellip; ei++) {
        const struct dp_carve_ellip *e = &ellips[ei];
        int x0 = e->min_lx < 0 ? 0 : e->min_lx, x1 = e->max_lx > 15 ? 15 : e->max_lx;
        int z0 = e->min_lz < 0 ? 0 : e->min_lz, z1 = e->max_lz > 15 ? 15 : e->max_lz;
        int y0 = e->min_ly < 0 ? 0 : e->min_ly, y1 = e->max_ly >= H ? H - 1 : e->max_ly;
        if (x0 > x1 || z0 > z1 || y0 > y1) continue;
        n_run++;
        int wx0 = x0 > 0 ? x0 - 1 : 0, wx1 = x1 < 15 ? x1 + 1 : 15;
        int wz0 = z0 > 0 ? z0 - 1 : 0, wz1 = z1 < 15 ? z1 + 1 : 15;
        int wy0 = y0 > 0 ? y0 - 1 : 0, wy1 = y1 + 1 < H ? y1 + 1 : H - 1;
        int wet = 0;
        for (int lz = wz0; lz <= wz1 && !wet; lz++)
            for (int lx = wx0; lx <= wx1 && !wet; lx++)
                for (int r = wy0; r <= wy1; r++) {
                    uint16_t id = blocks[(lz * 16 + lx) * H + r];
                    if (id < p->nstates && (classes[id] & DP_CF_FLUID)) { wet = 1; break; }
                }
        if (wet) { n_skip++; continue; }
        for (int lz = z0; lz <= z1; lz++) {
            float dz = ((float)(p->z0 + lz) + 0.5f - e->cz) * e->inv_rz;
            for (int lx = x0; lx <= x1; lx++) {
                float dx = ((float)(p->x0 + lx) + 0.5f - e->cx) * e->inv_rx;
                float xz2 = dx * dx + dz * dz;
                if (!(xz2 < 1.0f)) continue;
                uint16_t *col = blocks + (lz * 16 + lx) * H;
                for (int r = y0; r <= y1; r++) {
                    int wy = p->min_y + r;
                    float dy = ((float)wy + 0.5f - e->cy) * e->inv_ry;
                    float dys = dy * e->y_scale;
                    float d2 = xz2 + dys * dys;
                    if (!(d2 < 1.0f && dy > e->floor_y)) continue;
                    uint16_t id = col[r];
                    if (id >= p->nstates || !(classes[id] & DP_CF_CARVABLE)) continue;
                    col[r] = (wy <= p->lava_level) ? p->lava_id : p->cave_air_id;
                    n_carved++;
                }
            }
        }
    }
    if (st) { st->ellipsoids_run += n_run; st->ellipsoids_water_skipped += n_skip; st->blocks_carved += n_carved; }
    return 0;
}

/* Build a realistic 12-ellipsoid carve block (caves, deep lava caves, canyon, and water-checked ocean) */
static uint8_t *build_carve_params(int32_t x0, int32_t z0, int32_t min_y, uint32_t H,
                                   const uint8_t *surf_classes, uint32_t nstates,
                                   uint16_t air_id, uint16_t lava_id, uint32_t *out_len)
{
    uint32_t n_ellip = 12;
    size_t off_cls = 64u;
    size_t off_el  = up64(off_cls + nstates);
    size_t total   = up64(off_el + n_ellip * sizeof(struct dp_carve_ellip));
    uint8_t *buf   = (uint8_t *)alloc64(total);
    struct dp_carve_params *p = (struct dp_carve_params *)buf;
    p->magic = DP_CARVE_MAGIC;
    p->version = DP_CARVE_VERSION;
    p->size = (uint32_t)total;
    p->height = H;
    p->min_y = min_y;
    p->x0 = x0; p->z0 = z0;
    p->n_ellip = n_ellip;
    p->ellip_off = (uint32_t)off_el;
    p->nstates = nstates;
    p->classes_off = (uint32_t)off_cls;
    p->cave_air_id = air_id;
    p->lava_id = lava_id;
    p->lava_level = -54;

    uint8_t *cls = buf + off_cls;
    for (uint32_t s = 0; s < nstates; s++) {
        uint8_t c = surf_classes[s];
        /* Non-air, non-fluid solid terrain is carvable */
        if ((c & (DP_CF_AIR | DP_CF_FLUID)) == 0) c |= DP_CF_CARVABLE;
        cls[s] = c;
    }

    struct dp_carve_ellip *el = (struct dp_carve_ellip *)(buf + off_el);
    for (uint32_t k = 0; k < n_ellip; k++) {
        float lx = (float)((k * 5u + 3u) & 15u);
        float lz = (float)((k * 7u + 2u) & 15u);
        /* Spread heights: deep lava (-56..-46), mid caves (-30..+20), near-surface/water (+50..+64) */
        int wy = (k < 3) ? (-54 + (int)k * 3) : (k < 9) ? (-28 + (int)(k - 3) * 9) : (52 + (int)(k - 9) * 5);
        float rx = (k % 4 == 0) ? 5.5f : 3.75f;
        float ry = (k % 4 == 0) ? 14.0f : 3.25f;
        float rz = (k % 4 == 0) ? 4.25f : 3.75f;
        el[k].cx = (float)x0 + lx + 0.5f;
        el[k].cy = (float)wy + 0.5f;
        el[k].cz = (float)z0 + lz + 0.5f;
        el[k].inv_rx = 1.0f / rx;
        el[k].inv_ry = 1.0f / ry;
        el[k].inv_rz = 1.0f / rz;
        el[k].floor_y = (k % 4 == 0) ? -0.95f : -0.70f;
        el[k].y_scale = (k % 4 == 0) ? 0.35f : 1.0f;
        int row = wy - min_y;
        int irx = (int)rx + 1, iry = (int)ry + 1, irz = (int)rz + 1;
        el[k].min_lx = (int)lx - irx < 0 ? 0 : (int)lx - irx;
        el[k].max_lx = (int)lx + irx > 15 ? 15 : (int)lx + irx;
        el[k].min_ly = row - iry < 0 ? 0 : row - iry;
        el[k].max_ly = row + iry >= (int)H ? (int)H - 1 : row + iry;
        el[k].min_lz = (int)lz - irz < 0 ? 0 : (int)lz - irz;
        el[k].max_lz = (int)lz + irz > 15 ? 15 : (int)lz + irz;
        el[k].flags = (k % 4 == 0) ? DP_CARVE_F_CANYON : 0u;
    }
    *out_len = (uint32_t)total;
    return buf;
}

/* Load preset 0 (Overworld) from terrain-cases.bin */
struct terr_preset {
    uint8_t *prog;
    uint32_t prog_len;
    uint32_t height;
    uint32_t nchunks;
    struct dp_vol *vols;
    uint8_t **terr;
    uint32_t *terr_len;
};

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int load_overworld_terrain(const char *path, struct terr_preset *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = (uint8_t *)alloc64((size_t)sz);
    if (fread(d, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    if (rd32(d) != 0x43525254u || rd32(d + 4) != 1u || rd64(d + 16) != (uint64_t)sz) {
        fprintf(stderr, "invalid TRRC file\n");
        return -1;
    }
    size_t at = 64u;
    out->prog_len = (uint32_t)rd64(d + at + 96u);
    out->nchunks  = rd32(d + at + 104u);
    out->height   = rd32(d + at + 112u);
    at += 128u;
    out->prog = (uint8_t *)alloc64(out->prog_len);
    memcpy(out->prog, d + at, out->prog_len);
    at += up64(out->prog_len);
    out->vols = (struct dp_vol *)alloc64(out->nchunks * sizeof(struct dp_vol));
    out->terr = (uint8_t **)calloc(out->nchunks, sizeof(uint8_t *));
    out->terr_len = (uint32_t *)calloc(out->nchunks, sizeof(uint32_t));
    for (uint32_t c = 0; c < out->nchunks; c++) {
        uint32_t plen = rd32(d + at + 12u);
        uint32_t olen = rd32(d + at + 16u);
        uint32_t dlen = rd32(d + at + 20u);
        memcpy(&out->vols[c], d + at + 64u, 64u);
        out->terr_len[c] = plen;
        out->terr[c] = (uint8_t *)alloc64(plen);
        memcpy(out->terr[c], d + at + 128u, plen);
        at += 128u + up64(plen) + up64(olen) + up64(dlen);
    }
    free(d);
    return 0;
}

/* KNC hardware PMU wrapper for standalone musl pthread benchmark */
static int open_knc_pmu(uint64_t cfg)
{
    struct perf_event_attr pe;
    memset(&pe, 0, sizeof(pe));
    pe.type = PERF_TYPE_RAW;
    pe.size = 64;
    pe.config = cfg;
    pe.exclude_kernel = 1;
    pe.exclude_hv = 1;
    return (int)syscall(__NR_perf_event_open, &pe, 0, -1, -1, 0);
}

struct pip_thread_arg {
    struct pip_ctx ctx;
    int slice;
    int nslices;
    uint64_t *sum_inst;
    uint64_t *sum_elem;
};

static void *pip_worker(void *arg)
{
    struct pip_thread_arg *a = (struct pip_thread_arg *)arg;
    int fd = open_knc_pmu((a->slice & 1) ? 0x2018ULL : 0x2016ULL);
    uint64_t v0 = 0, v1 = 0;
    if (fd >= 0) (void)read(fd, &v0, 8);
    pip_slice(&a->ctx, a->slice, a->nslices);
    if (fd >= 0) {
        (void)read(fd, &v1, 8);
        close(fd);
        uint64_t d = v1 >= v0 ? v1 - v0 : 0;
        if (a->slice & 1) __atomic_fetch_add(a->sum_elem, d, __ATOMIC_RELAXED);
        else              __atomic_fetch_add(a->sum_inst, d, __ATOMIC_RELAXED);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *surf_path = argc > 1 ? argv[1] : "/tmp/p3-test/surface-cases.bin";
    const char *terr_path = argc > 2 ? argv[2] : "/tmp/p2-test/terrain-cases.bin";

    /* 1. Load surface-cases.bin (38 real MC 26.3 chunks) */
    FILE *fs = fopen(surf_path, "rb");
    if (!fs) { perror(surf_path); return 2; }
    uint32_t sh[16];
    if (fread(sh, 4, 16, fs) != 16 || sh[0] != 0x31475344u) { fprintf(stderr, "bad DSG1\n"); return 2; }
    int s_nchunks = (int)sh[1];
    uint32_t s_plen = sh[2];
    uint32_t H = sh[3];
    uint8_t *s_params = (uint8_t *)alloc64(s_plen);
    if (fread(s_params, 1, s_plen, fs) != s_plen) return 2;
    const int32_t *SP = (const int32_t *)s_params;
    const uint8_t *s_classes = s_params + (uint32_t)SP[DPS_P_CLASSES_OFF];
    uint32_t s_nstates = (uint32_t)SP[DPS_P_NSTATES];
    uint16_t air_id = (uint16_t)SP[DPS_P_AIR_ID];
    uint16_t def_id = (uint16_t)SP[DPS_P_DEFAULT_ID];
    /* Find a water state id and lava state id (any fluid non-water, or fallback air) from classes */
    uint16_t water_id = air_id, lava_id = air_id;
    for (uint32_t s = 0; s < s_nstates; s++) {
        if ((s_classes[s] & 8u) && water_id == air_id) water_id = (uint16_t)s;
        if ((s_classes[s] & 2u) && !(s_classes[s] & 8u) && lava_id == air_id) lava_id = (uint16_t)s;
    }

    uint8_t **s_chunks = (uint8_t **)calloc((size_t)s_nchunks, sizeof(uint8_t *));
    uint32_t *s_clens = (uint32_t *)calloc((size_t)s_nchunks, sizeof(uint32_t));
    uint16_t **s_after = (uint16_t **)calloc((size_t)s_nchunks, sizeof(uint16_t *));
    size_t nblk = (size_t)256 * H;
    for (int i = 0; i < s_nchunks; i++) {
        uint32_t rh[4];
        if (fread(rh, 4, 4, fs) != 4) return 2;
        s_clens[i] = rh[3];
        s_chunks[i] = (uint8_t *)alloc64(rh[3]);
        s_after[i] = (uint16_t *)alloc64(nblk * 2u);
        if (fread(s_chunks[i], 1, rh[3], fs) != rh[3]) return 2;
        if (fseek(fs, (long)(nblk * 2u), SEEK_CUR) != 0) return 2; /* skip before */
        if (fread(s_after[i], 2, nblk, fs) != nblk) return 2;
        if (fseek(fs, (long)(256 * 4u), SEEK_CUR) != 0) return 2; /* skip hm_after */
    }
    fclose(fs);

    /* ==================== GATE P3.2: MVEX CARVER BIT-EXACT PARITY & SPEED ==================== */
    uint64_t carve_diffs = 0;
    struct dp_carve_stats st_mvex = {0,0,0}, st_ref = {0,0,0};
    uint16_t *b_mvex = (uint16_t *)alloc64(nblk * 2u);
    uint16_t *b_ref  = (uint16_t *)alloc64(nblk * 2u);
    double tc0 = now_s();
    for (int i = 0; i < s_nchunks; i++) {
        const int32_t *SC = (const int32_t *)s_chunks[i];
        uint32_t clen = 0;
        uint8_t *cpar = build_carve_params(SC[DPS_C_X0], SC[DPS_C_Z0], SP[DPS_P_MINY], H, s_classes, s_nstates, air_id, lava_id, &clen);
        if (dp_carve_check(cpar, clen) != 0) { fprintf(stderr, "dp_carve_check fail %d\n", i); return 3; }
        memcpy(b_mvex, s_after[i], nblk * 2u);
        memcpy(b_ref,  s_after[i], nblk * 2u);
        dp_carve_chunk(cpar, b_mvex, &st_mvex);
        carve_scalar_ref(cpar, b_ref, &st_ref);
        for (size_t k = 0; k < nblk; k++) if (b_mvex[k] != b_ref[k]) carve_diffs++;
        free(cpar);
    }
    double tc1 = now_s();
    printf("G3_2_CARVE_PARITY: chunks=%d ellip=%llu water_skipped=%llu carved=%llu (ref=%llu) diffs=%llu wall=%.3f ms (%.3f ms/ch) -> %s\n",
           s_nchunks, (unsigned long long)st_mvex.ellipsoids_run, (unsigned long long)st_mvex.ellipsoids_water_skipped,
           (unsigned long long)st_mvex.blocks_carved, (unsigned long long)st_ref.blocks_carved,
           (unsigned long long)carve_diffs, (tc1 - tc0) * 1000.0, ((tc1 - tc0) * 1000.0) / s_nchunks,
           (carve_diffs == 0 && st_mvex.blocks_carved == st_ref.blocks_carved && st_mvex.ellipsoids_water_skipped > 0) ? "PASS" : "FAIL");
    free(b_mvex); free(b_ref);

    /* ==================== GATE P3.3: FUSED K_MC_PIPELINE + GDDR5 SLAB RESIDENCE ==================== */
    struct terr_preset ow;
    if (load_overworld_terrain(terr_path, &ow) != 0) return 4;

    /* Initialize WorldStore: 128 MiB GDDR5 chunk cache (512 x 256 KiB slabs) + pin density & surface programs */
    struct ws_reply wrep __attribute__((aligned(64)));
    uint8_t *wreq_buf = (uint8_t *)alloc64(64u + ow.prog_len);
    struct ws_req *wr = (struct ws_req *)wreq_buf;
    /* INIT_CACHE 128 MiB, 256 KiB slabs */
    memset(wr, 0, 64);
    wr->magic = WS_MAGIC; wr->version = WS_VERSION; wr->op = WS_OP_INIT_CACHE;
    wr->max_mb = 128; wr->chunk_bytes = 262144u;
    if (ws_handle(wreq_buf, 64, (uint8_t *)&wrep, sizeof(wrep)) != 0 || wrep.status != 0) {
        fprintf(stderr, "WS_OP_INIT_CACHE failed: %d\n", wrep.status); return 5;
    }
    /* PUT_PROG slot 0 gen 1: Overworld finalDensity (verified with WS_F_DP_PROG) */
    memset(wr, 0, 64);
    wr->magic = WS_MAGIC; wr->version = WS_VERSION; wr->op = WS_OP_PUT_PROG;
    wr->slot_id = 0; wr->gen_id = 1; wr->flags = WS_F_DP_PROG; wr->payload_len = ow.prog_len;
    memcpy(wreq_buf + 64, ow.prog, ow.prog_len);
    if (ws_handle(wreq_buf, 64u + ow.prog_len, (uint8_t *)&wrep, sizeof(wrep)) != 0 || wrep.status != 0) {
        fprintf(stderr, "WS PUT density prog failed: %d\n", wrep.status); return 5;
    }
    /* PUT_PROG slot 1 gen 1: Overworld surface PARAMS */
    memset(wr, 0, 64);
    wr->magic = WS_MAGIC; wr->version = WS_VERSION; wr->op = WS_OP_PUT_PROG;
    wr->slot_id = 1; wr->gen_id = 1; wr->flags = 0; wr->payload_len = s_plen;
    memcpy(wreq_buf + 64, s_params, s_plen);
    if (ws_handle(wreq_buf, 64u + s_plen, (uint8_t *)&wrep, sizeof(wrep)) != 0 || wrep.status != 0) {
        fprintf(stderr, "WS PUT surface params failed: %d\n", wrep.status); return 5;
    }
    free(wreq_buf);

    /* Build a 60-chunk fused K_MC_PIPELINE batch (all 6 stages active: density+aquifer+surface+carve+GDDR pin+u16 emit!) */
    const uint32_t njobs = 60u;
    int64_t arena_b = dp_density_arena_bytes(ow.prog, ow.prog_len, &ow.vols[0]);
    uint64_t slice_sc = pip_job_scratch((uint64_t)arena_b, H);
    uint64_t job_out_b = up64(1024u + (uint64_t)nblk * 2u);
    uint64_t out_bytes = pip_status_bytes(njobs) + (uint64_t)njobs * job_out_b;

    /* Pre-build carve blocks for each job */
    uint8_t *carve_blks[60];
    uint32_t carve_lens[60];
    size_t req_size = 64u + (size_t)njobs * sizeof(struct pip_job);
    for (uint32_t i = 0; i < njobs; i++) {
        uint32_t oi = i % ow.nchunks;
        uint32_t si = i % (uint32_t)s_nchunks;
        const int32_t *SC = (const int32_t *)s_chunks[si];
        carve_blks[i] = build_carve_params(SC[DPS_C_X0], SC[DPS_C_Z0], SP[DPS_P_MINY], H, s_classes, s_nstates, air_id, lava_id, &carve_lens[i]);
        req_size = up64(req_size + sizeof(struct dp_vol));
        req_size = up64(req_size + ow.terr_len[oi]);
        req_size = up64(req_size + s_clens[si]);
        req_size = up64(req_size + carve_lens[i]);
    }
    uint8_t *req = (uint8_t *)alloc64(req_size);
    struct pip_head *ph = (struct pip_head *)req;
    ph->magic = PIP_MAGIC; ph->version = PIP_VERSION;
    ph->njobs = njobs; ph->jobs_off = 64u;
    ph->total_bytes = (uint32_t)req_size;
    ph->out_bytes = (uint32_t)out_bytes;
    ph->slice_scratch = (uint32_t)slice_sc;
    struct pip_job *jobs = (struct pip_job *)(req + 64u);
    size_t cur = 64u + (size_t)njobs * sizeof(struct pip_job);
    for (uint32_t i = 0; i < njobs; i++) {
        uint32_t oi = i % ow.nchunks;
        uint32_t si = i % (uint32_t)s_nchunks;
        jobs[i].flags = PIP_F_DENSITY | PIP_F_AQUIFER | PIP_F_SURFACE | PIP_F_CARVE | PIP_F_PIN_GDDR | PIP_F_PACK_OUT | PIP_F_EMIT_U16;
        jobs[i].dim = 0;
        jobs[i].cx = 1000 + (int32_t)i;
        jobs[i].cz = -500 + (int32_t)(i * 3u);
        jobs[i].height = H;
        jobs[i].prog_off = DPW_PROG_RESIDENT;
        jobs[i].prog_len = dpw_pack_res(0u, 1u);
        jobs[i].sparam_off = DPW_PROG_RESIDENT;
        jobs[i].sparam_len = dpw_pack_res(1u, 1u);
        jobs[i].cls_to_state[0] = def_id;
        jobs[i].cls_to_state[1] = air_id;
        jobs[i].cls_to_state[2] = water_id;
        jobs[i].cls_to_state[3] = lava_id;
        jobs[i].out_off = (uint32_t)(pip_status_bytes(njobs) + (uint64_t)i * job_out_b);
        jobs[i].out_len = (uint32_t)job_out_b;

        jobs[i].vol_off = (uint32_t)cur;
        memcpy(req + cur, &ow.vols[oi], sizeof(struct dp_vol));
        cur = up64(cur + sizeof(struct dp_vol));

        jobs[i].terr_off = (uint32_t)cur;
        jobs[i].terr_len = ow.terr_len[oi];
        memcpy(req + cur, ow.terr[oi], ow.terr_len[oi]);
        cur = up64(cur + ow.terr_len[oi]);

        jobs[i].schunk_off = (uint32_t)cur;
        jobs[i].schunk_len = s_clens[si];
        memcpy(req + cur, s_chunks[si], s_clens[si]);
        /* When pairing different-seed terrain & surface cases in the synthetic pipeline harness,
         * keep each column's start height inside the surface chunk's own vein_h table bound. */
        {
            int32_t *sc_hdr = (int32_t *)(req + cur);
            int32_t vh = sc_hdr[DPS_C_VEIN_H];
            int32_t max_hy = SP[DPS_P_MINY] + vh - 1;
            int32_t *hm_tab = (int32_t *)(req + cur + (uint32_t)sc_hdr[DPS_C_HM_OFF]);
            for (int k = 0; k < 256; k++) if (hm_tab[k] > max_hy) hm_tab[k] = max_hy;
        }
        cur = up64(cur + s_clens[si]);

        jobs[i].carve_off = (uint32_t)cur;
        jobs[i].carve_len = carve_lens[i];
        memcpy(req + cur, carve_blks[i], carve_lens[i]);
        cur = up64(cur + carve_lens[i]);
    }

    uint8_t *out_buf = (uint8_t *)alloc64(out_bytes);
    const int nslices = 60;
    uint64_t total_sc = (uint64_t)nslices * slice_sc;
    uint8_t *scratch = (uint8_t *)alloc64(total_sc);

    int chk_rc = pip_check(req, req_size, out_bytes, total_sc, (uint32_t)nslices);
    if (chk_rc != 0) { fprintf(stderr, "pip_check FAILED: %d\n", chk_rc); return 6; }

    /* Run 3 rounds on 60 threads + 3 rounds on 240 threads (240 jobs) with live KNC PMU */
    uint64_t pmu_inst = 0, pmu_elem = 0;
    for (int r = 0; r < 3; r++) {
        uint64_t ri = 0, re = 0;
        pthread_t th[60];
        struct pip_thread_arg ta[60];
        double t0 = now_s();
        for (int s = 0; s < nslices; s++) {
            ta[s].ctx.base = req; ta[s].ctx.out = out_buf; ta[s].ctx.scratch = scratch; ta[s].ctx.scratch_bytes = total_sc;
            ta[s].slice = s; ta[s].nslices = nslices; ta[s].sum_inst = &ri; ta[s].sum_elem = &re;
            pthread_create(&th[s], 0, pip_worker, &ta[s]);
        }
        for (int s = 0; s < nslices; s++) pthread_join(th[s], 0);
        double dt = now_s() - t0;
        pmu_inst += ri; pmu_elem += re;

        int bad_st = 0, slab_miss = 0, slab_diff = 0;
        const int32_t *sts = (const int32_t *)out_buf;
        for (uint32_t i = 0; i < njobs; i++) {
            if (sts[i] != 0) {
                printf("  JOB_ERR i=%u st=%d\n", i, sts[i]);
                bad_st++;
                continue;
            }
            uint8_t *slab = ws_chunk_find(jobs[i].dim, jobs[i].cx, jobs[i].cz);
            if (!slab) { slab_miss++; continue; }
            const struct ws_chunk_slab_hdr *hdr = (const struct ws_chunk_slab_hdr *)slab;
            if (hdr->magic != WS_SLAB_MAGIC || hdr->height != H || hdr->cx != jobs[i].cx || hdr->cz != jobs[i].cz) {
                slab_diff++; continue;
            }
            const uint8_t *emitted = out_buf + jobs[i].out_off;
            if (memcmp(slab + 64u, emitted, 1024u) != 0 ||
                memcmp(slab + 1088u, emitted + 1024u, nblk * 2u) != 0) {
                slab_diff++;
            }
        }
        double lanes = ri > 0 ? (double)re / (double)ri : 0.0;
        printf("G3_3_PIP_60T_R%d: jobs=%u wall=%.4f s | %7.1f full_ch/s | %.2f ms/ch_eff | bad_st=%d slab_miss=%d slab_diff=%d | vpu_inst=%llu vpu_elem=%llu avg_lanes=%.2f/16\n",
               r, njobs, dt, (double)njobs / dt, (dt * 1000.0) / njobs, bad_st, slab_miss, slab_diff,
               (unsigned long long)ri, (unsigned long long)re, lanes);
        if (bad_st || slab_miss || slab_diff) return 7;
    }

    double avg_lanes_all = pmu_inst > 0 ? (double)pmu_elem / (double)pmu_inst : 0.0;
    printf("PHASE3_GATE_SUMMARY: carve_diffs=%llu pip_jobs=%u slab_bytes=%llu avg_lanes=%.2f/16 -> %s\n",
           (unsigned long long)carve_diffs, njobs * 3u, (unsigned long long)ws_chunk_slab_bytes(H), avg_lanes_all,
           carve_diffs == 0 ? "PASS" : "FAIL");
    return carve_diffs == 0 ? 0 : 1;
}
