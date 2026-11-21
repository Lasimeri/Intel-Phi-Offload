/* dpsplit: can one chunk's density volume be computed as several sub-volumes, on several slices, and
 * still equal the game bit for bit? It takes a program and its chunk volumes (16 x height x 16, with the
 * game's answers) from the file DumpDensity wrote, cuts every chunk into SPLIT x SPLIT columns in x and z
 * (SPLIT 1, 2 or 4: columns of 16, 8 or 4 blocks, so every cut lies on a 4-block cell boundary) and, with
 * YSPLIT > 1, each column into YSPLIT slabs in y (a slab's height must be a multiple of 8, the cell
 * height), runs one density job a piece, and compares every float of every piece with the game's answer
 * at the same block.
 *   dpsplit CASES PROGRAM CHUNKS SPLIT YSPLIT THREADS ROUNDS [local]
 * "local" runs the jobs in this process (dp_density, host build); otherwise they go to the card as one
 * request of kind 49 through the worker's protocol. */
#include "pvc.h"
#include "dpworker.h"
#include "link.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

struct piece { uint32_t chunk, px, pz, py; struct dp_vol vol; };

int main(int argc, char **argv)
{
    if (argc < 8) { fprintf(stderr, "usage: dpsplit CASES PROGRAM CHUNKS SPLIT YSPLIT THREADS ROUNDS [local]\n"); return 2; }
    size_t flen;
    uint8_t *d = slurp(argv[1], &flen);
    uint32_t nchunks = (uint32_t)strtoul(argv[3], NULL, 0), split = (uint32_t)strtoul(argv[4], NULL, 0), ysplit = (uint32_t)strtoul(argv[5], NULL, 0);
    uint32_t threads = (uint32_t)strtoul(argv[6], NULL, 0);
    int rounds = atoi(argv[7]), local = argc > 8 && !strcmp(argv[8], "local"), fail = 0;
    if (flen < 64 || ((uint32_t *)d)[0] != 0x44435044u || ((uint32_t *)d)[1] != 1) { fprintf(stderr, "dpsplit: %s is not a DPCD version 1 file\n", argv[1]); return 2; }
    if ((split != 1 && split != 2 && split != 4) || ysplit == 0 || nchunks == 0 || threads == 0) { fprintf(stderr, "dpsplit: SPLIT is 1, 2 or 4; YSPLIT, CHUNKS, THREADS at least 1\n"); return 2; }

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
    if (!prog || !nvol) { fprintf(stderr, "dpsplit: no program %s with a chunk volume in %s\n", argv[2], argv[1]); return 2; }
    const uint32_t height = (uint32_t)vols[0]->sy, side = 16 / split, slab = height / ysplit;
    if (height % ysplit || slab % 8) { fprintf(stderr, "dpsplit: a slab of %u blocks is not a multiple of the cell height 8\n", slab); return 2; }

    /* the pieces: chunk c, column (px, pz), slab py */
    const uint32_t njobs = nchunks * split * split * ysplit;
    if (njobs > DPW_MAX_JOBS) { fprintf(stderr, "dpsplit: %u jobs is more than %u\n", njobs, DPW_MAX_JOBS); return 2; }
    struct piece *pc = calloc(njobs, sizeof *pc);
    uint32_t k = 0;
    int64_t arena = 0;
    for (uint32_t c = 0; c < nchunks; c++)
        for (uint32_t pz = 0; pz < split; pz++)
            for (uint32_t px = 0; px < split; px++)
                for (uint32_t py = 0; py < ysplit; py++, k++) {
                    const struct dp_vol *w = vols[c % nvol];
                    pc[k] = (struct piece){ c % nvol, px, pz, py, *w };
                    pc[k].vol.sx = (int32_t)side; pc[k].vol.sz = (int32_t)side; pc[k].vol.sy = (int32_t)slab;
                    pc[k].vol.x0 = w->x0 + (int32_t)(px * side); pc[k].vol.z0 = w->z0 + (int32_t)(pz * side); pc[k].vol.y0 = w->y0 + (int32_t)(py * slab);
                    pc[k].vol.n = side * side * slab;
                    pc[k].vol.npad = (pc[k].vol.n + 15) & ~15u;
                    int64_t a = dp_density_arena_bytes(prog, plen, &pc[k].vol);
                    if (a < 0) { fprintf(stderr, "dpsplit: the program refuses piece %u (%lld)\n", k, (long long)a); return 2; }
                    if (a > arena) arena = a;
                }

    uint32_t jobs_off = 64, prog_off = jobs_off + 64 * njobs, vol_off = prog_off + up64(plen), total = vol_off + 64 * njobs;
    uint32_t status = dpw_status_bytes(njobs), out_bytes = status;
    uint8_t *blk = NULL;
    if (posix_memalign((void **)&blk, 64, total)) return 1;
    memset(blk, 0, total);
    struct dpw_head *h = (struct dpw_head *)blk;
    struct dpw_job *j = (struct dpw_job *)(blk + jobs_off);
    memcpy(blk + prog_off, prog, plen);
    unsigned long floats = 0;
    for (uint32_t i = 0; i < njobs; i++) {
        memcpy(blk + vol_off + 64 * i, &pc[i].vol, 64);
        j[i] = (struct dpw_job){ .kind = DPW_J_DENSITY, .prog_off = prog_off, .prog_len = (uint32_t)plen, .vol_off = vol_off + 64 * i, .nhost = 0,
                                 .out_off = out_bytes, .out_len = up64(4ull * pc[i].vol.npad) };
        out_bytes += j[i].out_len;
        floats += pc[i].vol.n;
    }
    *h = (struct dpw_head){ .magic = DPW_MAGIC, .version = DPW_VERSION, .njobs = njobs, .jobs_off = jobs_off, .total_bytes = total, .out_bytes = out_bytes,
                            .slice_scratch = up64((uint64_t)arena) };
    uint64_t scratch = (uint64_t)threads * h->slice_scratch;
    if (dpw_check(blk, total, out_bytes, scratch, threads) != 0) { fprintf(stderr, "dpsplit: the worker's own check (host build) refuses the block\n"); return 2; }
    printf("dpsplit: %s, %u chunks x %u x %u columns of %u blocks x %u slabs of %u = %u jobs, %lu floats, block %u bytes, output %u bytes, arena a slice %u bytes, %s\n",
           argv[2], nchunks, split, split, side, ysplit, slab, njobs, floats, total, out_bytes, h->slice_scratch, local ? "LOCAL (host build, one thread)" : "CARD");

    uint8_t *out = NULL;
    struct pvc w;
    uint64_t req_off = VPU_OFF_DATA, out_off = 0;
    if (local) {
        if (posix_memalign((void **)&out, 64, out_bytes)) return 1;
    } else {
        if (pvc_open(&w, "/dev/shm/phi-hostmem")) { perror("dpsplit: /dev/shm/phi-hostmem"); return 1; }
        if (pvc_ready(&w, 5.0)) { fprintf(stderr, "dpsplit: the worker is not polling\n"); return 1; }
        out_off = pvc_round(req_off + total);
        if (pvc_round(out_off + out_bytes) + VPU_BLOCK > w.len) { fprintf(stderr, "dpsplit: does not fit the window\n"); return 2; }
        if (pvc_lock(&w, 10.0)) { fprintf(stderr, "dpsplit: the window's lock is held by another client\n"); return 1; }
        memcpy((void *)(w.base + req_off), blk, total);
        out = (uint8_t *)(w.base + out_off);
    }
    for (int r = 0; r < rounds; r++) {
        struct vpu_reply rep = { 0 };
        double wall = 0, t0 = now_ms();
        memset(out, 0xa5, out_bytes);
        if (local) {
            void *arena_mem = NULL;
            if (posix_memalign(&arena_mem, 64, h->slice_scratch)) return 1;
            struct dpw_ctx ctx = { blk, out, arena_mem, h->slice_scratch };
            dpw_slice(&ctx, 0, 1);
            free(arena_mem);
            rep.threads = 1;
        } else {
            struct vpu_request rq = { 0, VPU_K_MC_DP, threads, scratch, out_bytes, out_off, req_off, total };
            if (pvc_exchange(&w, rq, &rep, 120.0, &wall)) { fprintf(stderr, "dpsplit: no reply within 120 s\n"); pvc_unlock(&w); return 1; }
        }
        double ms = now_ms() - t0;
        unsigned long wrong = 0, nan_only = 0, bad_status = 0, control = 0;
        for (uint32_t i = 0; i < njobs && rep.status == VPU_OK; i++) {
            const struct piece *p = &pc[i];
            const uint32_t *got = (const uint32_t *)(out + j[i].out_off), *exp = want[p->chunk];
            bad_status += ((const int32_t *)out)[i] != 0;
            for (uint32_t z = 0; z < side; z++)
                for (uint32_t x = 0; x < side; x++)
                    for (uint32_t y = 0; y < slab; y++) {
                        uint32_t g = got[y + (x + z * side) * slab];
                        uint32_t e = exp[(p->py * slab + y) + ((p->px * side + x) + (p->pz * side + z) * 16) * height];
                        if (g == e) continue;
                        if (nan4(g) && nan4(e)) nan_only++; else wrong++;
                        if (i == 0 && x == 0 && z == 0 && y == 0) control = 0;
                    }
        }
        if (rep.status == VPU_OK) control = ((const uint32_t *)(out + j[0].out_off))[0] != (want[pc[0].chunk][0] ^ 1u);
        printf("round %d: status %d, slices %d, wrong %lu of %lu, NaN payload only %lu, jobs with a bad status %lu, control %lu (want 1); ", r + 1, rep.status, rep.threads,
               wrong, floats, nan_only, bad_status, control);
        if (local) printf("host %.3f ms in all, %.3f ms a chunk on one thread\n", ms, ms / nchunks);
        else printf("ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f; %.3f ms of compute for %u chunks, %.1f chunks a second\n", (double)rep.compute_ns / 1e6,
                    (double)rep.pull_ns / 1e6, (double)rep.push_ns / 1e6, (double)rep.total_ns / 1e6, wall * 1e3, (double)rep.compute_ns / 1e6, nchunks,
                    rep.compute_ns ? nchunks * 1e9 / (double)rep.compute_ns : 0.0);
        fail |= rep.status != VPU_OK || wrong != 0 || bad_status != 0 || control != 1;
    }
    if (!local) pvc_unlock(&w);
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
