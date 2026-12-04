/* pvc.c: see pvc.h. The sequence is the reference driver's (host/crates/phi-vpu/src/window.rs):
 * the request's fields first, its sequence number last, then a spin on the reply's echo. */
#define _GNU_SOURCE
#include "pvc.h"
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static inline void pvc_wait_backoff(unsigned spins)
{
    if (spins < 64u) {
        __builtin_ia32_pause();
    } else if (spins < 128u) {
        sched_yield();
    } else {
        struct timespec ts = { 0, 150000 }; /* 150 us: <0.5% host CPU while waiting on KNC PCIe/compute */
        nanosleep(&ts, NULL);
    }
}

double pvc_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int pvc_open_at(struct pvc *w, const char *path, uint64_t ctrl_off)
{
    struct stat st;
    void *p;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || (uint64_t)st.st_size <= VPU_OFF_DATA || ctrl_off + 16384u > VPU_OFF_DATA) { close(fd); return -1; }
    p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    w->base = p;
    w->ctrl = (volatile uint8_t *)p + ctrl_off;
    w->len = (size_t)st.st_size;
    return 0;
}

int pvc_open(struct pvc *w, const char *path)
{
    return pvc_open_at(w, path, 0u);
}

int pvc_ready(const struct pvc *w, double timeout_s)
{
    double end = pvc_now() + timeout_s;
    do {
        if (*(volatile uint64_t *)(w->ctrl + VPU_OFF_READY) == VPU_MAGIC) return 0;
        usleep(1000);
    } while (pvc_now() < end);
    return -1;
}

int pvc_lock(struct pvc *w, double timeout_s)
{
    uint32_t *lock = (uint32_t *)(w->ctrl + VPU_OFF_LOCK);
    const uint32_t me = (uint32_t)getpid();
    double end = pvc_now() + timeout_s;
    unsigned spins = 0;

    for (;;) {
        uint32_t seen = 0;
        if (__atomic_compare_exchange_n(lock, &seen, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        /* 1 is the plain mark of the other clients; anything above is a pid one of ours wrote */
        if (seen > 1 && (++spins & 1023) == 0 && kill((pid_t)seen, 0) == -1 && errno == ESRCH
            && __atomic_compare_exchange_n(lock, &seen, me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        if (pvc_now() > end) return -1;
        usleep(50);
    }
}

void pvc_unlock(struct pvc *w)
{
    __atomic_store_n((uint32_t *)(w->ctrl + VPU_OFF_LOCK), 0, __ATOMIC_RELEASE);
}

int pvc_exchange(struct pvc *w, struct vpu_request req, struct vpu_reply *rep, double timeout_s, double *wall_s)
{
    volatile struct vpu_request *rq = (volatile struct vpu_request *)(w->ctrl + VPU_OFF_REQ);
    volatile struct vpu_reply *rp = (volatile struct vpu_reply *)(w->ctrl + VPU_OFF_REPLY);
    double t0, end = pvc_now() + timeout_s;
    uint64_t seq = rq->seq + 1;

    rq->kernel = req.kernel;
    rq->threads = req.threads;
    rq->n = req.n;
    rq->in_off = req.in_off;
    rq->out_off = req.out_off;
    rq->aux_off = req.aux_off;
    rq->aux_len = req.aux_len;
    t0 = pvc_now();
    __atomic_store_n((uint64_t *)&rq->seq, seq, __ATOMIC_RELEASE); /* the doorbell */
    unsigned spins = 0;
    for (;;) {
        if (__atomic_load_n((uint64_t *)&rp->seq, __ATOMIC_ACQUIRE) == seq) {
            if (wall_s) *wall_s = pvc_now() - t0;
            memcpy(rep, (const void *)rp, sizeof *rep);
            return 0;
        }
        if ((spins & 63u) == 0u && pvc_now() > end) return -1;
        pvc_wait_backoff(spins++);
    }
}

int pvc_submit(struct pvc *w, struct vpu_request req, struct vpu_reply *rep, double timeout_s, double *wall_s)
{
    int rc;
    if (pvc_lock(w, timeout_s)) return -1;
    rc = pvc_exchange(w, req, rep, timeout_s, wall_s);
    pvc_unlock(w);
    return rc;
}

uint64_t pvc_ring_submit(struct pvc *w, uint32_t slot, struct vpu_request req)
{
    if (slot >= VPU_MC_RING_SLOTS) return 0;
    volatile struct vpu_request *rq =
        (volatile struct vpu_request *)(w->ctrl + VPU_OFF_MC_RING_REQ + (size_t)slot * VPU_MC_RING_STRIDE);
    uint64_t seq = rq->seq + 1;
    rq->kernel = req.kernel;
    rq->threads = req.threads;
    rq->n = req.n;
    rq->in_off = req.in_off;
    rq->out_off = req.out_off;
    rq->aux_off = req.aux_off;
    rq->aux_len = req.aux_len;
    __atomic_store_n((uint64_t *)&rq->seq, seq, __ATOMIC_RELEASE);
    return seq;
}

int pvc_ring_poll(struct pvc *w, uint32_t slot, uint64_t seq, struct vpu_reply *rep)
{
    if (slot >= VPU_MC_RING_SLOTS) return -1;
    volatile struct vpu_reply *rp =
        (volatile struct vpu_reply *)(w->ctrl + VPU_OFF_MC_RING_REP + (size_t)slot * VPU_MC_RING_STRIDE);
    if (__atomic_load_n((uint64_t *)&rp->seq, __ATOMIC_ACQUIRE) != seq) return 0;
    if (rep) memcpy(rep, (const void *)rp, sizeof *rep);
    return 1;
}

int pvc_ring_wait(struct pvc *w, uint32_t slot, uint64_t seq, struct vpu_reply *rep, double timeout_s, double *wall_s)
{
    if (slot >= VPU_MC_RING_SLOTS) return -1;
    volatile struct vpu_reply *rp =
        (volatile struct vpu_reply *)(w->ctrl + VPU_OFF_MC_RING_REP + (size_t)slot * VPU_MC_RING_STRIDE);
    double t0 = pvc_now(), end = t0 + timeout_s;
    unsigned spins = 0;
    for (;;) {
        if (__atomic_load_n((uint64_t *)&rp->seq, __ATOMIC_ACQUIRE) == seq) {
            if (wall_s) *wall_s = pvc_now() - t0;
            if (rep) memcpy(rep, (const void *)rp, sizeof *rep);
            return 0;
        }
        if ((spins & 63u) == 0u && pvc_now() > end) return -1;
        pvc_wait_backoff(spins++);
    }
}

void pvc_read_pmu(const struct pvc *w, void *out64)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(out64, (const void *)(w->ctrl + VPU_OFF_MC_PMU), 64);
}
