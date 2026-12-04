/* pvc.h: the mod's host client of the card worker's matrix service (the 120-thread pool).
 * The layout is the wrapper's own card/vpu/vpu_proto.h; nothing here restates an offset. */
#ifndef PVC_H
#define PVC_H
#include <stddef.h>
#include <stdint.h>
#include "vpu_proto.h"

struct pvc {
    volatile uint8_t *base; /* /dev/shm/phi-hostmem, shared with the card */
    volatile uint8_t *ctrl; /* control area (base + 0 for MC worker, base + VPU_GFX_CTRL_OFF for GFX worker) */
    size_t len;
};

int pvc_open(struct pvc *w, const char *path);              /* 0, or -1 with errno */
int pvc_open_at(struct pvc *w, const char *path, uint64_t ctrl_off); /* disjoint control page (e.g. VPU_GFX_CTRL_OFF) */
int pvc_ready(const struct pvc *w, double timeout_s);       /* 0 when the worker polls */
/* The doorbell lock. A caller that stages data in the window takes it BEFORE staging and frees it
 * after reading the answer, so two processes never share the data area. The word holds the
 * owner's pid (any value but 0 means taken, which is all other clients look at); an owner that
 * no longer exists is detected and the lock taken over. 0, or -1 on a timeout. */
int pvc_lock(struct pvc *w, double timeout_s);
void pvc_unlock(struct pvc *w);
/* One request and its reply; the caller holds the lock. 0, or -1 on a timeout. */
int pvc_exchange(struct pvc *w, struct vpu_request req, struct vpu_reply *rep, double timeout_s, double *wall_s);
/* pvc_lock, pvc_exchange, pvc_unlock: for a request whose data nobody else can touch. */
int pvc_submit(struct pvc *w, struct vpu_request req, struct vpu_reply *rep, double timeout_s, double *wall_s);
/* 4-slot async pipelined ring (slots 0..3): each slot owns its own doorbell and disjoint window
 * slice, letting host staging and output unpacking overlap with KNC compute with zero global lock. */
uint64_t pvc_ring_submit(struct pvc *w, uint32_t slot, struct vpu_request req);
int pvc_ring_poll(struct pvc *w, uint32_t slot, uint64_t seq, struct vpu_reply *rep);
int pvc_ring_wait(struct pvc *w, uint32_t slot, uint64_t seq, struct vpu_reply *rep, double timeout_s, double *wall_s);
/* Read the live 64-byte struct mc_pmu_stats snapshot at VPU_OFF_MC_PMU (512). */
void pvc_read_pmu(const struct pvc *w, void *out64);
static inline uint64_t pvc_round(uint64_t v) { return (v + VPU_BLOCK - 1) & ~(uint64_t)(VPU_BLOCK - 1); }
double pvc_now(void);
#endif
