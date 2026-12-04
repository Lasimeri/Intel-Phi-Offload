/* pipeline.c: Phase 3 fused on-card chunk worldgen pipeline (K_MC_PIPELINE, kind 51).
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One source for host and card. */
#include "pipeline.h"
#include "kncv32.h"
#include "dp/link.h"
#include "dp/terrain.h"
#include "dp/surface.h"
#include "dp/carve.h"

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline uint64_t up64(uint64_t v) { return (v + 63u) & ~(uint64_t)63u; }

static int vol_ok_pip(const struct dp_vol *v, uint32_t height)
{
    if (v->sx != 16 || v->sz != 16 || (uint32_t)v->sy != height) return -1;
    if (v->stepx != 1 || v->stepy != 1 || v->stepz != 1) return -1;
    const uint64_t n = 256u * (uint64_t)height;
    if (v->n != n || v->npad != ((n + 15u) & ~(uint64_t)15u)) return -1;
    return 0;
}

/* 16-lane MVEX unpack: aquifer class byte [0..3] (bit 6/7 stripped) -> uint16_t surface state id.
 * Notice aquifer stores index y + (x + z*16)*H while surface stores (z*16 + x)*H + y -- identical! */
static void unpack_cls_to_u16_mvex(const uint8_t *cls, const uint16_t lut4[4], uint16_t *blocks, uint32_t n)
{
    static const int32_t K3 = 3;
    int32_t lut16[16] KV32_AL64;
    for (int i = 0; i < 16; i++) lut16[i] = (int32_t)lut4[i & 3];
    const v16i vlut = *(const v16i *)lut16;
    const v16i mask3 = bc_i(&K3);
    for (uint32_t i = 0; i < n; i += 16u) {
        const v16i c = ld_u8_i(cls + i) & mask3;
        const v16i st = perm_i(c, vlut);
        st_u16_i(blocks + i, st);
    }
}

/* 16-lane MVEX check for aquifer UNRESOLVED bit 6 across all 256*H class bytes */
static int cls_has_unresolved_mvex(const uint8_t *cls, uint32_t n)
{
    static const int32_t K0 = 0, K64 = 64;
    const v16i zero = bc_i(&K0), bit6 = bc_i(&K64);
    v16i acc = zero;
    for (uint32_t i = 0; i < n; i += 16u) {
        acc |= ld_u8_i(cls + i) & bit6;
    }
    return k_any(k_not(k_eq_i(acc, zero)));
}

int pip_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices)
{
    if (!base || !aligned64((uintptr_t)base) || len < sizeof(struct pip_head)) return -1;
    const struct pip_head *h = (const struct pip_head *)base;
    if (h->magic != PIP_MAGIC || h->version != PIP_VERSION) return -1;
    const uint64_t total = h->total_bytes;
    if (total > len || total < sizeof(*h) || !aligned64(total)) return -1;
    if (h->njobs == 0 || h->njobs > PIP_MAX_JOBS || nslices == 0) return -1;
    if (!aligned64(h->jobs_off) || (uint64_t)h->jobs_off + (uint64_t)h->njobs * sizeof(struct pip_job) > total) return -1;
    if (h->out_bytes > out_bytes) return -1;
    const uint64_t status_b = pip_status_bytes(h->njobs);
    if (status_b > h->out_bytes) return -1;
    if (!aligned64(h->slice_scratch) || (uint64_t)h->slice_scratch * nslices > scratch_bytes) return -1;

    const struct pip_job *jobs = (const struct pip_job *)(base + h->jobs_off);
    uint32_t last_terr_off = 0, last_terr_len = 0;
    for (uint32_t i = 0; i < h->njobs; i++) {
        const struct pip_job *j = &jobs[i];
        if (j->height < 16u || j->height > DP_BLOCKS_MAX_HEIGHT || (j->height & 15u)) return -1;
        int64_t arena = 0;

        if (j->flags & PIP_F_DENSITY) {
            if (!aligned64(j->vol_off) || (uint64_t)j->vol_off + sizeof(struct dp_vol) > total) return -1;
            const struct dp_vol *v = (const struct dp_vol *)(base + j->vol_off);
            if (vol_ok_pip(v, j->height) != 0) return -1;
            if (j->prog_off == DPW_PROG_RESIDENT) {
                const uint32_t sid = dpw_res_slot(j->prog_len), gid = dpw_res_gen(j->prog_len);
                uint32_t plen = 0;
                const uint8_t *prog = ws_get_dp_prog(sid, gid, &plen);
                if (!prog) return -1;
                const uint32_t ax = (uint32_t)v->x0 & 63u, ay = (uint32_t)v->y0 & 63u, az = (uint32_t)v->z0 & 63u;
                arena = ws_arena_get(sid, gid, v->sx, v->sy, v->sz, v->stepx, v->stepy, v->stepz, ax, ay, az);
                if (arena < 0) {
                    arena = dp_density_arena_bytes(prog, plen, v);
                    if (arena >= 0) ws_arena_put(sid, gid, v->sx, v->sy, v->sz, v->stepx, v->stepy, v->stepz, ax, ay, az, arena);
                }
            } else {
                if (!aligned64(j->prog_off) || j->prog_len == 0 || (uint64_t)j->prog_off + j->prog_len > total) return -1;
                if (dp_program_check_kernels(base + j->prog_off, j->prog_len, dp_link_checks) != 0) return -1;
                arena = dp_density_arena_bytes(base + j->prog_off, j->prog_len, v);
            }
            if (arena < 0) return -1;
        }

        if (j->flags & PIP_F_AQUIFER) {
            if (!(j->flags & PIP_F_DENSITY)) return -1;
            if (!aligned64(j->terr_off) || !aligned64(j->terr_len) || j->terr_len < sizeof(struct dp_terrain_params)) return -1;
            if ((uint64_t)j->terr_off + j->terr_len > total) return -1;
            if (j->terr_off != last_terr_off || j->terr_len != last_terr_len) {
                if (dp_terrain_check(base + j->terr_off, j->terr_len) != 0) return -1;
                last_terr_off = j->terr_off; last_terr_len = j->terr_len;
            }
            const struct dp_terrain_params *t = (const struct dp_terrain_params *)(base + j->terr_off);
            if (t->height != j->height) return -1;
        }

        if (j->flags & PIP_F_SURFACE) {
            const uint8_t *sp = 0;
            uint32_t splen = 0;
            if (j->sparam_off == DPW_PROG_RESIDENT) {
                sp = ws_get_prog(dpw_res_slot(j->sparam_len), dpw_res_gen(j->sparam_len), &splen);
                if (!sp) return -1;
            } else {
                if (!aligned64(j->sparam_off) || j->sparam_len == 0 || (uint64_t)j->sparam_off + j->sparam_len > total) return -1;
                sp = base + j->sparam_off; splen = j->sparam_len;
            }
            if (!aligned64(j->schunk_off) || j->schunk_len == 0 || (uint64_t)j->schunk_off + j->schunk_len > total) return -1;
            if (dp_surface_check(sp, splen, base + j->schunk_off, j->schunk_len) != 0) return -1;
        }

        if (j->flags & PIP_F_CARVE) {
            if (!aligned64(j->carve_off) || j->carve_len == 0 || (uint64_t)j->carve_off + j->carve_len > total) return -1;
            if (dp_carve_check(base + j->carve_off, j->carve_len) != 0) return -1;
        }

        if (j->flags & PIP_F_PACK_OUT) {
            if (!aligned64(j->out_off) || j->out_off < status_b || (uint64_t)j->out_off + j->out_len > h->out_bytes) return -1;
            if (j->flags & PIP_F_EMIT_U16) {
                if (j->out_len < 1024u + 256u * (uint64_t)j->height * 2u) return -1;
            } else {
                if (!(j->flags & PIP_F_AQUIFER)) return -1;
                if (j->out_len < dp_blocks_out_bytes(j->height / 16u)) return -1;
            }
        }

        const uint64_t need = pip_job_scratch((uint64_t)arena, j->height);
        if (need > h->slice_scratch) return -1;
    }
    return 0;
}

void pip_slice(void *arg, int slice, int nslices)
{
    const struct pip_ctx *c = (const struct pip_ctx *)arg;
    const struct pip_head *h = (const struct pip_head *)c->base;
    const struct pip_job *jobs = (const struct pip_job *)(c->base + h->jobs_off);
    int32_t *status = (int32_t *)c->out;
    uint8_t *sc = c->scratch + (uint64_t)slice * h->slice_scratch;
    uint64_t jobs_done = 0, res_hits = 0;
    uint32_t pmu_slot = 0;
    int pmu_fd = -1;
    uint64_t pmu_p0 = 0;
    dpw_pmu_begin(&pmu_slot, &pmu_fd, &pmu_p0);

    for (uint32_t i = (uint32_t)slice; i < h->njobs; i += (uint32_t)nslices) {
        const struct pip_job *j = &jobs[i];
        const uint32_t H = j->height;
        const uint32_t n = 256u * H;
        const uint64_t dens_bytes = up64((uint64_t)n * 4u);
        const uint64_t cls_bytes  = up64((uint64_t)n);
        const uint64_t blk_bytes  = up64((uint64_t)n * 2u);
        const uint64_t bscr_bytes = DP_BLOCKS_SCRATCH;
        const uint64_t arena_bytes = h->slice_scratch - (dens_bytes + cls_bytes + blk_bytes + bscr_bytes);

        float    *dens   = (float *)sc;
        uint8_t  *arena  = sc + dens_bytes;
        uint8_t  *cls    = arena + arena_bytes;
        uint16_t *blocks = (uint16_t *)(cls + cls_bytes);
        uint8_t  *bscr   = (uint8_t *)blocks + blk_bytes;
        int32_t   hm[256] KV32_AL64;
        for (int k = 0; k < 256; k++) hm[k] = 0;

        int rc = 0;
        int32_t min_y = 0;

        /* Stage 1: Density evaluation (resident GDDR5 program -> slice scratch) */
        if (j->flags & PIP_F_DENSITY) {
            const struct dp_vol *v = (const struct dp_vol *)(c->base + j->vol_off);
            min_y = v->y0;
            const uint8_t *prog;
            uint32_t plen;
            if (j->prog_off == DPW_PROG_RESIDENT) {
                prog = ws_get_dp_prog(dpw_res_slot(j->prog_len), dpw_res_gen(j->prog_len), &plen);
                res_hits++;
            } else {
                prog = c->base + j->prog_off;
                plen = j->prog_len;
            }
            rc = prog ? dp_density_checked(prog, plen, v, 0, arena, arena_bytes, dens) : DP_E_CHECK;
        }

        /* Stage 2: Aquifer classification (density -> uint8_t cls[256*H]) */
        if (rc == 0 && (j->flags & PIP_F_AQUIFER)) {
            const struct dp_terrain_params *t = (const struct dp_terrain_params *)(c->base + j->terr_off);
            const struct dp_aquifer_params *a = (const struct dp_aquifer_params *)((const uint8_t *)t + t->off_aq);
            min_y = a->y0;
            dp_aquifer_chunk(a, dens, cls);
            if (cls_has_unresolved_mvex(cls, n)) rc = DPW_ST_UNRESOLVED;
        }

        /* Stage 3: MVEX class->state unpack + Pure-FP32 MVEX Surface stage */
        if (rc == 0 && (j->flags & PIP_F_SURFACE)) {
            if (j->flags & PIP_F_AQUIFER) {
                unpack_cls_to_u16_mvex(cls, j->cls_to_state, blocks, n);
            }
            const uint8_t *sp;
            uint32_t splen;
            if (j->sparam_off == DPW_PROG_RESIDENT) {
                sp = ws_get_prog(dpw_res_slot(j->sparam_len), dpw_res_gen(j->sparam_len), &splen);
                res_hits++;
            } else {
                sp = c->base + j->sparam_off;
                splen = j->sparam_len;
            }
            const int32_t *P = (const int32_t *)sp;
            min_y = P[DPS_P_MINY];
            const int src = dp_surface_run(sp, c->base + j->schunk_off, blocks, hm, 0);
            if (src != 0) rc = -32 - src;
        } else if (rc == 0 && (j->flags & (PIP_F_CARVE | PIP_F_PIN_GDDR | PIP_F_EMIT_U16)) && (j->flags & PIP_F_AQUIFER)) {
            unpack_cls_to_u16_mvex(cls, j->cls_to_state, blocks, n);
        }

        /* Stage 4: 16-lane MVEX Cave & Canyon Ellipsoid Carver */
        if (rc == 0 && (j->flags & PIP_F_CARVE)) {
            const int crc = dp_carve_chunk(c->base + j->carve_off, blocks, 0);
            if (crc != 0) rc = -48 + crc;
        }

        /* Stage 5: Pin completed chunk slab in 12 GiB hugepage GDDR5 WorldStore for Phases 4-7! */
        if (rc == 0 && (j->flags & PIP_F_PIN_GDDR) && ws_chunk_stride() >= ws_chunk_slab_bytes(H)) {
            uint8_t *slab = ws_chunk_alloc(j->dim, j->cx, j->cz);
            if (slab) {
                struct ws_chunk_slab_hdr hdr KV32_AL64;
                for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)&hdr)[z] = 0u;
                hdr.magic = WS_SLAB_MAGIC;
                hdr.dim = j->dim;
                hdr.cx = j->cx;
                hdr.cz = j->cz;
                hdr.height = H;
                hdr.min_y = min_y;
                hdr.flags = j->flags;
                hdr.hm_off = 64u;
                hdr.blocks_off = 1088u;
                hdr.light_off = (uint32_t)(1088u + blk_bytes);
                ws_copy_mvex(slab, &hdr, 64u);
                ws_copy_mvex(slab + 64u, hm, 1024u);
                ws_copy_mvex(slab + 1088u, blocks, (uint64_t)n * 2u);
            }
        }

        /* Stage 6: Compact Output Emission to Host Window */
        if (rc == 0 && (j->flags & PIP_F_PACK_OUT)) {
            uint8_t *out = c->out + j->out_off;
            if (j->flags & PIP_F_EMIT_U16) {
                ws_copy_mvex(out, hm, 1024u);
                ws_copy_mvex(out + 1024u, blocks, (uint64_t)n * 2u);
            } else {
                const struct dp_terrain_params *t = (const struct dp_terrain_params *)(c->base + j->terr_off);
                ws_zero_mvex(out, j->out_len);
                const int brc = dp_blocks_chunk((const struct dp_blocks_params *)((const uint8_t *)t + t->off_bl), cls, bscr, out);
                if (brc != 0) rc = DPW_E_TERRAIN_BASE + brc;
            }
        }

        status[i] = rc;
        jobs_done++;
    }

    dpw_pmu_end(pmu_slot, pmu_fd, pmu_p0, jobs_done, res_hits);
}
