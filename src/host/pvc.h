/* pvc.h: the mod's host client of the card worker's matrix service (the 120-thread pool).
 * The layout is the wrapper's own card/vpu/vpu_proto.h; nothing here restates an offset. */
#ifndef PVC_H
#define PVC_H
#include <stddef.h>
#include <stdint.h>
#include "vpu_proto.h"

struct pvc {
    volatile uint8_t *base; /* /dev/shm/phi-hostmem, shared with the card */
    size_t len;
};

int pvc_open(struct pvc *w, const char *path);              /* 0, or -1 with errno */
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
static inline uint64_t pvc_round(uint64_t v) { return (v + VPU_BLOCK - 1) & ~(uint64_t)(VPU_BLOCK - 1); }
double pvc_now(void);
#endif
