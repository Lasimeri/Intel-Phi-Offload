/* terrjobs: request kind 49 (K_MC_DP, src/card/dpworker.h) with TERRAIN jobs (DPW_J_TERRAIN: dp_density on the chunk's volume, then dp_terrain_chunk,
 * the output block comes back, the density floats do not), against the expected blocks in the file DumpTerrain.java wrote (out/harness/cardterrain).
 *   terrjobs CASES PRESET [JOBS [THREADS [ROUNDS]]]            through the worker's protocol (pvc, /dev/shm/phi-hostmem): THE COORDINATOR'S, on the card
 *   terrjobs --local CASES PRESET [JOBS [THREADS [ROUNDS]]]    the same request executed in this process: dpw_check, then dpw_slice on THREADS host threads
 *                                                               (slice t of THREADS on thread t); no window, no card; then a one-thread split of the
 *                                                               time of a chunk into dp_density and dp_terrain_chunk
 * Job i is chunk i mod the chunks of PRESET in the file; every job carries its own copy of the chunk's terrain params block (the size of a real request).
 * Both modes: build the request, prove it with the host build of the worker's dpw_check, prove that a corrupted terrain params block (one bit of its magic)
 * and a wrong height are refused, run it, compare every output block byte for byte with the expected one, check every status word, and a control (one
 * bit of one expected byte flipped must be reported as exactly one different byte). e.g. terrjobs --local terrain-cases.bin overworld 64 4 3 */
#include "dpworker.h"
#include "link.h"
#include "terrain.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef TERRJOBS_NO_PVC
#include "pvc.h"
#endif

static void *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    void *p = NULL;
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
    if (n <= 0 || posix_memalign(&p, 64, ((size_t)n + 63) & ~(size_t)63) || fread(p, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: unreadable\n", path); exit(2); }
    fclose(f);
    *len = (size_t)n;
    return p;
}

static uint32_t up64(uint64_t v) { return (uint32_t)((v + 63) & ~(uint64_t)63); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

struct chunk { const struct dp_vol *vol; const uint8_t *params; const uint8_t *want; uint32_t params_len, out_len; int32_t cx, cz; };

struct runner { struct dpw_ctx ctx; uint32_t slice, nslices; };
static void *run_slice(void *a)
{
    struct runner *r = a;
    dpw_slice(&r->ctx, r->slice, r->nslices);
    return NULL;
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

int main(int argc, char **argv)
{
    int local = 0, ai = 1;
    if (argc > 1 && !strcmp(argv[1], "--local")) { local = 1; ai = 2; }
    if (argc - ai < 2) { fprintf(stderr, "usage: terrjobs [--local] CASES PRESET [JOBS [THREADS [ROUNDS]]]\n"); return 2; }
    const char *cases = argv[ai], *preset = argv[ai + 1];
    uint32_t njobs = argc - ai > 2 ? (uint32_t)strtoul(argv[ai + 2], NULL, 0) : 64;
    uint32_t threads = argc - ai > 3 ? (uint32_t)strtoul(argv[ai + 3], NULL, 0) : (local ? 4 : 120);
    int rounds = argc - ai > 4 ? atoi(argv[ai + 4]) : 3, fail = 0;
    size_t flen;
    uint8_t *d = slurp(cases, &flen);
    if (flen < 64 || rd32(d) != 0x43525254u || rd32(d + 4) != 1) { fprintf(stderr, "terrjobs: %s is not a TRRC version 1 file\n", cases); return 2; }
    if (njobs == 0 || njobs > DPW_MAX_JOBS || threads == 0 || rounds < 1) { fprintf(stderr, "terrjobs: jobs 1..%u, threads and rounds at least 1\n", DPW_MAX_JOBS); return 2; }

    /* the preset's program and chunks */
    const uint8_t *prog = NULL;
    uint64_t plen = 0;
    uint32_t height = 0, nchunk = 0, nprog = rd32(d + 8);
    static struct chunk ch[64];
    size_t at = 64;
    for (uint32_t p = 0; p < nprog; p++) {
        const char *name = (const char *)(d + at);
        uint64_t len = rd64(d + at + 96);
        uint32_t nc = rd32(d + at + 104), hh = rd32(d + at + 112);
        int mine = !strcmp(name, preset);
        at += 128;
        const uint8_t *here = d + at;
        at += up64(len);
        for (uint32_t c = 0; c < nc; c++) {
            const uint8_t *hd = d + at;
            struct chunk k = { (const struct dp_vol *)(hd + 64), hd + 128, NULL, rd32(hd + 12), rd32(hd + 16), (int32_t)rd32(hd), (int32_t)rd32(hd + 4) };
            k.want = k.params + up64(k.params_len);
            at += 128 + up64(k.params_len) + up64(k.out_len) + up64(rd32(hd + 20));
            if (mine && nchunk < 64) ch[nchunk++] = k;
        }
        if (mine) { prog = here; plen = len; height = hh; }
    }
    if (!prog || !nchunk) { fprintf(stderr, "terrjobs: no preset %s in %s\n", preset, cases); return 2; }

    /* the request block: head, jobs, the program once, the chunk volumes once, one params block a job */
    int64_t arena = 0;
    uint64_t params_total = 0;
    for (uint32_t c = 0; c < nchunk; c++) {
        int64_t a = dp_density_arena_bytes(prog, plen, ch[c].vol);
        if (a < 0) { fprintf(stderr, "terrjobs: the program refuses chunk %u (%lld)\n", c, (long long)a); return 2; }
        if (a > arena) arena = a;
    }
    const uint32_t jobs_off = 64, prog_off = jobs_off + 64 * njobs, vol_off = prog_off + up64(plen), terr0 = vol_off + 64 * nchunk;
    for (uint32_t i = 0; i < njobs; i++) params_total += up64(ch[i % nchunk].params_len);
    const uint64_t total64 = terr0 + params_total;
    if (total64 > 0xffffffffull) { fprintf(stderr, "terrjobs: the request block does not fit 32-bit offsets\n"); return 2; }
    const uint32_t total = (uint32_t)total64;
    uint32_t status = dpw_status_bytes(njobs), out_bytes = status;
    uint8_t *blk = NULL;
    if (posix_memalign((void **)&blk, 64, total)) return 1;
    memset(blk, 0, total);
    struct dpw_head *h = (struct dpw_head *)blk;
    struct dpw_job *j = (struct dpw_job *)(blk + jobs_off);
    memcpy(blk + prog_off, prog, plen);
    for (uint32_t c = 0; c < nchunk; c++) memcpy(blk + vol_off + 64 * c, ch[c].vol, 64);
    uint32_t terr = terr0;
    for (uint32_t i = 0; i < njobs; i++) {
        const struct chunk *k = &ch[i % nchunk];
        memcpy(blk + terr, k->params, k->params_len);
        j[i] = (struct dpw_job){ .kind = DPW_J_TERRAIN, .prog_off = prog_off, .prog_len = (uint32_t)plen, .vol_off = vol_off + 64 * (i % nchunk), .nhost = 0,
                                 .out_off = out_bytes, .out_len = up64(k->out_len) };
        j[i].terr_off = terr;
        j[i].terr_len = k->params_len;
        j[i].height = height;
        terr += up64(k->params_len);
        out_bytes += j[i].out_len;
    }
    *h = (struct dpw_head){ .magic = DPW_MAGIC, .version = DPW_VERSION, .njobs = njobs, .jobs_off = jobs_off, .total_bytes = total, .out_bytes = out_bytes,
                            .slice_scratch = up64(dpw_terrain_job_scratch((uint64_t)arena, height)) };
    const uint64_t scratch = (uint64_t)threads * h->slice_scratch;
    if (dpw_check(blk, total, out_bytes, scratch, threads) != 0) { fprintf(stderr, "terrjobs: the worker's own check (host build) refuses the block\n"); return 2; }
    blk[j[0].terr_off] ^= 1; /* the check's controls: a corrupted terrain params block, a wrong height in a job */
    int refused_params = dpw_check(blk, total, out_bytes, scratch, threads) != 0;
    blk[j[0].terr_off] ^= 1;
    j[0].height ^= 16;
    int refused_height = dpw_check(blk, total, out_bytes, scratch, threads) != 0;
    j[0].height ^= 16;
    int restored = dpw_check(blk, total, out_bytes, scratch, threads) == 0;
    fail |= !refused_params || !refused_height || !restored;
    printf("terrjobs%s: preset %s (height %u), program %llu bytes, %u jobs over %u chunks; request block %u bytes (%.2f MB) in, output %u bytes (%.2f MB) out "
           "(status %u + %u blocks of %u), slice scratch %u bytes (arena %lld), threads %u; host check accepts the block, refuses a flipped params magic: %s, "
           "a wrong height: %s, accepts it restored: %s\n",
           local ? " --local" : "", preset, height, (unsigned long long)plen, njobs, nchunk, total, total / 1e6, out_bytes, out_bytes / 1e6, status, njobs, j[0].out_len,
           h->slice_scratch, (long long)arena, threads, refused_params ? "yes" : "NO", refused_height ? "yes" : "NO", restored ? "yes" : "NO");

    uint8_t *out = NULL, *scr = NULL;
    uint64_t pulled_out_off = 0;
    double compute_ms = 0, pull_ms = 0, push_ms = 0, total_ms = 0;
#ifndef TERRJOBS_NO_PVC
    struct pvc w;
    struct vpu_reply rep;
    uint64_t req_off = 0;
    if (!local) {
        if (pvc_open(&w, "/dev/shm/phi-hostmem")) { perror("terrjobs: /dev/shm/phi-hostmem"); return 1; }
        if (pvc_ready(&w, 5.0)) { fprintf(stderr, "terrjobs: the worker is not polling\n"); return 1; }
        req_off = VPU_OFF_DATA;
        pulled_out_off = pvc_round(req_off + total);
        if (pvc_round(pulled_out_off + out_bytes) + VPU_BLOCK > w.len) { fprintf(stderr, "terrjobs: does not fit the window\n"); return 2; }
        if (pvc_lock(&w, 10.0)) { fprintf(stderr, "terrjobs: the window's lock is held by another client\n"); return 1; }
        memcpy((void *)(w.base + req_off), blk, total);
    }
#else
    if (!local) { fprintf(stderr, "terrjobs: built without pvc\n"); return 2; }
#endif
    if (local) {
        if (posix_memalign((void **)&out, 64, out_bytes) || posix_memalign((void **)&scr, 64, scratch)) return 1;
    }
    for (int r = 0; r < rounds; r++) {
        double wall = 0;
        const uint8_t *res = NULL;
        int ok = 1;
        if (local) {
            memset(out, 0xa5, out_bytes);
            struct runner rn[256];
            pthread_t th[256];
            uint32_t nt = threads > 256 ? 256 : threads;
            double t0 = now_s();
            for (uint32_t t = 0; t < nt; t++) { rn[t] = (struct runner){ { blk, out, scr, scratch }, t, nt }; pthread_create(&th[t], NULL, run_slice, &rn[t]); }
            for (uint32_t t = 0; t < nt; t++) pthread_join(th[t], NULL);
            wall = now_s() - t0;
            compute_ms = wall * 1e3;
            res = out;
        }
#ifndef TERRJOBS_NO_PVC
        else {
            memset((void *)(w.base + pulled_out_off), 0xa5, out_bytes);
            struct vpu_request rq = { 0, VPU_K_MC_DP, threads, scratch, out_bytes, pulled_out_off, req_off, total };
            if (pvc_exchange(&w, rq, &rep, 120.0, &wall)) { fprintf(stderr, "terrjobs: no reply within 120 s\n"); pvc_unlock(&w); return 1; }
            ok = rep.status == VPU_OK;
            compute_ms = (double)rep.compute_ns / 1e6; pull_ms = (double)rep.pull_ns / 1e6; push_ms = (double)rep.push_ns / 1e6; total_ms = (double)rep.total_ns / 1e6;
            res = (const uint8_t *)(w.base + pulled_out_off);
        }
#endif
        unsigned long long wrong = 0, bytes = 0, bad_status = 0, unresolved = 0, control = 0;
        int jobs_bad = 0;
        for (uint32_t i = 0; i < njobs && ok; i++) {
            const struct chunk *k = &ch[i % nchunk];
            const uint8_t *got = res + j[i].out_off;
            uint64_t b = 0;
            for (uint32_t q = 0; q < k->out_len; q++) b += got[q] != k->want[q];
            wrong += b;
            bytes += k->out_len;
            int32_t st = ((const int32_t *)res)[i];
            bad_status += st != 0;
            unresolved += st == DPW_ST_UNRESOLVED;
            jobs_bad += (b != 0 || st != 0);
        }
        if (ok) { /* the judge's control: one flipped expected bit must be exactly one different byte */
            const struct chunk *k = &ch[0];
            const uint8_t *got = res + j[0].out_off;
            uint32_t q = k->out_len / 2;
            control = (got[q] != (uint8_t)(k->want[q] ^ 1u)) ? 1 : 0;
        }
        printf("round %d: %s%s, wrong bytes %llu of %llu, jobs with a bad status %llu (unresolved %llu), jobs different %d of %u, control %llu (want 1); "
               "ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f; %.1f chunks a second\n",
               r + 1, local ? "local" : "card", ok ? "" : " (the reply is not OK)", wrong, bytes, bad_status, unresolved, jobs_bad, njobs, control, compute_ms, pull_ms, push_ms,
               total_ms, wall * 1e3, compute_ms > 0 ? njobs * 1e3 / compute_ms : 0.0);
        fail |= !ok || wrong != 0 || bad_status != 0 || control != 1;
    }
#ifndef TERRJOBS_NO_PVC
    if (!local) pvc_unlock(&w);
#endif
    if (local) {
        /* one thread, direct calls: the time of a chunk split into the density program and the terrain kernels (host build, this machine) */
        uint32_t reps = 3;
        double *td = malloc(sizeof(double) * nchunk * reps), *tt = malloc(sizeof(double) * nchunk * reps);
        uint8_t *dens_arena = NULL, *dens = NULL, *tscr = NULL, *tout = NULL;
        const uint64_t maxout = up64(ch[0].out_len) > 0 ? 1u << 20 : 0;
        if (!td || !tt || posix_memalign((void **)&dens_arena, 64, (size_t)arena) || posix_memalign((void **)&dens, 64, 4ull * 256 * height) ||
            posix_memalign((void **)&tscr, 64, dpw_terrain_scratch(height)) || posix_memalign((void **)&tout, 64, maxout)) return 1;
        uint32_t n = 0;
        unsigned long long split_bad = 0;
        for (uint32_t rr = 0; rr < reps; rr++) {
            for (uint32_t c = 0; c < nchunk; c++) {
                double a = now_s();
                int rc = dp_density(prog, plen, ch[c].vol, NULL, dens_arena, (uint64_t)arena, (float *)dens);
                double b = now_s();
                memset(tout, 0, ch[c].out_len);
                int rc2 = dp_terrain_chunk(ch[c].params, (const float *)dens, tscr, tout);
                double e = now_s();
                if (rc || rc2 || memcmp(tout, ch[c].want, ch[c].out_len)) split_bad++;
                td[n] = (b - a) * 1e3;
                tt[n] = (e - b) * 1e3;
                n++;
            }
        }
        qsort(td, n, sizeof(double), cmpd);
        qsort(tt, n, sizeof(double), cmpd);
        printf("split (one thread, %u chunks x %u repeats, this host, clang -O2 generic x86-64 scalar-vector build): ms a chunk, density program median %.3f (min %.3f, max %.3f), "
               "terrain kernels (aquifer + blocks) median %.3f (min %.3f, max %.3f), sum of medians %.3f; chunks whose direct output differs from the expected block: %llu\n",
               nchunk, reps, td[n / 2], td[0], td[n - 1], tt[n / 2], tt[0], tt[n - 1], td[n / 2] + tt[n / 2], split_bad);
        fail |= split_bad != 0;
    }
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
