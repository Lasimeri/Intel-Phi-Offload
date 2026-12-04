/* gate_p1.c: Phase 1 Hardware Gate on real Xeon Phi 7120A card 0.
 *
 * Tests & benchmarks against real Minecraft 26.3 terrain-cases.bin presets:
 *   G1: K_MC_WORLD (kind 50) WS_OP_PUT_PROG + FNV-1a integrity + negative control (corrupt DP magic).
 *   G2: K_MC_WORLD (kind 50) WS_OP_INIT_CACHE up to 12 GiB GDDR5 (49,152 x 256 KiB chunk slabs, 2 MiB hugepages).
 *   G3: Resident K_MC_DP (DPW_PROG_RESIDENT) vs Inline K_MC_DP byte-exact terrain & float-exact density parity.
 *   G4: 4-slot async pipelined ring (pvc_ring_submit/wait across 4 host pthreads in [128..368) MiB)
 *       vs 1-slot stop-and-wait (3 interleaved repeats, real terrain batches, live KNC hardware PMU).
 *   G5: Backward compatibility check on legacy OFF_REQ/OFF_REPLY doorbell. */
#define _GNU_SOURCE
#include "pvc.h"
#include "dpworker.h"
#include "worldstore.h"
#include "link.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint64_t up64(uint64_t v) { return (v + 63ULL) & ~63ULL; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint64_t fnv1a_host(const uint8_t *p, uint64_t len)
{
    uint64_t h = 14695981039346656037ULL;
    for (uint64_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

struct chunk_case {
    uint32_t params_len;
    uint32_t out_len;
    uint32_t dens_bytes;
    struct dp_vol vol;
    const uint8_t *params;
    const uint8_t *want;
    const uint32_t *dens;
};

struct preset_data {
    char name[96];
    const uint8_t *prog;
    uint32_t plen;
    uint32_t height;
    uint32_t nchunks;
    struct chunk_case *chunks;
    int64_t arena;
};

static struct preset_data *load_terrain_cases(const char *path, uint8_t **raw_out, uint32_t *npre_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = NULL;
    if (posix_memalign((void **)&d, 64, (size_t)up64((uint64_t)sz)) != 0) exit(2);
    if (fread(d, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "short read\n"); exit(2); }
    fclose(f);
    if (rd32(d) != 0x43525254u || rd32(d + 4) != 1 || rd64(d + 16) != (uint64_t)sz) {
        fprintf(stderr, "invalid TRRC file\n");
        exit(2);
    }
    uint32_t npre = rd32(d + 8);
    struct preset_data *ps = calloc(npre, sizeof(*ps));
    long at = 64;
    for (uint32_t p = 0; p < npre; p++) {
        memcpy(ps[p].name, d + at, 95);
        ps[p].name[95] = 0;
        ps[p].plen = (uint32_t)rd64(d + at + 96);
        ps[p].nchunks = rd32(d + at + 104);
        ps[p].height = rd32(d + at + 112);
        at += 128;
        ps[p].prog = d + at;
        at += (long)up64(ps[p].plen);
        ps[p].chunks = calloc(ps[p].nchunks, sizeof(struct chunk_case));
        for (uint32_t c = 0; c < ps[p].nchunks; c++) {
            struct chunk_case *cc = &ps[p].chunks[c];
            cc->params_len = rd32(d + at + 12);
            cc->out_len = rd32(d + at + 16);
            cc->dens_bytes = rd32(d + at + 20);
            memcpy(&cc->vol, d + at + 64, 64);
            cc->params = d + at + 128;
            cc->want = cc->params + up64(cc->params_len);
            cc->dens = (const uint32_t *)(cc->want + up64(cc->out_len));
            at += 128 + (long)(up64(cc->params_len) + up64(cc->out_len) + up64(cc->dens_bytes));
        }
        ps[p].arena = dp_density_arena_bytes(ps[p].prog, ps[p].plen, &ps[p].chunks[0].vol);
    }
    *raw_out = d;
    *npre_out = npre;
    return ps;
}

static int call_world(struct pvc *w, uint64_t aux_off, uint64_t out_off, const struct ws_req *rq,
                      const void *payload, struct ws_reply *ws_rep, struct vpu_reply *vrep)
{
    uint64_t req_bytes = sizeof(struct ws_req) + (payload ? rq->payload_len : 0ULL);
    memcpy((void *)(w->base + aux_off), rq, sizeof(struct ws_req));
    if (payload && rq->payload_len) {
        memcpy((void *)(w->base + aux_off + sizeof(struct ws_req)), payload, rq->payload_len);
    }
    struct vpu_request vr = {
        .seq = 0,
        .kernel = VPU_K_MC_WORLD,
        .threads = 1,
        .n = 1,
        .in_off = 4096,
        .out_off = out_off,
        .aux_off = aux_off,
        .aux_len = req_bytes,
    };
    int rc = pvc_submit(w, vr, vrep, 15.0, NULL);
    if (rc != 0) return -1;
    memcpy(ws_rep, (const void *)(w->base + out_off), sizeof(struct ws_reply));
    return 0;
}

/* Build a multi-chunk terrain (or density) K_MC_DP request directly in the host window at aux_off. */
static void stage_dp_batch(struct pvc *w, uint64_t aux_off, uint64_t out_off,
                           const struct preset_data *ps, uint32_t njobs, uint32_t job_kind,
                           int use_resident, uint32_t slot_id, uint32_t gen_id,
                           uint32_t threads, struct vpu_request *vreq_out, uint64_t *out_bytes_out)
{
    uint8_t *blk = (uint8_t *)(w->base + aux_off);
    const uint32_t jobs_off = 64u;
    uint32_t cur = jobs_off + (uint32_t)up64((uint64_t)njobs * sizeof(struct dpw_job));
    uint32_t prog_off = DPW_PROG_RESIDENT;
    uint32_t prog_len = dpw_pack_res(slot_id, gen_id);
    if (!use_resident) {
        prog_off = cur;
        prog_len = ps->plen;
        memcpy(blk + prog_off, ps->prog, ps->plen);
        cur += (uint32_t)up64(ps->plen);
    }
    const uint32_t status_bytes = dpw_status_bytes(njobs);
    uint32_t out_cur = status_bytes;
    struct dpw_job *jobs = (struct dpw_job *)(blk + jobs_off);
    uint64_t max_scratch = 0;

    for (uint32_t i = 0; i < njobs; i++) {
        const struct chunk_case *cc = &ps->chunks[i % ps->nchunks];
        const uint32_t vol_off = cur;
        memcpy(blk + vol_off, &cc->vol, 64);
        cur += 64u;
        uint32_t terr_off = 0;
        uint32_t job_out_len;
        if (job_kind == DPW_J_TERRAIN) {
            terr_off = cur;
            memcpy(blk + terr_off, cc->params, cc->params_len);
            cur += (uint32_t)up64(cc->params_len);
            job_out_len = (uint32_t)up64(cc->out_len);
            uint64_t sc = up64(dpw_terrain_job_scratch((uint64_t)ps->arena, ps->height));
            if (sc > max_scratch) max_scratch = sc;
        } else {
            job_out_len = (uint32_t)up64(4ULL * cc->vol.npad);
            uint64_t sc = up64((uint64_t)ps->arena);
            if (sc > max_scratch) max_scratch = sc;
        }
        memset(&jobs[i], 0, sizeof(jobs[i]));
        jobs[i].kind = job_kind;
        jobs[i].prog_off = prog_off;
        jobs[i].prog_len = prog_len;
        jobs[i].vol_off = vol_off;
        jobs[i].nhost = 0;
        jobs[i].out_off = out_cur;
        jobs[i].out_len = job_out_len;
        if (job_kind == DPW_J_TERRAIN) {
            jobs[i].terr_off = terr_off;
            jobs[i].terr_len = cc->params_len;
            jobs[i].height = ps->height;
        }
        out_cur += job_out_len;
    }

    struct dpw_head h;
    memset(&h, 0, sizeof(h));
    h.magic = DPW_MAGIC;
    h.version = DPW_VERSION;
    h.njobs = njobs;
    h.jobs_off = jobs_off;
    h.total_bytes = cur;
    h.out_bytes = out_cur;
    h.slice_scratch = (uint32_t)max_scratch;
    memcpy(blk, &h, sizeof(h));

    *out_bytes_out = out_cur;
    *vreq_out = (struct vpu_request){
        .seq = 0,
        .kernel = VPU_K_MC_DP,
        .threads = threads,
        .n = max_scratch * (uint64_t)threads,
        .in_off = out_cur,
        .out_off = out_off,
        .aux_off = aux_off,
        .aux_len = cur,
    };
}

static uint64_t verify_dp_batch(struct pvc *w, uint64_t out_off, const struct preset_data *ps,
                                uint32_t njobs, uint32_t job_kind, uint64_t *bad_stat_out)
{
    const uint8_t *out = (const uint8_t *)(w->base + out_off);
    const int32_t *st = (const int32_t *)out;
    uint32_t out_cur = dpw_status_bytes(njobs);
    uint64_t diffs = 0, bad_stat = 0;
    for (uint32_t i = 0; i < njobs; i++) {
        const struct chunk_case *cc = &ps->chunks[i % ps->nchunks];
        if (st[i] != 0) bad_stat++;
        if (job_kind == DPW_J_TERRAIN) {
            const uint8_t *got = out + out_cur;
            if (memcmp(got, cc->want, cc->out_len) != 0) {
                for (uint32_t b = 0; b < cc->out_len; b++) diffs += (got[b] != cc->want[b]);
            }
            out_cur += (uint32_t)up64(cc->out_len);
        } else {
            const uint32_t *got = (const uint32_t *)(out + out_cur);
            for (uint32_t k = 0; k < cc->vol.n; k++) {
                if (got[k] != cc->dens[k]) diffs++;
            }
            out_cur += (uint32_t)up64(4ULL * cc->vol.npad);
        }
    }
    *bad_stat_out = bad_stat;
    return diffs;
}

/* Ring worker thread for G4 (4 concurrent host threads owning disjoint 60 MiB slices in [128..368) MiB) */
struct ring_worker_arg {
    struct pvc *w;
    const struct preset_data *ps;
    uint32_t slot;
    uint32_t batches;
    uint32_t njobs;
    uint32_t threads;
    uint32_t prog_slot;
    uint32_t prog_gen;
    pthread_barrier_t *bar;
    uint64_t diffs;
    uint64_t bad_stat;
    uint64_t card_total_ns;
    uint64_t card_pull_ns;
    uint64_t card_comp_ns;
    uint64_t card_push_ns;
    double host_wait_s;
};

static void *ring_worker_fn(void *argp)
{
    struct ring_worker_arg *a = (struct ring_worker_arg *)argp;
    const uint64_t slot_base = (128ULL + (uint64_t)a->slot * 60ULL) * 1048576ULL;
    const uint64_t aux_off = slot_base;
    const uint64_t out_off = slot_base + 16ULL * 1048576ULL; /* 16 MiB aux, 44 MiB out */
    pthread_barrier_wait(a->bar);
    for (uint32_t b = 0; b < a->batches; b++) {
        struct vpu_request vr;
        uint64_t ob = 0;
        stage_dp_batch(a->w, aux_off, out_off, a->ps, a->njobs, DPW_J_TERRAIN, 1,
                       a->prog_slot, a->prog_gen, a->threads, &vr, &ob);
        uint64_t seq = pvc_ring_submit(a->w, a->slot, vr);
        struct vpu_reply rep;
        double ws = 0.0;
        if (pvc_ring_wait(a->w, a->slot, seq, &rep, 30.0, &ws) != 0 || rep.status != VPU_OK) {
            fprintf(stderr, "ring slot %u batch %u failed (status=%d)\n", a->slot, b, rep.status);
            exit(1);
        }
        a->host_wait_s += ws;
        a->card_total_ns += rep.total_ns;
        a->card_pull_ns += rep.pull_ns;
        a->card_comp_ns += rep.compute_ns;
        a->card_push_ns += rep.push_ns;
        uint64_t bs = 0;
        a->diffs += verify_dp_batch(a->w, out_off, a->ps, a->njobs, DPW_J_TERRAIN, &bs);
        a->bad_stat += bs;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *cases_path = argc > 1 ? argv[1]
        : "/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload/out/harness/cardterrain/terrain-cases.bin";
    const uint32_t cache_mb = argc > 2 ? (uint32_t)atoi(argv[2]) : 12288u;
    const uint32_t card_threads = argc > 3 ? (uint32_t)atoi(argv[3]) : 240u;

    uint8_t *raw = NULL;
    uint32_t npre = 0;
    struct preset_data *ps = load_terrain_cases(cases_path, &raw, &npre);
    printf("LOADED %s: %u presets\n", cases_path, npre);
    for (uint32_t p = 0; p < npre; p++) {
        printf("  preset[%u] %-16s plen=%u B height=%u chunks=%u arena=%lld B\n",
               p, ps[p].name, ps[p].plen, ps[p].height, ps[p].nchunks, (long long)ps[p].arena);
    }

    struct pvc w;
    if (pvc_open(&w, "/dev/shm/phi-hostmem") != 0) { perror("pvc_open"); return 2; }
    if (pvc_ready(&w, 5.0) != 0) { fprintf(stderr, "card worker not ready\n"); return 2; }
    printf("PVC connected: window=%zu MiB, card_threads=%u\n", w.len / 1048576u, card_threads);

    const uint64_t W_AUX = 16ULL * 1048576ULL;
    const uint64_t W_OUT = 32ULL * 1048576ULL;

    /* ---- G1: Upload all presets into GDDR5 resident store + negative control ---- */
    int g1_pass = 1;
    for (uint32_t p = 0; p < npre; p++) {
        struct ws_req rq = {
            .magic = WS_MAGIC, .version = WS_VERSION, .op = WS_OP_PUT_PROG,
            .slot_id = p, .gen_id = 1u, .flags = WS_F_DP_PROG,
            .payload_len = (uint32_t)up64(ps[p].plen),
        };
        uint8_t *padded = calloc(1, rq.payload_len);
        memcpy(padded, ps[p].prog, ps[p].plen);
        uint64_t expect_fnv = fnv1a_host(padded, rq.payload_len);
        struct ws_reply wrep;
        struct vpu_reply vrep;
        if (call_world(&w, W_AUX, W_OUT, &rq, padded, &wrep, &vrep) != 0 ||
            vrep.status != VPU_OK || wrep.status != 0 || wrep.fnv1a64 != expect_fnv) {
            printf("G1 FAIL preset %u: vrep=%d wrep=%d fnv=%016llx vs %016llx\n",
                   p, vrep.status, wrep.status, (unsigned long long)wrep.fnv1a64, (unsigned long long)expect_fnv);
            g1_pass = 0;
        } else {
            printf("G1_UPLOAD slot=%u %-16s len=%u B huge=%u fnv=%016llx pull=%.2f ms comp=%.2f ms\n",
                   p, ps[p].name, rq.payload_len, wrep.huge_backed, (unsigned long long)wrep.fnv1a64,
                   vrep.pull_ns / 1e6, vrep.compute_ns / 1e6);
        }
        free(padded);
    }
    /* Negative control: flip bit 0 of DP program magic -> must return ws_reply.status == -4 */
    {
        uint32_t plen = (uint32_t)up64(ps[0].plen);
        uint8_t *badp = calloc(1, plen);
        memcpy(badp, ps[0].prog, ps[0].plen);
        badp[0] ^= 1u;
        struct ws_req rq = {
            .magic = WS_MAGIC, .version = WS_VERSION, .op = WS_OP_PUT_PROG,
            .slot_id = 63u, .gen_id = 1u, .flags = WS_F_DP_PROG, .payload_len = plen,
        };
        struct ws_reply wrep;
        struct vpu_reply vrep;
        int rc = call_world(&w, W_AUX, W_OUT, &rq, badp, &wrep, &vrep);
        int neg_ok = (rc == 0 && vrep.status == VPU_E_REQUEST && wrep.status == -4);
        printf("G1_NEG_CONTROL corrupt_magic: vrep=%d wrep=%d -> %s\n",
               vrep.status, wrep.status, neg_ok ? "PASS" : "FAIL");
        if (!neg_ok) g1_pass = 0;
        free(badp);
    }
    printf("G1_WORLD_UPLOAD: %s\n", g1_pass ? "PASS" : "FAIL");

    /* ---- G2: Allocate 12 GiB GDDR5 hugepage-backed chunk slab cache ---- */
    struct ws_req crq = {
        .magic = WS_MAGIC, .version = WS_VERSION, .op = WS_OP_INIT_CACHE,
        .max_mb = cache_mb, .chunk_bytes = 262144u,
    };
    struct ws_reply crep;
    struct vpu_reply cvrep;
    int g2_rc = call_world(&w, W_AUX, W_OUT, &crq, NULL, &crep, &cvrep);
    int g2_pass = (g2_rc == 0 && cvrep.status == VPU_OK && crep.status == 0 &&
                   crep.huge_backed == 1 && crep.cache_cap_bytes == (uint64_t)cache_mb * 1048576ULL);
    printf("G2_GDDR_CACHE: req=%u MiB got=%llu MiB slabs=%llu huge=%u comp=%.2f ms -> %s\n",
           cache_mb, (unsigned long long)(crep.cache_cap_bytes / 1048576ULL),
           (unsigned long long)crep.cache_chunks_cap, crep.huge_backed, cvrep.compute_ns / 1e6,
           g2_pass ? "PASS" : "FAIL");

    /* ---- G3: Resident vs Inline K_MC_DP parity across ALL presets (terrain + density) ---- */
    int g3_pass = 1;
    for (uint32_t p = 0; p < npre; p++) {
        const uint32_t nj = ps[p].nchunks;
        for (int kind_idx = 0; kind_idx < 2; kind_idx++) {
            const uint32_t jk = kind_idx == 0 ? DPW_J_TERRAIN : DPW_J_DENSITY;
            const char *kname = kind_idx == 0 ? "TERRAIN" : "DENSITY";
            struct vpu_request vr_in, vr_res;
            struct vpu_reply rp_in, rp_res;
            uint64_t ob = 0, bs_in = 0, bs_res = 0;

            stage_dp_batch(&w, W_AUX, W_OUT, &ps[p], nj, jk, 0, p, 1u, card_threads, &vr_in, &ob);
            if (pvc_submit(&w, vr_in, &rp_in, 30.0, NULL) != 0 || rp_in.status != VPU_OK) g3_pass = 0;
            uint64_t diff_in = verify_dp_batch(&w, W_OUT, &ps[p], nj, jk, &bs_in);

            stage_dp_batch(&w, W_AUX, W_OUT, &ps[p], nj, jk, 1, p, 1u, card_threads, &vr_res, &ob);
            if (pvc_submit(&w, vr_res, &rp_res, 30.0, NULL) != 0 || rp_res.status != VPU_OK) g3_pass = 0;
            uint64_t diff_res = verify_dp_batch(&w, W_OUT, &ps[p], nj, jk, &bs_res);

            if (diff_in || bs_in || diff_res || bs_res) g3_pass = 0;
            printf("G3 %-14s %-7s nj=%2u | inline aux=%6llu B tot=%.2f ms (diff=%llu) | resident aux=%6llu B tot=%.2f ms (diff=%llu) | saved=%lld B\n",
                   ps[p].name, kname, nj,
                   (unsigned long long)vr_in.aux_len, rp_in.total_ns / 1e6, (unsigned long long)diff_in,
                   (unsigned long long)vr_res.aux_len, rp_res.total_ns / 1e6, (unsigned long long)diff_res,
                   (long long)(vr_in.aux_len - vr_res.aux_len));
        }
    }
    printf("G3_RESIDENT_PARITY: %s\n", g3_pass ? "PASS" : "FAIL");

    /* ---- G4: Interleaved 1-Slot Stop-and-Wait vs 4-Slot Async Pipelined Ring (Overworld preset 0) ---- */
    /* 3 interleaved rounds, each round = 24 batches x 120 chunks = 2,880 real Overworld terrain chunks */
    const uint32_t ROUNDS = 3u;
    const uint32_t BATCHES = 24u;
    const uint32_t NJ = 120u;
    int g4_pass = 1;
    double s1_cps[3], s4_cps[3];
    double s1_busy[3], s4_busy[3];

    struct mc_pmu_stats pmu0, pmu1;
    pvc_read_pmu(&w, &pmu0);

    for (uint32_t r = 0; r < ROUNDS; r++) {
        /* 1-slot stop-and-wait (resident program, legacy doorbell) */
        double t0 = pvc_now();
        uint64_t ctot = 0, cpull = 0, ccomp = 0, cpush = 0, diffs = 0, bstat = 0;
        for (uint32_t b = 0; b < BATCHES; b++) {
            struct vpu_request vr;
            struct vpu_reply rep;
            uint64_t ob = 0, bs = 0;
            stage_dp_batch(&w, 128ULL * 1048576ULL, 144ULL * 1048576ULL, &ps[0], NJ, DPW_J_TERRAIN,
                           1, 0u, 1u, card_threads, &vr, &ob);
            if (pvc_submit(&w, vr, &rep, 30.0, NULL) != 0 || rep.status != VPU_OK) { g4_pass = 0; break; }
            ctot += rep.total_ns; cpull += rep.pull_ns; ccomp += rep.compute_ns; cpush += rep.push_ns;
            diffs += verify_dp_batch(&w, 144ULL * 1048576ULL, &ps[0], NJ, DPW_J_TERRAIN, &bs);
            bstat += bs;
        }
        double wall1 = pvc_now() - t0;
        s1_cps[r] = (double)(BATCHES * NJ) / wall1;
        s1_busy[r] = (ctot / 1e9) / wall1 * 100.0;
        if (diffs || bstat) g4_pass = 0;
        printf("G4_R%u 1-SLOT: wall=%.3f s | %7.1f chunks/s | busy=%5.1f%% | avg pull=%.2f comp=%.2f push=%.2f tot=%.2f ms | diffs=%llu\n",
               r, wall1, s1_cps[r], s1_busy[r],
               cpull / 1e6 / BATCHES, ccomp / 1e6 / BATCHES, cpush / 1e6 / BATCHES, ctot / 1e6 / BATCHES,
               (unsigned long long)diffs);

        /* 4-slot async pipelined ring (4 host pthreads, 6 batches each = 24 batches = 2,880 chunks) */
        pthread_t th[4];
        struct ring_worker_arg wa[4];
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, 5);
        for (uint32_t s = 0; s < 4; s++) {
            wa[s] = (struct ring_worker_arg){
                .w = &w, .ps = &ps[0], .slot = s, .batches = BATCHES / 4u, .njobs = NJ,
                .threads = card_threads, .prog_slot = 0u, .prog_gen = 1u, .bar = &bar,
            };
            pthread_create(&th[s], NULL, ring_worker_fn, &wa[s]);
        }
        pthread_barrier_wait(&bar);
        double t4 = pvc_now();
        for (uint32_t s = 0; s < 4; s++) pthread_join(th[s], NULL);
        double wall4 = pvc_now() - t4;
        pthread_barrier_destroy(&bar);

        uint64_t rtot = 0, rpull = 0, rcomp = 0, rpush = 0, rdiffs = 0, rbstat = 0;
        for (uint32_t s = 0; s < 4; s++) {
            rtot += wa[s].card_total_ns; rpull += wa[s].card_pull_ns;
            rcomp += wa[s].card_comp_ns; rpush += wa[s].card_push_ns;
            rdiffs += wa[s].diffs; rbstat += wa[s].bad_stat;
        }
        s4_cps[r] = (double)(BATCHES * NJ) / wall4;
        s4_busy[r] = (rtot / 1e9) / wall4 * 100.0;
        if (rdiffs || rbstat) g4_pass = 0;
        printf("G4_R%u 4-RING: wall=%.3f s | %7.1f chunks/s | busy=%5.1f%% | avg pull=%.2f comp=%.2f push=%.2f tot=%.2f ms | diffs=%llu | speedup=%.2fx\n",
               r, wall4, s4_cps[r], s4_busy[r],
               rpull / 1e6 / BATCHES, rcomp / 1e6 / BATCHES, rpush / 1e6 / BATCHES, rtot / 1e6 / BATCHES,
               (unsigned long long)rdiffs, s4_cps[r] / s1_cps[r]);
    }

    pvc_read_pmu(&w, &pmu1);
    uint64_t dv_inst = pmu1.vpu_inst - pmu0.vpu_inst;
    uint64_t dv_elem = pmu1.vpu_elem - pmu0.vpu_elem;
    double avg_lanes = dv_inst ? (double)dv_elem / (double)dv_inst : 0.0;
    printf("G4_PMU_LIVE: vpu_inst=%llu vpu_elem=%llu avg_lanes=%.2f/16 jobs_done=%llu res_hits=%llu ring_done=%llu gddr_prog=%llu B gddr_cache=%llu MiB\n",
           (unsigned long long)dv_inst, (unsigned long long)dv_elem, avg_lanes,
           (unsigned long long)pmu1.jobs_done, (unsigned long long)pmu1.resident_hits,
           (unsigned long long)pmu1.ring_completed, (unsigned long long)pmu1.gddr_prog_bytes,
           (unsigned long long)(pmu1.gddr_cache_bytes / 1048576ULL));
    printf("G4_ASYNC_RING: %s\n", g4_pass ? "PASS" : "FAIL");

    /* ---- G5: Legacy doorbell inline regression check after ring bursts ---- */
    struct vpu_request vr5;
    struct vpu_reply rp5;
    uint64_t ob5 = 0, bs5 = 0;
    stage_dp_batch(&w, W_AUX, W_OUT, &ps[0], ps[0].nchunks, DPW_J_TERRAIN, 0, 0u, 1u, card_threads, &vr5, &ob5);
    int g5_rc = pvc_submit(&w, vr5, &rp5, 30.0, NULL);
    uint64_t d5 = (g5_rc == 0 && rp5.status == VPU_OK)
        ? verify_dp_batch(&w, W_OUT, &ps[0], ps[0].nchunks, DPW_J_TERRAIN, &bs5) : 999999ULL;
    int g5_pass = (g5_rc == 0 && rp5.status == VPU_OK && d5 == 0 && bs5 == 0);
    printf("G5_LEGACY_COMPAT: status=%d diffs=%llu -> %s\n", rp5.status, (unsigned long long)d5, g5_pass ? "PASS" : "FAIL");

    int all_pass = g1_pass && g2_pass && g3_pass && g4_pass && g5_pass;
    printf("PHASE1_GATE: %s\n", all_pass ? "ALL PASS" : "FAIL");
    return all_pass ? 0 : 1;
}
