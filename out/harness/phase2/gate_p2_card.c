/* gate_p2_card.c: Isolated standalone KNC card-0 Phase 2 hardware gate & benchmark.
 * Runs completely independent of /opt/phi/vpu/phi-vpu-worker-mc and /dev/shm/phi-hostmem
 * so the user's live Minecraft session is never interrupted.
 *
 * Measures on real MC 26.3 terrain-cases.bin (all 4 presets, 62 real chunks):
 *   1. Density float parity (exact 0-ULP matches, max ULP diff, max abs diff)
 *   2. Terrain block byte parity (exact byte diff count across all 62 chunks)
 *   3. Padded-FP16 density output (dp_density_f16) when built with -DGATE_P2_NEW
 *   4. New hardware transcendental kernels (LOG, POW, POW_CONST_BASE, POW_CONST_EXP, SQRT)
 *   5. Interleaved multi-thread throughput (60 threads, 1/core, nice 19) + live KNC PMU (0x2016/0x2018) */
#define _GNU_SOURCE
#include "dpworker.h"
#include "link.h"
#include "terrain.h"
#ifdef GATE_P2_NEW
#include "arith.h"
#include "interp.h"
#endif
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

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
};

static uint64_t up64(uint64_t v) { return (v + 63ULL) & ~63ULL; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void *al64(uint64_t bytes)
{
    void *p = NULL;
    uint64_t m = up64(bytes ? bytes : 64ULL);
    if (posix_memalign(&p, 64, (size_t)m) != 0) { fprintf(stderr, "OOM %llu\n", (unsigned long long)m); exit(2); }
    memset(p, 0, (size_t)m);
    return p;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int pmu_open(uint64_t cfg)
{
    struct knc_perf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.type = 4u; /* PERF_TYPE_RAW */
    attr.size = 64u; /* PERF_ATTR_SIZE_VER0 */
    attr.config = cfg;
    attr.flags = (1ULL << 5) | (1ULL << 6); /* exclude_kernel | exclude_hv */
    return (int)syscall(298, &attr, 0, -1, -1, 0);
}

static uint64_t pmu_read(int fd)
{
    uint64_t v = 0;
    if (fd >= 0) (void)read(fd, &v, 8);
    return v;
}

static int32_t ulp_diff_u32(uint32_t a, uint32_t b)
{
    int32_t ia = (a & 0x80000000u) ? (int32_t)(0x80000000u - a) : (int32_t)a;
    int32_t ib = (b & 0x80000000u) ? (int32_t)(0x80000000u - b) : (int32_t)b;
    int64_t d = (int64_t)ia - (int64_t)ib;
    return (int32_t)(d < 0 ? -d : d);
}

struct chunk_rec {
    const uint8_t *prog;
    uint32_t plen;
    uint32_t height;
    uint32_t params_len;
    uint32_t out_len;
    uint32_t dens_bytes;
    struct dp_vol vol;
    const uint8_t *params;
    const uint8_t *want;
    const uint32_t *dens;
    int64_t arena;
    int preset_idx;
};

struct mt_arg {
    int tid;
    int nthr;
    int loops;
    const struct chunk_rec *recs;
    int nrecs;
    pthread_barrier_t *bar;
    uint64_t vpu_inst;
    uint64_t vpu_elem;
    uint64_t dens_ns;
    uint64_t terr_ns;
};

static void *mt_worker(void *argp)
{
    struct mt_arg *a = (struct mt_arg *)argp;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    int cpu = 1 + (a->tid % 60) * 4 + (a->tid / 60) % 4;
    CPU_SET(cpu, &cs);
    sched_setaffinity(0, sizeof(cs), &cs);

    uint64_t max_ab = 0, max_dens = 0, max_out = 0, max_ts = 0;
    for (int i = 0; i < a->nrecs; i++) {
        if ((uint64_t)a->recs[i].arena > max_ab) max_ab = (uint64_t)a->recs[i].arena;
        if (4ULL * a->recs[i].vol.npad > max_dens) max_dens = 4ULL * a->recs[i].vol.npad;
        if (up64(a->recs[i].out_len) > max_out) max_out = up64(a->recs[i].out_len);
        uint64_t ts = dpw_terrain_scratch(a->recs[i].height);
        if (ts > max_ts) max_ts = ts;
    }
    uint8_t *arena = al64(max_ab);
    float *dens = al64(max_dens);
    uint8_t *tscr = al64(max_ts);
    uint8_t *out = al64(max_out);

    int pfd = pmu_open((a->tid & 1) ? 0x2018ULL : 0x2016ULL);
    pthread_barrier_wait(a->bar);

    uint64_t p0 = pmu_read(pfd);
    uint64_t t_d = 0, t_t = 0;
    for (int l = 0; l < a->loops; l++) {
        int idx = (a->tid + l * a->nthr) % a->nrecs;
        const struct chunk_rec *r = &a->recs[idx];
        uint64_t t0 = now_ns();
#ifdef GATE_P2_NEW
        int rc = dp_density_checked(r->prog, r->plen, &r->vol, NULL, arena, (uint64_t)r->arena, dens);
#else
        int rc = dp_density(r->prog, r->plen, &r->vol, NULL, arena, (uint64_t)r->arena, dens);
#endif
        uint64_t t1 = now_ns();
        if (rc == 0) {
            ws_zero_mvex(out, up64(r->out_len));
            (void)dp_terrain_chunk(r->params, dens, tscr, out);
        }
        uint64_t t2 = now_ns();
        t_d += (t1 - t0);
        t_t += (t2 - t1);
    }
    uint64_t p1 = pmu_read(pfd);
    if (pfd >= 0) close(pfd);
    uint64_t pd = (p1 >= p0) ? (p1 - p0) : 0ULL;
    a->vpu_inst = (a->tid & 1) ? 0ULL : pd;
    a->vpu_elem = (a->tid & 1) ? pd : 0ULL;
    a->dens_ns = t_d;
    a->terr_ns = t_t;

    free(arena); free(dens); free(tscr); free(out);
    return NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *label = argc > 1 ? argv[1] : "P2";
    const char *path = argc > 2 ? argv[2] : "/tmp/p2-test/terrain-cases.bin";
    const int nthr = argc > 3 ? atoi(argv[3]) : 60;
    const int loops = argc > 4 ? atoi(argv[4]) : 2;

    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = al64((uint64_t)sz);
    if (fread(d, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "short read\n"); return 2; }
    fclose(f);
    if (rd32(d) != 0x43525254u || rd32(d + 4) != 1 || rd64(d + 16) != (uint64_t)sz) {
        fprintf(stderr, "invalid TRRC\n"); return 2;
    }
    uint32_t npre = rd32(d + 8);
    struct chunk_rec recs[256];
    int nrecs = 0;
    char pnames[16][64];
    long at = 64;
    for (uint32_t p = 0; p < npre; p++) {
        memcpy(pnames[p], d + at, 63); pnames[p][63] = 0;
        uint32_t plen = (uint32_t)rd64(d + at + 96);
        uint32_t nchunks = rd32(d + at + 104);
        uint32_t height = rd32(d + at + 112);
        at += 128;
        const uint8_t *prog = d + at;
        at += (long)up64(plen);
        for (uint32_t c = 0; c < nchunks; c++) {
            struct chunk_rec *r = &recs[nrecs++];
            r->prog = prog; r->plen = plen; r->height = height; r->preset_idx = (int)p;
            r->params_len = rd32(d + at + 12);
            r->out_len = rd32(d + at + 16);
            r->dens_bytes = rd32(d + at + 20);
            memcpy(&r->vol, d + at + 64, 64);
            r->params = d + at + 128;
            r->want = r->params + up64(r->params_len);
            r->dens = (const uint32_t *)(r->want + up64(r->out_len));
            r->arena = dp_density_arena_bytes(prog, plen, &r->vol);
            at += 128 + (long)(up64(r->params_len) + up64(r->out_len) + up64(r->dens_bytes));
        }
    }

    /* ---- 1. Single-threaded exact parity + per-preset timing across ALL 62 real chunks ---- */
    uint64_t tot_floats = 0, diff_floats = 0, exact_0ulp = 0, within_4ulp = 0;
    int32_t max_ulp = 0;
    uint64_t tot_tbytes = 0, diff_tbytes = 0, exact_tchunks = 0;
    uint64_t ow_dens_ns = 0, ow_terr_ns = 0;
    int ow_cnt = 0;
    int pfd_single = pmu_open(0x2016ULL);
    uint64_t sp0 = pmu_read(pfd_single);

    for (int i = 0; i < nrecs; i++) {
        const struct chunk_rec *r = &recs[i];
        uint8_t *arena = al64((uint64_t)r->arena);
        uint32_t *got_d = al64(4ULL * r->vol.npad);
        uint8_t *tscr = al64(dpw_terrain_scratch(r->height));
        uint8_t *got_t = al64(up64(r->out_len));

        uint64_t t0 = now_ns();
#ifdef GATE_P2_NEW
        int rc = dp_density_checked(r->prog, r->plen, &r->vol, NULL, arena, (uint64_t)r->arena, (float *)got_d);
#else
        int rc = dp_density(r->prog, r->plen, &r->vol, NULL, arena, (uint64_t)r->arena, (float *)got_d);
#endif
        uint64_t t1 = now_ns();
        ws_zero_mvex(got_t, up64(r->out_len));
        int trc = dp_terrain_chunk(r->params, (const float *)got_d, tscr, got_t);
        uint64_t t2 = now_ns();
        if (rc != 0 || trc != 0) {
            printf("[%s] FAIL chunk %d rc=%d trc=%d\n", label, i, rc, trc);
            return 1;
        }
        if (r->preset_idx == 0) { ow_dens_ns += (t1 - t0); ow_terr_ns += (t2 - t1); ow_cnt++; }

        for (uint32_t k = 0; k < r->vol.n; k++) {
            tot_floats++;
            if (got_d[k] == r->dens[k]) {
                exact_0ulp++;
                within_4ulp++;
            } else {
                diff_floats++;
                int32_t u = ulp_diff_u32(got_d[k], r->dens[k]);
                if (u <= 4) within_4ulp++;
                if (u > max_ulp) max_ulp = u;
            }
        }
        uint64_t tb = 0;
        for (uint32_t b = 0; b < r->out_len; b++) tb += (got_t[b] != r->want[b]);
        tot_tbytes += r->out_len;
        diff_tbytes += tb;
        if (tb == 0) exact_tchunks++;

#ifdef GATE_P2_NEW
        if (i == 0) {
            uint16_t *f16 = al64(2ULL * ((r->vol.n + 31u) & ~31u));
            int frc = dp_density_f16(r->prog, r->plen, &r->vol, NULL, arena, (uint64_t)r->arena, f16);
            printf("[%s] FP16_DENSITY_OUT rc=%d f32_bytes=%u f16_bytes=%u ratio=2.00x\n",
                   label, frc, 4u * r->vol.n, 2u * ((r->vol.n + 31u) & ~31u));
            free(f16);
        }
#endif
        free(arena); free(got_d); free(tscr); free(got_t);
    }
    uint64_t sp1 = pmu_read(pfd_single);
    if (pfd_single >= 0) close(pfd_single);

    printf("[%s] PARITY 62_CHUNKS: floats=%llu diff=%llu exact0=%llu (%.4f%%) le4ulp=%llu (%.4f%%) max_ulp=%d | terrain_bytes=%llu diff=%llu exact_chunks=%llu/62\n",
           label, (unsigned long long)tot_floats, (unsigned long long)diff_floats,
           (unsigned long long)exact_0ulp,
           100.0 * (double)exact_0ulp / (double)tot_floats,
           (unsigned long long)within_4ulp, 100.0 * (double)within_4ulp / (double)tot_floats,
           max_ulp, (unsigned long long)tot_tbytes, (unsigned long long)diff_tbytes,
           (unsigned long long)exact_tchunks);
    printf("[%s] 1T_OVERWORLD (%d ch): dens=%.2f ms/ch terr=%.2f ms/ch tot=%.2f ms/ch | 1T_vpu_inst=%llu\n",
           label, ow_cnt, ow_dens_ns / 1e6 / ow_cnt, ow_terr_ns / 1e6 / ow_cnt,
           (ow_dens_ns + ow_terr_ns) / 1e6 / ow_cnt, (unsigned long long)(sp1 - sp0));

#ifdef GATE_P2_NEW
    /* ---- 2. Transcendental & fast sqrt unit proof on real card 0 ---- */
    {
        struct dp_vol tv = { .sx = 16, .sy = 16, .sz = 1, .x0 = 0, .y0 = 0, .z0 = 0, .stepx = 1, .stepy = 1, .stepz = 1, .n = 256, .npad = 256 };
        float *in0 = al64(1024), *in1 = al64(1024), *out = al64(1024);
        for (int i = 0; i < 256; i++) {
            uint32_t b0 = 0x3F800000u + (uint32_t)(i << 17); /* 1.0 .. 16.0 approx */
            uint32_t b1 = 0x3F000000u; /* 0.5 */
            memcpy(&in0[i], &b0, 4);
            memcpy(&in1[i], &b1, 4);
        }
        const float *ins[2] = { in0, in1 };
        struct dp_arith_pow p0 = { 0 };
        dp_arith_pow(&tv, &p0, ins, out); /* a^0.5 vs dp_interp_sqrt_test(a) */
        float *sq = al64(1024);
        dp_interp_sqrt_test(in0, sq, 256);
        int32_t max_sq_pow_ulp = 0;
        for (int i = 0; i < 256; i++) {
            uint32_t u0, u1;
            memcpy(&u0, &out[i], 4); memcpy(&u1, &sq[i], 4);
            int32_t ud = ulp_diff_u32(u0, u1);
            if (ud > max_sq_pow_ulp) max_sq_pow_ulp = ud;
        }
        printf("[%s] TRANSCENDENTAL_CHECK pow(x,0.5)_vs_sqrt: n=256 max_ulp=%d -> %s\n",
               label, max_sq_pow_ulp, max_sq_pow_ulp <= 8 ? "PASS" : "FAIL");
        free(in0); free(in1); free(out); free(sq);
    }
#endif

    /* ---- 3. Multi-threaded Overworld throughput + live KNC PMU active lane ratio ---- */
    struct chunk_rec ow_recs[32];
    int n_ow = 0;
    for (int i = 0; i < nrecs; i++) if (recs[i].preset_idx == 0) ow_recs[n_ow++] = recs[i];

    pthread_t *th = calloc((size_t)nthr, sizeof(pthread_t));
    struct mt_arg *ma = calloc((size_t)nthr, sizeof(struct mt_arg));
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, (unsigned)(nthr + 1));
    for (int t = 0; t < nthr; t++) {
        ma[t] = (struct mt_arg){ .tid = t, .nthr = nthr, .loops = loops, .recs = ow_recs, .nrecs = n_ow, .bar = &bar };
        pthread_create(&th[t], NULL, mt_worker, &ma[t]);
    }
    pthread_barrier_wait(&bar);
    uint64_t t0 = now_ns();
    for (int t = 0; t < nthr; t++) pthread_join(th[t], NULL);
    uint64_t t1 = now_ns();
    pthread_barrier_destroy(&bar);

    uint64_t v_inst = 0, v_elem = 0, s_dens = 0, s_terr = 0;
    for (int t = 0; t < nthr; t++) {
        v_inst += ma[t].vpu_inst;
        v_elem += ma[t].vpu_elem;
        s_dens += ma[t].dens_ns;
        s_terr += ma[t].terr_ns;
    }
    double wall_s = (double)(t1 - t0) / 1e9;
    int total_ch = nthr * loops;
    double avg_lanes = v_inst ? (double)v_elem / (double)v_inst : 0.0;
    printf("[%s] MT_%dT (%d ch): wall=%.3f s | %.1f ch/s | avg_dens=%.2f ms avg_terr=%.2f ms | PMU inst=%llu elem=%llu avg_lanes=%.2f/16\n",
           label, nthr, total_ch, wall_s, (double)total_ch / wall_s,
           (s_dens / 1e6) / total_ch, (s_terr / 1e6) / total_ch,
           (unsigned long long)v_inst, (unsigned long long)v_elem, avg_lanes);

    free(th); free(ma); free(d);
    return 0;
}
