/* gate_surface.c: Phase 3 real Minecraft 26.3 surface parity + multi-thread throughput gate.
 * Loads surface-cases.bin (DSG1 format from SurfaceGate.java), verifies every block & heightmap
 * against MC 26.3 ground truth, and benchmarks 1T / 60T / 240T throughput on Xeon Phi 7120A. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include "surface.h"

struct chunk_rec {
    int32_t cat, cx, cz;
    uint32_t clen;
    uint8_t *chunk;
    uint16_t *before;
    uint16_t *after;
    int32_t *hm_after;
};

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
    return p;
}

struct bench_ctx {
    const uint8_t *params;
    const struct chunk_rec *recs;
    int nchunks;
    int H;
    int reps;
    int nthreads;
    int total_jobs;
    int next_job;
    uint64_t total_eval;
    uint64_t total_zoom;
};

static void *worker_fn(void *arg)
{
    struct bench_ctx *ctx = (struct bench_ctx *)arg;
    size_t bsz = (size_t)256 * (size_t)ctx->H * sizeof(uint16_t);
    uint16_t *work = (uint16_t *)alloc64(bsz);
    int32_t *hm = (int32_t *)alloc64(256 * sizeof(int32_t));
    struct dps_stats st = {0, 0, 0, 0, 0};
    for (;;) {
        int j = __atomic_fetch_add(&ctx->next_job, 1, __ATOMIC_RELAXED);
        if (j >= ctx->total_jobs) break;
        const struct chunk_rec *r = &ctx->recs[j % ctx->nchunks];
        memcpy(work, r->before, bsz);
        (void)dp_surface_run(ctx->params, r->chunk, work, hm, &st);
    }
    __atomic_fetch_add(&ctx->total_eval, st.blocks_evaluated, __ATOMIC_RELAXED);
    __atomic_fetch_add(&ctx->total_zoom, st.zoom_calls, __ATOMIC_RELAXED);
    free(work);
    free(hm);
    return 0;
}

static void run_bench(const char *tag, const uint8_t *params, const struct chunk_rec *recs, int nchunks, int H, int nthreads, int total_jobs)
{
    struct bench_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.params = params;
    ctx.recs = recs;
    ctx.nchunks = nchunks;
    ctx.H = H;
    ctx.nthreads = nthreads;
    ctx.total_jobs = total_jobs;

    pthread_t *th = (pthread_t *)malloc((size_t)nthreads * sizeof(pthread_t));
    double t0 = now_s();
    for (int i = 0; i < nthreads; i++) pthread_create(&th[i], 0, worker_fn, &ctx);
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], 0);
    double dt = now_s() - t0;
    free(th);
    printf("BENCH %-8s %3dT | jobs=%4d wall=%.4f s | %8.1f ch/s | %.3f ms/ch_eff | eval=%llu zoom=%llu\n",
           tag, nthreads, total_jobs, dt, (double)total_jobs / dt, (dt * 1000.0) / (double)total_jobs,
           (unsigned long long)ctx.total_eval, (unsigned long long)ctx.total_zoom);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "out/harness/phase3/surface-cases.bin";
    const char *tag  = argc > 2 ? argv[2] : "RUN";
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 2; }

    uint32_t head[16];
    if (fread(head, 4, 16, f) != 16 || head[0] != 0x31475344u) {
        fprintf(stderr, "bad DSG1 header\n");
        return 2;
    }
    int nchunks = (int)head[1];
    uint32_t plen = head[2];
    int H = (int)head[3];
    uint8_t *params = (uint8_t *)alloc64(plen);
    if (fread(params, 1, plen, f) != plen) { fprintf(stderr, "short params\n"); return 2; }

    struct chunk_rec *recs = (struct chunk_rec *)calloc((size_t)nchunks, sizeof(*recs));
    size_t nblk = (size_t)256 * (size_t)H;
    for (int i = 0; i < nchunks; i++) {
        uint32_t rh[4];
        if (fread(rh, 4, 4, f) != 4) { fprintf(stderr, "short rec %d\n", i); return 2; }
        recs[i].cat = (int32_t)rh[0];
        recs[i].cx = (int32_t)rh[1];
        recs[i].cz = (int32_t)rh[2];
        recs[i].clen = rh[3];
        recs[i].chunk = (uint8_t *)alloc64(rh[3]);
        recs[i].before = (uint16_t *)alloc64(nblk * 2u);
        recs[i].after = (uint16_t *)alloc64(nblk * 2u);
        recs[i].hm_after = (int32_t *)alloc64(256 * 4u);
        if (fread(recs[i].chunk, 1, rh[3], f) != rh[3] ||
            fread(recs[i].before, 2, nblk, f) != nblk ||
            fread(recs[i].after, 2, nblk, f) != nblk ||
            fread(recs[i].hm_after, 4, 256, f) != 256) {
            fprintf(stderr, "short chunk body %d\n", i);
            return 2;
        }
    }
    fclose(f);

    /* Parity pass across ALL chunks */
    uint16_t *work = (uint16_t *)alloc64(nblk * 2u);
    int32_t *hm = (int32_t *)alloc64(256 * 4u);
    uint64_t tot_blk_diff = 0, tot_hm_diff = 0;
    int err_cnt = 0, host_only_cnt = 0, check_fail = 0;
    struct dps_stats st = {0, 0, 0, 0, 0};
    double t0 = now_s();
    for (int i = 0; i < nchunks; i++) {
        if (dp_surface_check(params, plen, recs[i].chunk, recs[i].clen) != 0) check_fail++;
        memcpy(work, recs[i].before, nblk * 2u);
        int rc = dp_surface_run(params, recs[i].chunk, work, hm, &st);
        if (rc == DPS_E_HOST_ONLY) host_only_cnt++;
        else if (rc != 0) err_cnt++;
        uint64_t bd = 0, hd = 0;
        for (size_t k = 0; k < nblk; k++) if (work[k] != recs[i].after[k]) bd++;
        for (int k = 0; k < 256; k++) if (hm[k] != recs[i].hm_after[k]) hd++;
        if ((bd || hd) && rc == 0) {
            printf("  DIFF chunk[%d] cat=%d (%d,%d): rc=%d blk_diff=%llu hm_diff=%llu\n",
                   i, recs[i].cat, recs[i].cx, recs[i].cz, rc, (unsigned long long)bd, (unsigned long long)hd);
        }
        tot_blk_diff += bd;
        tot_hm_diff += hd;
    }
    double dt = now_s() - t0;
    printf("PARITY %-8s | chunks=%d H=%d | check_fail=%d err=%d host_only=%d | blk_diff=%llu/%llu hm_diff=%llu/%d | 1T=%.3f ms/ch | scan=%llu eval=%llu writ=%llu nodes=%llu zoom=%llu\n",
           tag, nchunks, H, check_fail, err_cnt, host_only_cnt,
           (unsigned long long)tot_blk_diff, (unsigned long long)((uint64_t)nchunks * nblk),
           (unsigned long long)tot_hm_diff, nchunks * 256,
           (dt * 1000.0) / (double)nchunks,
           (unsigned long long)st.blocks_scanned, (unsigned long long)st.blocks_evaluated,
           (unsigned long long)st.blocks_written, (unsigned long long)st.nodes_visited,
           (unsigned long long)st.zoom_calls);

    if (argc > 3 && strcmp(argv[3], "bench") == 0) {
        run_bench(tag, params, recs, nchunks, H, 1, nchunks);
        run_bench(tag, params, recs, nchunks, H, 60, nchunks * 4);
        run_bench(tag, params, recs, nchunks, H, 240, nchunks * 8);
    }

    free(work);
    free(hm);
    free(params);
    for (int i = 0; i < nchunks; i++) {
        free(recs[i].chunk); free(recs[i].before); free(recs[i].after); free(recs[i].hm_after);
    }
    free(recs);
    return (check_fail || err_cnt) ? 1 : 0;
}
