/* dpjobs: request kind 49 (K_MC_DP, src/card/dpworker.h) through the worker's real protocol, against
 * what the game computed. It takes one program and its chunk volumes out of the file DumpDensity
 * wrote (out/harness/dpcard), builds one request block of JOBS density jobs (job i = chunk volume
 * i mod the volumes the file holds), proves the block with the worker's own check compiled for the
 * host, sends it, and compares every float of every job with the game's answer, bit for bit.
 *   dpjobs CASES PROGRAM [JOBS [THREADS [ROUNDS]]]     e.g. dpjobs density-cases.bin overworld-finalDensity 120 120 3 */
#include "pvc.h"
#include "dpworker.h"
#include "link.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static int nan4(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu); }

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: dpjobs CASES PROGRAM [JOBS [THREADS [ROUNDS]]]\n"); return 2; }
    size_t flen;
    uint8_t *d = slurp(argv[1], &flen);
    uint32_t njobs = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 0) : 120;
    uint32_t threads = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) : 120;
    int rounds = argc > 5 ? atoi(argv[5]) : 3, fail = 0;
    if (flen < 64 || ((uint32_t *)d)[0] != 0x44435044u || ((uint32_t *)d)[1] != 1) { fprintf(stderr, "dpjobs: %s is not a DPCD version 1 file\n", argv[1]); return 2; }
    if (njobs == 0 || njobs > DPW_MAX_JOBS || threads == 0) { fprintf(stderr, "dpjobs: jobs 1..%u, threads at least 1\n", DPW_MAX_JOBS); return 2; }

    /* the program and its chunk volumes (16 x height x 16, step 1) with the game's answers */
    const uint8_t *prog = NULL;
    uint64_t plen = 0;
    const struct dp_vol *vols[16];
    const uint32_t *want[16];
    uint32_t nvol = 0, nprog = ((uint32_t *)d)[2];
    size_t at = 64;
    for (uint32_t p = 0; p < nprog && !prog; p++) {
        const char *name = (const char *)(d + at);
        uint64_t len;
        uint32_t ncases;
        memcpy(&len, d + at + 96, 8);
        memcpy(&ncases, d + at + 104, 4);
        at += 128;
        const uint8_t *here = d + at;
        at += up64(len);
        for (uint32_t c = 0; c < ncases; c++) {
            const struct dp_vol *v = (const struct dp_vol *)(d + at);
            at += 64;
            if (!strcmp(name, argv[2]) && v->sx == 16 && v->sz == 16 && v->stepx == 1 && nvol < 16) { vols[nvol] = v; want[nvol++] = (const uint32_t *)(d + at); }
            at += 4ul * v->npad;
        }
        if (!strcmp(name, argv[2])) { prog = here; plen = len; }
    }
    if (!prog || !nvol) { fprintf(stderr, "dpjobs: no program %s with a chunk volume in %s\n", argv[2], argv[1]); return 2; }

    /* the request block: head, jobs, the program once, the volumes */
    int64_t arena = 0;
    for (uint32_t v = 0; v < nvol; v++) {
        int64_t a = dp_density_arena_bytes(prog, plen, vols[v]);
        if (a < 0) { fprintf(stderr, "dpjobs: the program refuses volume %u (%lld)\n", v, (long long)a); return 2; }
        if (a > arena) arena = a;
    }
    uint32_t jobs_off = 64, prog_off = jobs_off + 64 * njobs, vol_off = prog_off + up64(plen), total = vol_off + 64 * nvol;
    uint32_t status = dpw_status_bytes(njobs), out_bytes = status;
    uint8_t *blk = NULL;
    if (posix_memalign((void **)&blk, 64, total)) return 1;
    memset(blk, 0, total);
    struct dpw_head *h = (struct dpw_head *)blk;
    struct dpw_job *j = (struct dpw_job *)(blk + jobs_off);
    memcpy(blk + prog_off, prog, plen);
    for (uint32_t v = 0; v < nvol; v++) memcpy(blk + vol_off + 64 * v, vols[v], 64);
    unsigned long floats = 0;
    for (uint32_t i = 0; i < njobs; i++) {
        const struct dp_vol *v = vols[i % nvol];
        j[i] = (struct dpw_job){ .kind = DPW_J_DENSITY, .prog_off = prog_off, .prog_len = (uint32_t)plen, .vol_off = vol_off + 64 * (i % nvol),
                                 .nhost = 0, .out_off = out_bytes, .out_len = up64(4ull * v->npad) };
        out_bytes += j[i].out_len;
        floats += v->n;
    }
    *h = (struct dpw_head){ .magic = DPW_MAGIC, .version = DPW_VERSION, .njobs = njobs, .jobs_off = jobs_off, .total_bytes = total, .out_bytes = out_bytes,
                            .slice_scratch = up64((uint64_t)arena) };
    uint64_t scratch = (uint64_t)threads * h->slice_scratch;
    if (dpw_check(blk, total, out_bytes, scratch, threads) != 0) { fprintf(stderr, "dpjobs: the worker's own check (host build) refuses the block\n"); return 2; }
    blk[prog_off + 8] ^= 0x40; /* the check's control: a corrupted program must be refused */
    int refused = dpw_check(blk, total, out_bytes, scratch, threads) != 0;
    blk[prog_off + 8] ^= 0x40;

    struct pvc w;
    struct vpu_reply rep;
    if (pvc_open(&w, "/dev/shm/phi-hostmem")) { perror("dpjobs: /dev/shm/phi-hostmem"); return 1; }
    if (pvc_ready(&w, 5.0)) { fprintf(stderr, "dpjobs: the worker is not polling\n"); return 1; }
    uint64_t req_off = VPU_OFF_DATA, out_off = pvc_round(req_off + total);
    if (pvc_round(out_off + out_bytes) + VPU_BLOCK > w.len) { fprintf(stderr, "dpjobs: does not fit the window\n"); return 2; }
    printf("dpjobs: program %s (%llu bytes), %u jobs over %u chunk volumes, %lu floats, block %u bytes, output %u bytes, arena a slice %u bytes, threads asked %u; "
           "host check accepts the block, refuses a corrupted program: %s\n", argv[2], (unsigned long long)plen, njobs, nvol, floats, total, out_bytes, h->slice_scratch,
           threads, refused ? "yes" : "NO");
    fail |= !refused;
    if (pvc_lock(&w, 10.0)) { fprintf(stderr, "dpjobs: the window's lock is held by another client\n"); return 1; }
    memcpy((void *)(w.base + req_off), blk, total);
    for (int r = 0; r < rounds; r++) {
        struct vpu_request rq = { 0, VPU_K_MC_DP, threads, scratch, out_bytes, out_off, req_off, total };
        double wall = 0;
        memset((void *)(w.base + out_off), 0xa5, out_bytes);
        if (pvc_exchange(&w, rq, &rep, 120.0, &wall)) { fprintf(stderr, "dpjobs: no reply within 120 s\n"); pvc_unlock(&w); return 1; }
        const uint8_t *out = (const uint8_t *)(w.base + out_off);
        unsigned long wrong = 0, nan_only = 0, bad_status = 0, control = 0;
        for (uint32_t i = 0; i < njobs && rep.status == VPU_OK; i++) {
            const struct dp_vol *v = vols[i % nvol];
            const uint32_t *got = (const uint32_t *)(out + j[i].out_off), *exp = want[i % nvol];
            bad_status += ((const int32_t *)out)[i] != 0;
            for (uint32_t k = 0; k < v->n; k++) {
                if (got[k] == exp[k]) continue;
                if (nan4(got[k]) && nan4(exp[k])) nan_only++; else wrong++;
            }
        }
        if (rep.status == VPU_OK) { /* the judge's control: one flipped expected bit must be one difference */
            const uint32_t *got = (const uint32_t *)(out + j[0].out_off);
            control = (got[vols[0]->n / 2] != (want[0][vols[0]->n / 2] ^ 1u)) ? 1 : 0;
        }
        printf("round %d: status %d, slices %d, wrong %lu of %lu, NaN payload only %lu, jobs with a bad status %lu, control %lu (want 1); "
               "ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f; %.1f chunks a second on the pool, %.3f ms a chunk a slice\n",
               r + 1, rep.status, rep.threads, wrong, floats, nan_only, bad_status, control, (double)rep.compute_ns / 1e6, (double)rep.pull_ns / 1e6,
               (double)rep.push_ns / 1e6, (double)rep.total_ns / 1e6, wall * 1e3, rep.compute_ns ? njobs * 1e9 / (double)rep.compute_ns : 0.0,
               njobs ? (double)rep.compute_ns / 1e6 * (rep.threads > 0 ? rep.threads : 1) / njobs : 0.0);
        fail |= rep.status != VPU_OK || wrong != 0 || bad_status != 0 || control != 1;
    }
    pvc_unlock(&w);
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
