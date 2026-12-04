/* gameplay.c: Phase 4 unified MVEX Gameplay & Feature Engine dispatcher (K_MC_GAMEPLAY, kind 52).
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "gameplay.h"
#include "worldstore.h"
#include "dpworker.h"
#include "pipeline.h"
#include "dp/dp_features.h"
#include "sim_entity.h"
#include "sim_mob.h"
#include "sim_path.h"
#include "sim_fluid.h"
#include "sim_econ.h"
#include "sim_f16stream.h"

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline uint64_t up64(uint64_t v) { return (v + 63u) & ~(uint64_t)63u; }

int gp_check(const uint8_t *base, uint64_t len, uint64_t out_bytes, uint64_t scratch_bytes, uint32_t nslices)
{
    if (!base || !aligned64((uintptr_t)base) || len < sizeof(struct gp_head)) return -1;
    const struct gp_head *h = (const struct gp_head *)base;
    if (h->magic != GP_MAGIC || h->version != GP_VERSION) return -1;
    const uint64_t total = h->total_bytes;
    if (total > len || total < sizeof(*h) || !aligned64(total)) return -1;
    if (h->njobs == 0u || h->njobs > GP_MAX_JOBS || nslices == 0u) return -1;
    if (!aligned64(h->jobs_off) || (uint64_t)h->jobs_off + (uint64_t)h->njobs * sizeof(struct gp_job) > total) return -1;
    if (h->out_bytes > out_bytes) return -1;
    const uint64_t st_b = gp_status_bytes(h->njobs);
    if (st_b > h->out_bytes) return -1;
    if (!aligned64(h->slice_scratch) || (uint64_t)h->slice_scratch * nslices > scratch_bytes) return -1;

    const struct gp_job *jobs = (const struct gp_job *)(base + h->jobs_off);
    for (uint32_t i = 0; i < h->njobs; i++) {
        const struct gp_job *j = &jobs[i];
        if (!aligned64(j->req_off) || j->req_len < 64u || (uint64_t)j->req_off + j->req_len > total) return -1;
        if (!aligned64(j->out_off) || j->out_off < st_b || j->out_len < 64u || (uint64_t)j->out_off + j->out_len > h->out_bytes) return -1;
        if (j->aux_len > 0u && (!aligned64(j->aux_off) || (uint64_t)j->aux_off + j->aux_len > total)) return -1;

        const uint8_t *rp = base + j->req_off;
        switch (j->op) {
        case GP_OP_FEATURES:
            if (dp_feat_check(rp, j->req_len) != 0) return -1;
            break;
        case GP_OP_ENTITY:
            if (sim_ent_check((const struct sim_ent_req *)rp, j->req_len - 64u) != 0) return -1;
            if (j->out_len < j->req_len) return -1;
            break;
        case GP_OP_MOB:
            if (sim_mob_check((const struct sim_mob_req *)rp, j->req_len - 64u) != 0) return -1;
            break;
        case GP_OP_PATH:
            if (sim_path_check((const struct sim_path_req *)rp, j->req_len) != 0) return -1;
            if (h->slice_scratch < SIM_PATH_SCRATCH_BYTES) return -1;
            break;
        case GP_OP_FLUID:
            if (sim_fluid_check((const struct sim_fluid_req *)rp, j->req_len) != 0) return -1;
            break;
        case GP_OP_INV:
            if (sim_inv_check((const struct sim_inv_slot_batch *)rp, j->req_len - 64u) != 0) return -1;
            if (j->out_len < j->req_len) return -1;
            break;
        case GP_OP_VILLAGER:
            if (sim_villager_check((const struct sim_villager_req *)rp, j->req_len - 64u) != 0) return -1;
            if (j->out_len < j->req_len) return -1;
            break;
        case GP_OP_F16_STREAM:
            if (sim_f16s_check((const struct sim_f16s_req *)rp, j->req_len - 64u, j->out_len) != 0) return -1;
            break;
        default:
            return -1;
        }
    }
    return 0;
}

void gp_slice(void *arg, int slice, int nslices)
{
    const struct gp_ctx *c = (const struct gp_ctx *)arg;
    const struct gp_head *h = (const struct gp_head *)c->base;
    const struct gp_job *jobs = (const struct gp_job *)(c->base + h->jobs_off);
    int32_t *status = (int32_t *)c->out;
    uint8_t *sc = c->scratch + (uint64_t)slice * h->slice_scratch;
    uint64_t jobs_done = 0, res_hits = 0;

    uint32_t pmu_slot = 0;
    int pmu_fd = -1;
    uint64_t pmu_p0 = 0;
    dpw_pmu_begin(&pmu_slot, &pmu_fd, &pmu_p0);

    for (uint32_t i = (uint32_t)slice; i < h->njobs; i += (uint32_t)nslices) {
        const struct gp_job *j = &jobs[i];
        const uint8_t *rp = c->base + j->req_off;
        uint8_t *op = c->out + j->out_off;
        int rc = 0;

        switch (j->op) {
        case GP_OP_FEATURES: {
            const struct dp_feat_params *fp = (const struct dp_feat_params *)rp;
            uint16_t *blocks = 0;
            if (j->flags & 1u) {
                uint8_t *slab = ws_chunk_find(j->dim, j->cx, j->cz);
                if (slab && ((const struct ws_chunk_slab_hdr *)slab)->magic == WS_SLAB_MAGIC) {
                    blocks = (uint16_t *)(slab + ((const struct ws_chunk_slab_hdr *)slab)->blocks_off);
                    res_hits++;
                }
            }
            if (!blocks && j->aux_len >= (uint64_t)256u * fp->height * 2u && h->slice_scratch >= j->aux_len) {
                ws_copy_mvex(sc, c->base + j->aux_off, j->aux_len);
                blocks = (uint16_t *)sc;
            }
            if (!blocks) { rc = -10; break; }
            const uint64_t ebytes = up64((uint64_t)(fp->max_edits + 16u) * 4u);
            struct dp_feat_out_hdr *oh = (struct dp_feat_out_hdr *)op;
            int32_t *opos = (j->out_len >= 64u + 4u * ebytes) ? (int32_t *)(op + 64u) : 0;
            int32_t *ost  = opos ? (int32_t *)(op + 64u + ebytes) : 0;
            int32_t *vpos = opos ? (int32_t *)(op + 64u + 2u * ebytes) : 0;
            int32_t *vid  = opos ? (int32_t *)(op + 64u + 3u * ebytes) : 0;
            rc = dp_feat_run(fp, blocks, oh, opos, ost, vpos, vid);
            break;
        }
        case GP_OP_ENTITY: {
            const struct sim_ent_req *er = (const struct sim_ent_req *)rp;
            const uint64_t sbytes = j->req_len - 64u;
            /* Copy mutable SoA state into out_buf+64 so host receives updated FP16 positions/velocities */
            uint8_t *sbuf = op + 64u;
            ws_copy_mvex(sbuf, rp + 64u, sbytes);
            const struct sim_voxel_grid *vg = j->aux_len >= 64u ? (const struct sim_voxel_grid *)(c->base + j->aux_off) : 0;
            const uint8_t *vbase = vg ? (c->base + j->aux_off) : 0;
            const uint64_t p_off = up64(64u + sbytes);
            int32_t *pairs = (j->out_len > p_off + 64u) ? (int32_t *)(op + p_off) : 0;
            const uint32_t max_p = pairs ? (uint32_t)((j->out_len - p_off) / 4u - 16u) : 0u;
            rc = sim_ent_step(er, sbuf, vg, vbase, (struct sim_ent_out_hdr *)op, pairs, max_p);
            break;
        }
        case GP_OP_MOB: {
            const struct sim_mob_req *mr = (const struct sim_mob_req *)rp;
            const uint64_t sbytes = j->req_len - 64u;
            uint8_t *sbuf = op + 64u;
            if (j->out_len < 64u + sbytes + 2u * (uint64_t)mr->npad_i32 * 4u) { rc = -11; break; }
            ws_copy_mvex(sbuf, rp + 64u, sbytes);
            const struct sim_voxel_grid *og = j->aux_len >= 64u ? (const struct sim_voxel_grid *)(c->base + j->aux_off) : 0;
            const uint8_t *obase = og ? (c->base + j->aux_off) : 0;
            const uint64_t t_off = up64(64u + sbytes);
            const uint64_t a_off = up64(t_off + (uint64_t)mr->npad_i32 * 4u);
            rc = sim_mob_tick(mr, sbuf, og, obase, (struct sim_mob_out_hdr *)op,
                              (int32_t *)(op + t_off), (uint32_t *)(op + a_off));
            break;
        }
        case GP_OP_PATH: {
            const struct sim_path_req *pr = (const struct sim_path_req *)rp;
            const uint64_t res_b = up64((uint64_t)pr->n_agents * sizeof(struct sim_path_result));
            if (j->out_len < res_b) { rc = -12; break; }
            rc = sim_path_solve(pr, rp, sc, h->slice_scratch, (struct sim_path_result *)op,
                                op + res_b, j->out_len - res_b);
            break;
        }
        case GP_OP_FLUID: {
            const struct sim_fluid_req *fr = (const struct sim_fluid_req *)rp;
            const uint64_t dbytes = up64((uint64_t)(fr->max_deltas + 16u) * 4u);
            int32_t *dpos = (j->out_len >= 64u + 2u * dbytes) ? (int32_t *)(op + 64u) : 0;
            int32_t *dval = dpos ? (int32_t *)(op + 64u + dbytes) : 0;
            rc = sim_fluid_step(fr, rp, 0, 0, (struct sim_fluid_out_hdr *)op, dpos, dval);
            break;
        }
        case GP_OP_INV: {
            const struct sim_inv_slot_batch *ir = (const struct sim_inv_slot_batch *)rp;
            const uint64_t sbytes = j->req_len - 64u;
            ws_copy_mvex(op + 64u, rp + 64u, sbytes);
            rc = sim_inv_run(ir, op + 64u, (struct sim_inv_out *)op);
            break;
        }
        case GP_OP_VILLAGER: {
            const struct sim_villager_req *vr = (const struct sim_villager_req *)rp;
            const uint64_t sbytes = j->req_len - 64u;
            ws_copy_mvex(op + 64u, rp + 64u, sbytes);
            rc = sim_villager_run(vr, op + 64u, (struct sim_villager_out *)op);
            break;
        }
        case GP_OP_F16_STREAM: {
            const struct sim_f16s_req *sr = (const struct sim_f16s_req *)rp;
            rc = sim_f16s_run(sr, rp + 64u, (struct sim_f16s_out_hdr *)op, (uint16_t *)(op + 64u));
            break;
        }
        default:
            rc = -1;
            break;
        }

        status[i] = rc;
        jobs_done++;
    }

    dpw_pmu_end(pmu_slot, pmu_fd, pmu_p0, jobs_done, res_hits);
}
