#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gameplay.h"
#include "sim_f16stream.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t f32_bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static pthread_barrier_t g_bar;
static struct gp_ctx g_ctx;
static const int ITERS = 32;

static void *worker(void *arg) {
    int s = (int)(intptr_t)arg;
    pthread_barrier_wait(&g_bar);
    for (int it = 0; it < ITERS; it++) {
        gp_slice(&g_ctx, s, 60);
    }
    pthread_barrier_wait(&g_bar);
    return NULL;
}

int main(void) {
    const uint32_t NJ = 60u;
    const uint32_t N_ELEMS = 262144u; /* 262,144 FP16 = 512 KiB/arr -> 1.5 MiB F16/job -> 90 MiB/iter across 60 cores! */
    const uint32_t NP32 = KV32_PAD_F16(N_ELEMS);
    const uint32_t ARR_B = NP32 * 2u;
    const uint32_t JOB_REQ_B = 64u + 2u * ARR_B;
    const uint32_t JOB_OUT_B = 64u + ARR_B;
    const uint32_t ST_B = (uint32_t)gp_status_bytes(NJ);
    const uint64_t TOT_REQ = 64u + NJ * 64u + (uint64_t)NJ * JOB_REQ_B;
    const uint64_t TOT_OUT = ST_B + (uint64_t)NJ * JOB_OUT_B;

    uint8_t *req = NULL, *out = NULL, *sc = NULL;
    if (posix_memalign((void **)&req, 64, TOT_REQ) != 0 ||
        posix_memalign((void **)&out, 64, TOT_OUT) != 0 ||
        posix_memalign((void **)&sc,  64, 65536u * 60u) != 0) return 1;
    memset(req, 0, TOT_REQ);
    memset(out, 0, TOT_OUT);
    struct gp_head *gh = (struct gp_head *)req;
    gh->magic = GP_MAGIC; gh->version = GP_VERSION; gh->njobs = NJ;
    gh->jobs_off = 64u; gh->total_bytes = (uint32_t)TOT_REQ;
    gh->out_bytes = (uint32_t)TOT_OUT; gh->slice_scratch = 65536u;
    struct gp_job *gj = (struct gp_job *)(req + 64u);
    for (uint32_t j = 0; j < NJ; j++) {
        uint32_t ro = 64u + NJ * 64u + j * JOB_REQ_B;
        uint32_t oo = ST_B + j * JOB_OUT_B;
        gj[j].op = GP_OP_F16_STREAM;
        gj[j].req_off = ro; gj[j].req_len = JOB_REQ_B;
        gj[j].out_off = oo; gj[j].out_len = JOB_OUT_B;
        struct sim_f16s_req *sr = (struct sim_f16s_req *)(req + ro);
        sr->magic = SIM_F16S_MAGIC; sr->version = SIM_F16S_VER; sr->size = JOB_REQ_B;
        sr->op = SIM_F16S_AXPY_CLAMP; sr->n_elems = N_ELEMS; sr->npad32 = NP32;
        sr->off_in_a = 0u; sr->off_in_b = ARR_B;
        sr->alpha_bits = f32_bits(1.5f); sr->beta_bits = f32_bits(-0.75f);
        sr->gamma_bits = f32_bits(0.25f); sr->min_bits = f32_bits(-4.0f); sr->max_bits = f32_bits(4.0f);
    }
    g_ctx = (struct gp_ctx){ req, out, sc, 65536u * 60u };
    pthread_barrier_init(&g_bar, NULL, 61);
    pthread_t th[60];
    for (int r = 0; r < 3; r++) {
        for (int s = 0; s < 60; s++) pthread_create(&th[s], NULL, worker, (void *)(intptr_t)s);
        pthread_barrier_wait(&g_bar);
        double t0 = now_s();
        pthread_barrier_wait(&g_bar);
        double dt = now_s() - t0;
        for (int s = 0; s < 60; s++) pthread_join(th[s], NULL);
        double f16_gb = (double)ITERS * (double)NJ * 3.0 * (double)ARR_B / 1e9;
        double elems_s = (double)ITERS * (double)NJ * (double)N_ELEMS / dt;
        printf("KNC_60T_CVF16_STREAM_R%d: wall=%.4f s | F16_GDDR5_bw=%.1f GB/s (F32_equiv=%.1f GB/s) | %.2f Gelem/s\n",
               r, dt, f16_gb / dt, 2.0 * f16_gb / dt, elems_s / 1e9);
    }
    return 0;
}
