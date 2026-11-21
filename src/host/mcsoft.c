/* mcsoft.c: a software stand-in for the card worker's matrix service, on a window file of its own.
 * It speaks the protocol of card/vpu/vpu_proto.h for two kinds: K_MC_PERLIN (48), with the worker's own
 * request check and slice function (src/card/mcworker.c) and a scalar copy of the kernel, and K_MC_DP (49),
 * with the worker's own dpw_check and dpw_slice (src/card/dpworker.c) over the host build of the density
 * kernels. Like the worker it works on a private copy of the request block and writes the output back
 * afterwards. Kind 49 runs on one slice (the request names its slices; the check is made for one, the
 * output is the same whatever the slice count, since job i writes only its own floats).
 * It exists so the host side of the mod (batching, relocation, shattering, containment, the density
 * path) can be gated while the card is in use; it proves nothing about the card.
 *
 *   mcsoft WINDOW_FILE [seconds to live, default 900]
 */
#define _GNU_SOURCE
#include "mcperlin.h"
#include "dpworker.h"
#include "vpu_proto.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct mc_job { const uint8_t *base; float *out; }; /* mcworker.c's */
int mc_check(const uint8_t *base, uint64_t len, uint64_t out_bytes);
void mc_slice(void *arg, uint32_t slice, uint32_t nslices);

#define WINDOW_BYTES (64u << 20)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: mcsoft WINDOW_FILE [seconds]\n"); return 2; }
    const double life = argc > 2 ? atof(argv[2]) : 900.0;
    int fd = open(argv[1], O_RDWR | O_CREAT, 0600); /* an existing window is kept: a client may be mapped to it and waiting */
    if (fd < 0 || ftruncate(fd, WINDOW_BYTES)) { perror(argv[1]); return 1; }
    uint8_t *win = mmap(NULL, WINDOW_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (win == MAP_FAILED) { perror("mmap"); return 1; }
    volatile struct vpu_request *rq = (volatile struct vpu_request *)(win + VPU_OFF_REQ);
    volatile struct vpu_reply *rp = (volatile struct vpu_reply *)(win + VPU_OFF_REPLY);
    uint64_t last = __atomic_load_n((uint64_t *)&rq->seq, __ATOMIC_ACQUIRE); /* a request posted while nobody polled is not answered: its client repeats it */
    uint64_t served = 0, refused = 0, fills = 0, floats = 0, dp_requests = 0, dp_jobs = 0;
    const uint64_t end = now_ns() + (uint64_t)(life * 1e9);

    *(volatile uint64_t *)(win + VPU_OFF_READY) = VPU_MAGIC;
    printf("mcsoft: polling %s (%u MiB) for %.0f s\n", argv[1], WINDOW_BYTES >> 20, life);
    fflush(stdout);
    while (now_ns() < end) {
        const uint64_t seq = __atomic_load_n((uint64_t *)&rq->seq, __ATOMIC_ACQUIRE);
        if (seq == last) { usleep(20); continue; }
        const uint64_t t0 = now_ns();
        const uint32_t kernel = rq->kernel, threads = rq->threads;
        const uint64_t out_bytes = rq->in_off, out_off = rq->out_off, aux_off = rq->aux_off, aux_len = rq->aux_len;
        int32_t status = VPU_OK;
        uint64_t pull = 0, compute = 0, push = 0;

        if (kernel != VPU_K_MC_PERLIN && kernel != VPU_K_MC_DP) status = VPU_E_KERNEL;
        else if (!threads || !rq->n || (out_off & (VPU_BLOCK - 1)) || (aux_off & 63) || aux_off < VPU_OFF_DATA
                 || aux_off + aux_len > WINDOW_BYTES || out_off < VPU_OFF_DATA || out_off + out_bytes > WINDOW_BYTES
                 || (aux_off < out_off + out_bytes && out_off < aux_off + aux_len)) status = VPU_E_REQUEST;
        else {
            uint8_t *block = aligned_alloc(64, (aux_len + 63) & ~(uint64_t)63);
            float *out = aligned_alloc(64, ((out_bytes + 63) & ~(uint64_t)63) + 64);
            if (!block || !out) status = VPU_E_ALLOC;
            else if (kernel == VPU_K_MC_DP) {
                /* n is the scratch of all slices; one slice runs here, so one slice's worth is reserved after the check */
                const uint64_t scratch_all = rq->n;
                memcpy(block, win + aux_off, aux_len);
                memset(out, 0, out_bytes);
                pull = now_ns() - t0;
                const struct dpw_head *h = (const struct dpw_head *)block;
                if (aux_len < sizeof *h || dpw_check(block, aux_len, out_bytes, scratch_all, threads) || h->out_bytes > out_bytes) status = VPU_E_REQUEST;
                else {
                    uint8_t *scratch = aligned_alloc(64, ((uint64_t)h->slice_scratch + 63) & ~(uint64_t)63);
                    if (!scratch) status = VPU_E_ALLOC;
                    else {
                        struct dpw_ctx ctx = { block, (uint8_t *)out, scratch, h->slice_scratch };
                        const uint64_t c0 = now_ns();
                        dpw_slice(&ctx, 0, 1);
                        compute = now_ns() - c0;
                        const uint64_t p0 = now_ns();
                        memcpy(win + out_off, out, h->out_bytes);
                        push = now_ns() - p0;
                        dp_requests++;
                        dp_jobs += h->njobs;
                        floats += h->out_bytes / 4;
                    }
                    free(scratch);
                }
            }
            else {
                memcpy(block, win + aux_off, aux_len);
                memset(out, 0, out_bytes);
                pull = now_ns() - t0;
                if (mc_check(block, aux_len, out_bytes) || ((const struct mc_head *)block)->nfills != rq->n) status = VPU_E_REQUEST;
                else {
                    struct mc_job job = { block, out };
                    const uint64_t c0 = now_ns();
                    for (uint32_t s = 0; s < threads; s++) mc_slice(&job, s, threads);
                    compute = now_ns() - c0;
                    const uint64_t p0 = now_ns();
                    memcpy(win + out_off, out, out_bytes);
                    push = now_ns() - p0;
                    fills += rq->n;
                    floats += out_bytes / 4;
                }
            }
            free(block);
            free(out);
        }
        if (status == VPU_OK) served++; else refused++;
        rp->compute_ns = compute;
        rp->pull_ns = pull;
        rp->push_ns = push;
        rp->status = status;
        rp->threads = threads;
        rp->total_ns = now_ns() - t0;
        __atomic_store_n((uint64_t *)&rp->seq, seq, __ATOMIC_RELEASE);
        last = seq;
    }
    printf("mcsoft: served %llu requests (%llu fills, %llu floats; %llu density requests of %llu jobs), refused %llu\n", (unsigned long long)served,
           (unsigned long long)fills, (unsigned long long)floats, (unsigned long long)dp_requests, (unsigned long long)dp_jobs, (unsigned long long)refused);
    return 0;
}
