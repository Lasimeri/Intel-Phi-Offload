/* mcfills: the Perlin volume-fill kind through the worker's real protocol, against what the game
 * computed (out/ref/perlin from out/harness/PerlinRef). The request block goes into the window, one
 * request (VPU_K_MC_PERLIN) runs every fill on the pool, the floats come back and every valid one
 * is compared bit for bit.   mcfills REQUEST EXPECT [THREADS [ROUNDS]] */
#include "pvc.h"
#include "mcperlin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    void *p;
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
    p = malloc((size_t)n);
    if (n <= 0 || !p || fread(p, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: unreadable\n", path); exit(2); }
    fclose(f);
    *len = (size_t)n;
    return p;
}

static unsigned long compare(const uint8_t *base, const uint32_t *got, const uint32_t *want)
{
    const struct mc_head *h = (const struct mc_head *)base;
    const struct mc_fill *f = (const struct mc_fill *)(base + h->fills_off);
    unsigned long wrong = 0;
    for (uint32_t i = 0; i < h->nfills; i++)
        for (uint32_t col = 0; col < f[i].sx * f[i].sz; col++)
            for (uint32_t y = 0; y < f[i].sy; y++) {
                size_t at = f[i].out_index + (size_t)col * f[i].syp + y;
                wrong += got[at] != want[at];
            }
    return wrong;
}

int main(int argc, char **argv)
{
    size_t rlen, elen;
    if (argc < 3) { fprintf(stderr, "usage: mcfills REQUEST EXPECT [THREADS [ROUNDS]]\n"); return 2; }
    uint8_t *req = slurp(argv[1], &rlen);
    uint32_t *want = slurp(argv[2], &elen);
    uint32_t threads = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 0) : 120;
    int rounds = argc > 4 ? atoi(argv[4]) : 3, fail = 0;
    const struct mc_head *h = (const struct mc_head *)req;
    const struct mc_fill *f = (const struct mc_fill *)(req + h->fills_off);
    unsigned long points = 0;
    struct pvc w;
    struct vpu_reply rep;
    if (h->magic != MC_MAGIC || h->total_bytes != rlen || (size_t)h->out_floats * 4 != elen) { fprintf(stderr, "mcfills: not a matching pair\n"); return 2; }
    for (uint32_t i = 0; i < h->nfills; i++) points += (unsigned long)f[i].sx * f[i].sy * f[i].sz;
    if (pvc_open(&w, "/dev/shm/phi-hostmem")) { perror("mcfills: /dev/shm/phi-hostmem"); return 1; }
    if (pvc_ready(&w, 5.0)) { fprintf(stderr, "mcfills: the worker is not polling\n"); return 1; }
    uint64_t req_off = VPU_OFF_DATA, out_off = pvc_round(req_off + rlen);
    if (pvc_round(out_off + elen) + VPU_BLOCK > w.len) { fprintf(stderr, "mcfills: does not fit the window\n"); return 2; }
    memcpy((void *)(w.base + req_off), req, rlen);
    printf("mcfills: %u fills, %lu points, request %zu bytes, output %zu bytes, threads asked %u\n", h->nfills, points, rlen, elen, threads);
    for (int r = 0; r < rounds; r++) {
        struct vpu_request rq = { 0, VPU_K_MC_PERLIN, threads, h->nfills, elen, out_off, req_off, rlen };
        double wall = 0;
        unsigned long wrong, control;
        memset((void *)(w.base + out_off), 0xa5, elen);
        if (pvc_submit(&w, rq, &rep, 60.0, &wall)) { fprintf(stderr, "mcfills: no reply within 60 s\n"); return 1; }
        wrong = compare(req, (const uint32_t *)(w.base + out_off), want);
        want[f[0].out_index] ^= 1;
        control = compare(req, (const uint32_t *)(w.base + out_off), want);
        want[f[0].out_index] ^= 1;
        printf("round %d: status %d, slices %d, wrong %lu of %lu, control %lu (want %lu); ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f; %.2f ns a point on the pool\n",
               r + 1, rep.status, rep.threads, wrong, points, control, wrong + 1, (double)rep.compute_ns / 1e6, (double)rep.pull_ns / 1e6,
               (double)rep.push_ns / 1e6, (double)rep.total_ns / 1e6, wall * 1e3, (double)rep.compute_ns / (double)points);
        fail |= rep.status != VPU_OK || wrong != 0 || control != 1;
    }
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
