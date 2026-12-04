/* gate_f16_card.c: Isolated bare-metal Xeon Phi 7120A Card 0 gate for:
 *   G2_1: GP_OP_F16_STREAM (SIM_F16S_AFFINE_CLAMP, AXPY_CLAMP, INV_LEN2D) 1T + 60T hardware CV_F16
 *   G2_2: DPW_J_DENSITY_F16 (hardware st_f16_nrngo 2.00x lighter density D2H vs FP32 DPW_J_DENSITY)
 *   G2_3: Thin-Buffer WorldStore (WS_DEFAULT_THIN_CACHE_MB = 256 MiB, 1,024 slabs = 48x lighter than 12 GiB) */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "worldstore.h"
#include "dpworker.h"
#include "gameplay.h"
#include "sim_f16stream.h"
#include "dp/link.h"
#include "dp/flatten.h"

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static uint16_t f32_to_f16_ref(float x)
{
    uint32_t b = f32_bits(x);
    uint32_t s = (b >> 16) & 0x8000u;
    int32_t e = (int32_t)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    uint32_t r = (m + 0x1000u) >> 13;
    if (r == 0x400u) { r = 0; e++; }
    return (uint16_t)(s | ((uint32_t)e << 10) | r);
}

static float f16_to_f32_ref(uint16_t h)
{
    uint32_t s = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t out = 0;
    if (e == 0) {
        if (m == 0) out = s;
        else {
            e = 127 - 14;
            while ((m & 0x400u) == 0) { m <<= 1; e--; }
            m &= 0x3FFu;
            out = s | (e << 23) | (m << 13);
        }
    } else if (e == 31) {
        out = s | 0x7F800000u | (m << 13);
    } else {
        out = s | ((e + (127 - 15)) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &out, 4);
    return f;
}

struct thr_arg {
    struct gp_ctx *ctx;
    int slice;
    int nslices;
};

static void *gp_thr(void *p)
{
    struct thr_arg *a = (struct thr_arg *)p;
    gp_slice(a->ctx, a->slice, a->nslices);
    return NULL;
}

int main(void)
{
    int errs = 0;

    /* ---- G2.1: GP_OP_F16_STREAM (AFFINE, AXPY, INV_LEN2D) 1T + 60T hardware CV_F16 ---- */
    const uint32_t N_ELEMS = 65536u; /* 65536 FP16 = 128 KiB per job (vs 256 KiB FP32) */
    const uint32_t NP32 = KV32_PAD_F16(N_ELEMS);
    const uint32_t ARR_B = NP32 * 2u; /* 131072 B */
    uint8_t *in_buf = NULL, *out_buf = NULL;
    if (posix_memalign((void **)&in_buf, 64, 64u + 2u * ARR_B) != 0 ||
        posix_memalign((void **)&out_buf, 64, 64u + ARR_B) != 0) return 1;
    struct sim_f16s_req *sr = (struct sim_f16s_req *)in_buf;
    memset(sr, 0, sizeof(*sr));
    sr->magic = SIM_F16S_MAGIC;
    sr->version = SIM_F16S_VER;
    sr->size = 64u + 2u * ARR_B;
    sr->n_elems = N_ELEMS;
    sr->npad32 = NP32;
    sr->off_in_a = 0u;
    sr->off_in_b = ARR_B;
    sr->alpha_bits = f32_bits(1.5f);
    sr->beta_bits  = f32_bits(-0.75f);
    sr->gamma_bits = f32_bits(0.25f);
    sr->min_bits   = f32_bits(-4.0f);
    sr->max_bits   = f32_bits(4.0f);

    uint16_t *pa = (uint16_t *)(in_buf + 64u);
    uint16_t *pb = (uint16_t *)(in_buf + 64u + ARR_B);
    for (uint32_t i = 0; i < N_ELEMS; i++) {
        pa[i] = f32_to_f16_ref(((float)((int)(i & 127u) - 64)) * 0.0625f);
        pb[i] = f32_to_f16_ref(((float)((int)((i * 7u) & 127u) - 64)) * 0.0625f);
    }

    int op_bad = 0;
    double t_axpy_1t = 0.0;
    for (uint32_t op = 1u; op <= 3u; op++) {
        sr->op = op;
        if (sim_f16s_check(sr, 2u * ARR_B, 64u + ARR_B) != 0) { op_bad++; continue; }
        double t0 = now_s();
        sim_f16s_run(sr, in_buf + 64u, (struct sim_f16s_out_hdr *)out_buf, (uint16_t *)(out_buf + 64u));
        double dt = now_s() - t0;
        if (op == 2u) t_axpy_1t = dt;
        const uint16_t *po = (const uint16_t *)(out_buf + 64u);
        for (uint32_t i = 0; i < N_ELEMS; i += 17u) {
            float a = f16_to_f32_ref(pa[i]);
            float b = f16_to_f32_ref(pb[i]);
            float want = 0.0f;
            if (op == 1u) {
                want = 1.5f * a - 0.75f;
                if (want < -4.0f) want = -4.0f;
                if (want > 4.0f) want = 4.0f;
            } else if (op == 2u) {
                want = 1.5f * a - 0.75f * b + 0.25f;
                if (want < -4.0f) want = -4.0f;
                if (want > 4.0f) want = 4.0f;
            } else {
                want = 1.5f / sqrtf(a * a + b * b + 0.25f);
            }
            float got = f16_to_f32_ref(po[i]);
            if (fabsf(got - want) > 0.01f) op_bad++;
        }
    }
    printf("G2_1A_F16_STREAM_1T: n=%u ops=3 bad=%d axpy_1T=%.3f ms (%.2f GB/s F16 traffic) -> %s\n",
           N_ELEMS, op_bad, t_axpy_1t * 1e3, (3.0 * (double)ARR_B / 1e9) / t_axpy_1t, op_bad == 0 ? "PASS" : "FAIL");
    if (op_bad != 0) errs++;

    /* 60-thread K_MC_GAMEPLAY GP_OP_F16_STREAM throughput test (60 jobs x 65536 FP16 = 3.93M elems = 22.5 MiB F16) */
    const uint32_t NJ = 60u;
    const uint32_t JOB_REQ_B = 64u + 2u * ARR_B;
    const uint32_t JOB_OUT_B = 64u + ARR_B;
    const uint32_t ST_B = (uint32_t)gp_status_bytes(NJ);
    const uint64_t TOT_REQ = 64u + NJ * 64u + (uint64_t)NJ * JOB_REQ_B;
    const uint64_t TOT_OUT = ST_B + (uint64_t)NJ * JOB_OUT_B;
    uint8_t *g_req = NULL, *g_out = NULL, *g_sc = NULL;
    if (posix_memalign((void **)&g_req, 64, TOT_REQ) != 0 ||
        posix_memalign((void **)&g_out, 64, TOT_OUT) != 0 ||
        posix_memalign((void **)&g_sc,  64, 65536u * 60u) != 0) return 1;
    memset(g_req, 0, 64u + NJ * 64u);
    struct gp_head *gh = (struct gp_head *)g_req;
    gh->magic = GP_MAGIC; gh->version = GP_VERSION; gh->njobs = NJ;
    gh->jobs_off = 64u; gh->total_bytes = (uint32_t)TOT_REQ;
    gh->out_bytes = (uint32_t)TOT_OUT; gh->slice_scratch = 65536u;
    struct gp_job *gj = (struct gp_job *)(g_req + 64u);
    sr->op = SIM_F16S_AXPY_CLAMP;
    for (uint32_t j = 0; j < NJ; j++) {
        uint32_t ro = 64u + NJ * 64u + j * JOB_REQ_B;
        uint32_t oo = ST_B + j * JOB_OUT_B;
        gj[j].op = GP_OP_F16_STREAM;
        gj[j].req_off = ro; gj[j].req_len = JOB_REQ_B;
        gj[j].out_off = oo; gj[j].out_len = JOB_OUT_B;
        memcpy(g_req + ro, in_buf, JOB_REQ_B);
    }
    int gchk = gp_check(g_req, TOT_REQ, TOT_OUT, 65536u * 60u, 60u);
    struct gp_ctx gctx = { g_req, g_out, g_sc, 65536u * 60u };
    pthread_t th[60];
    struct thr_arg ta[60];
    for (int r = 0; r < 3; r++) {
        double t0 = now_s();
        for (int s = 0; s < 60; s++) {
            ta[s] = (struct thr_arg){ &gctx, s, 60 };
            pthread_create(&th[s], NULL, gp_thr, &ta[s]);
        }
        for (int s = 0; s < 60; s++) pthread_join(th[s], NULL);
        double dt = now_s() - t0;
        int bad_s = 0;
        const int32_t *st = (const int32_t *)g_out;
        for (uint32_t j = 0; j < NJ; j++) if (st[j] != 0) bad_s++;
        double f16_gb = (double)NJ * 3.0 * (double)ARR_B / 1e9;
        double f32_eq_gb = f16_gb * 2.0;
        printf("G2_1B_F16_STREAM_60T_R%d: chk=%d bad=%d wall=%.4f s | F16_bw=%.1f GB/s (F32_equiv=%.1f GB/s) -> %s\n",
               r, gchk, bad_s, dt, f16_gb / dt, f32_eq_gb / dt, (gchk == 0 && bad_s == 0) ? "PASS" : "FAIL");
        if (gchk != 0 || bad_s != 0) errs++;
    }

    /* ---- G2.2: DPW_J_DENSITY_F16 vs DPW_J_DENSITY (2.00x smaller D2H via st_f16_nrngo) ---- */
    /* Build a valid 2-node flattened DP program: node0=DP_OP_CONSTANT(1.25f) -> node1=DP_OP_SQUEEZE */
    uint8_t *prog = NULL;
    if (posix_memalign((void **)&prog, 64, 512) != 0) return 1;
    memset(prog, 0, 512);
    struct dp_head *ph = (struct dp_head *)prog;
    ph->magic = DP_MAGIC;
    ph->version = DP_VERSION;
    ph->nnodes = 2u;
    ph->ndoms = 1u;
    ph->nodes_off = 64u;
    ph->doms_off = 192u;
    ph->params_off = 256u;
    ph->params_bytes = 128u;
    ph->total_bytes = 384u;
    ph->root = 1u;
    struct dp_node *nd = (struct dp_node *)(prog + 64u);
    nd[0].op = DP_OP_CONSTANT;
    nd[0].dom = 0u; nd[0].in_dom = 0u; nd[0].nin = 0u;
    nd[0].params_off = 0u; nd[0].params_len = 64u;
    nd[1].op = DP_OP_SQUEEZE;
    nd[1].dom = 0u; nd[1].in_dom = 0u; nd[1].nin = 1u; nd[1].in[0] = 0u;
    nd[1].params_off = 64u; nd[1].params_len = 64u;
    struct dp_dom *dm = (struct dp_dom *)(prog + 192u);
    dm[0].parent = 0u; dm[0].kind = DP_DOM_ROOT;
    *(float *)(prog + 256u) = 1.25f;

    /* 16 x 384 x 16 = 98,304 voxels -> FP32 = 393,216 B, FP16 = 196,608 B (exact 2.00x cut!) */
    const uint32_t VOX = 16u * 384u * 16u;
    const uint32_t F32_B = VOX * 4u; /* 393,216 B */
    const uint32_t F16_B = (uint32_t)dpw_density_f16_out_bytes(VOX); /* 196,608 B */
    uint8_t *dreq = NULL, *dout = NULL, *dsc = NULL;
    const uint64_t DREQ_B = 64u + 128u + 384u + 64u; /* head + 2 jobs + prog(384) + vol(64) = 640 B */
    const uint64_t DOUT_B = 64u + F32_B + F16_B;
    const uint64_t DSC_B  = 2048u * 1024u;
    if (posix_memalign((void **)&dreq, 64, DREQ_B) != 0 ||
        posix_memalign((void **)&dout, 64, DOUT_B) != 0 ||
        posix_memalign((void **)&dsc,  64, DSC_B)  != 0) return 1;
    memset(dreq, 0, DREQ_B);
    memset(dout, 0, DOUT_B);
    struct dpw_head *dh = (struct dpw_head *)dreq;
    dh->magic = DPW_MAGIC; dh->version = DPW_VERSION; dh->njobs = 2u;
    dh->jobs_off = 64u; dh->total_bytes = (uint32_t)DREQ_B;
    dh->out_bytes = (uint32_t)DOUT_B; dh->slice_scratch = (uint32_t)DSC_B;
    memcpy(dreq + 192u, prog, 384u);
    struct dp_vol *dv = (struct dp_vol *)(dreq + 576u);
    dv->sx = 16; dv->sy = 384; dv->sz = 16;
    dv->x0 = 0; dv->y0 = -64; dv->z0 = 0;
    dv->stepx = 1; dv->stepy = 1; dv->stepz = 1;
    dv->n = VOX; dv->npad = VOX;
    struct dpw_job *dj = (struct dpw_job *)(dreq + 64u);
    /* Job 0: legacy FP32 (393,216 B) */
    dj[0].kind = DPW_J_DENSITY; dj[0].prog_off = 192u; dj[0].prog_len = 384u;
    dj[0].vol_off = 576u; dj[0].out_off = 64u; dj[0].out_len = F32_B;
    /* Job 1: new FP16 hardware CV_F16 downcast (196,608 B = 2.00x lighter!) */
    dj[1].kind = DPW_J_DENSITY_F16; dj[1].prog_off = 192u; dj[1].prog_len = 384u;
    dj[1].vol_off = 576u; dj[1].out_off = 64u + F32_B; dj[1].out_len = F16_B;

    int dchk = dpw_check(dreq, DREQ_B, DOUT_B, DSC_B, 1u);
    struct dpw_ctx dctx = { dreq, dout, dsc, DSC_B };
    double td0 = now_s();
    if (dchk == 0) dpw_slice(&dctx, 0, 1);
    double td = now_s() - td0;
    const int32_t *dst = (const int32_t *)dout;
    const float *df32 = (const float *)(dout + 64u);
    const uint16_t *df16 = (const uint16_t *)(dout + 64u + F32_B);
    float d_max_err = 0.0f;
    for (uint32_t i = 0; i < VOX; i++) {
        float e = fabsf(f16_to_f32_ref(df16[i]) - df32[i]);
        if (e > d_max_err) d_max_err = e;
    }
    printf("G2_2_DPW_DENSITY_F16: chk=%d st=[%d,%d] f32_B=%u f16_B=%u (%.2fx cut) max_err=%.6f 1T=%.3f ms -> %s\n",
           dchk, dst[0], dst[1], F32_B, F16_B, (double)F32_B / (double)F16_B, d_max_err, td * 1e3,
           (dchk == 0 && dst[0] == 0 && dst[1] == 0 && d_max_err < 0.002f) ? "PASS" : "FAIL");
    if (dchk != 0 || dst[0] != 0 || dst[1] != 0 || d_max_err >= 0.002f) errs++;

    /* ---- G2.3: Thin-Buffer WorldStore (256 MiB = 48x lighter than 12 GiB!) ---- */
    struct ws_req wreq __attribute__((aligned(64)));
    struct ws_reply wrep __attribute__((aligned(64)));
    memset(&wreq, 0, sizeof(wreq));
    wreq.magic = WS_MAGIC; wreq.version = WS_VERSION;
    wreq.op = WS_OP_INIT_CACHE;
    wreq.max_mb = WS_DEFAULT_THIN_CACHE_MB; /* 256 MiB! */
    wreq.chunk_bytes = 262144u; /* 256 KiB per slab -> 1,024 slabs */
    int wrc = ws_handle((const uint8_t *)&wreq, sizeof(wreq), (uint8_t *)&wrep, sizeof(wrep));
    int slab_ok = 0;
    if (wrc == 0 && wrep.status == 0) {
        int miss = 0;
        for (int c = 0; c < 128; c++) {
            uint8_t *s = ws_chunk_alloc(0, c, -c);
            if (!s) { miss++; continue; }
            *(uint32_t *)s = (uint32_t)(0xA5000000u | (uint32_t)c);
        }
        for (int c = 0; c < 128; c++) {
            uint8_t *s = ws_chunk_find(0, c, -c);
            if (!s || *(uint32_t *)s != (uint32_t)(0xA5000000u | (uint32_t)c)) miss++;
        }
        slab_ok = (miss == 0);
    }
    printf("G2_3_THIN_WORLDSTORE: rc=%d st=%d cap_MiB=%llu slabs=%llu huge=%u (48x lighter than 12 GiB) lookup_128=%s -> %s\n",
           wrc, wrep.status, (unsigned long long)(wrep.cache_cap_bytes >> 20),
           (unsigned long long)wrep.cache_chunks_cap, wrep.huge_backed,
           slab_ok ? "0_miss" : "MISS",
           (wrc == 0 && wrep.status == 0 && (wrep.cache_cap_bytes >> 20) == 256ULL && slab_ok) ? "PASS" : "FAIL");
    if (wrc != 0 || wrep.status != 0 || (wrep.cache_cap_bytes >> 20) != 256ULL || !slab_ok) errs++;

    printf("F16_CARD0_GATE: errs=%d -> %s\n", errs, errs == 0 ? "PASS" : "FAIL");
    return errs ? 1 : 0;
}
