/* poly120: stage 1 gate. The worker's own K_POLY30 operator (out[i] = a degree-30 Horner polynomial
 * of in[i], float32) run over the pool's threads through the mod's client, every output bit checked
 * against this host's fused multiply-add unit. Proves the client and the 120-thread pool, nothing more.
 *   poly120 [N [THREADS [ROUNDS]]]   N elements (rounded down to VPU_CHUNK), default 1048576 120 3 */
#include "pvc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEG 30
#define LANES 16

int main(int argc, char **argv)
{
    uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 0) : 1048576, bad, ctl;
    uint32_t threads = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 120;
    int rounds = argc > 3 ? atoi(argv[3]) : 3, fail = 0;
    uint64_t in_off = VPU_OFF_DATA, coef_off, out_off, coef_len = (DEG + 1) * LANES * 4;
    float cv[DEG + 1], *in, *coef, *out;
    uint32_t *want;
    struct pvc w;
    struct vpu_reply rep;

    n -= n % VPU_CHUNK;
    if (!n || rounds < 1) { fprintf(stderr, "poly120: N must be at least %u, ROUNDS at least 1\n", VPU_CHUNK); return 2; }
    if (pvc_open(&w, "/dev/shm/phi-hostmem")) { perror("poly120: /dev/shm/phi-hostmem"); return 1; }
    coef_off = pvc_round(in_off + n * 4);
    out_off = pvc_round(coef_off + coef_len);
    if (pvc_round(out_off + n * 4) + VPU_BLOCK > w.len) { fprintf(stderr, "poly120: N does not fit the window of %zu bytes\n", w.len); return 2; }
    if (pvc_ready(&w, 5.0)) { fprintf(stderr, "poly120: the worker is not polling (no VPU_MAGIC)\n"); return 1; }

    in = (float *)(w.base + in_off);
    coef = (float *)(w.base + coef_off);
    out = (float *)(w.base + out_off);
    want = malloc(n * sizeof *want);
    if (!want) return 1;
    for (int k = 0; k <= DEG; k++) cv[k] = 1.0f + (float)k * 0.01f;
    for (int k = 0; k <= DEG; k++) for (int l = 0; l < LANES; l++) coef[k * LANES + l] = cv[k];
    for (uint64_t i = 0; i < n; i++) {
        float x = 0.5f + (float)(i % 64) * 0.001f, acc = cv[0];
        in[i] = x;
        for (int k = 1; k <= DEG; k++) acc = __builtin_fmaf(x, acc, cv[k]);
        memcpy(&want[i], &acc, 4);
    }
    printf("poly120: n %llu, threads asked %u, window offsets in %llu coef %llu out %llu\n", (unsigned long long)n, threads,
           (unsigned long long)in_off, (unsigned long long)coef_off, (unsigned long long)out_off);
    for (int r = 0; r < rounds; r++) {
        struct vpu_request req = { 0, VPU_K_POLY30, threads, n, in_off, out_off, coef_off, coef_len };
        double wall = 0;
        memset(out, 0xa5, n * 4);
        if (pvc_submit(&w, req, &rep, 60.0, &wall)) { fprintf(stderr, "poly120: no reply within 60 s\n"); return 1; }
        bad = 0;
        for (uint64_t i = 0; i < n; i++) { uint32_t g; memcpy(&g, &out[i], 4); bad += g != want[i]; }
        /* the comparator's control: one expected value flipped must give exactly one more mismatch */
        want[n / 2] ^= 1; ctl = 0;
        for (uint64_t i = 0; i < n; i++) { uint32_t g; memcpy(&g, &out[i], 4); ctl += g != want[i]; }
        want[n / 2] ^= 1;
        printf("round %d: status %d, slices %d, wrong %llu of %llu, control %llu (want %llu); ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f; %.2f GFLOP/s on the units\n",
               r + 1, rep.status, rep.threads, (unsigned long long)bad, (unsigned long long)n, (unsigned long long)ctl, (unsigned long long)bad + 1,
               (double)rep.compute_ns / 1e6, (double)rep.pull_ns / 1e6, (double)rep.push_ns / 1e6, (double)rep.total_ns / 1e6, wall * 1e3,
               rep.compute_ns ? 2.0 * DEG * (double)n / (double)rep.compute_ns : 0.0);
        fail |= rep.status != VPU_OK || bad != 0 || ctl != bad + 1;
    }
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
