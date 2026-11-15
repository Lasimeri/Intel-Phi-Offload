/* pvc_api.c: the flat face of pvc for a caller that cannot share C structs by header
 * (the mod's Java side, through the Foreign Function and Memory API). Built into libpvc.so. */
#include "pvc.h"
#include <stdlib.h>
#include <sys/mman.h>

void *pvc_api_open(const char *path, double ready_timeout_s)
{
    struct pvc *w = malloc(sizeof *w);
    if (!w) return NULL;
    if (pvc_open(w, path)) { free(w); return NULL; }
    if (pvc_ready(w, ready_timeout_s)) { munmap((void *)w->base, w->len); free(w); return NULL; }
    return w;
}

uint8_t *pvc_api_base(void *h) { return (uint8_t *)((struct pvc *)h)->base; }
uint64_t pvc_api_len(void *h) { return ((struct pvc *)h)->len; }

/* The window's lock around staging, a request and reading its answer: see pvc.h. */
int pvc_api_lock(void *h, double timeout_s) { return pvc_lock(h, timeout_s); }
void pvc_api_unlock(void *h) { pvc_unlock(h); }

/* 0 with *rep filled, or -1 when no reply came within timeout_s. Takes and frees the lock itself. */
int pvc_api_call(void *h, uint32_t kernel, uint32_t threads, uint64_t n, uint64_t in_off, uint64_t out_off,
                 uint64_t aux_off, uint64_t aux_len, double timeout_s, struct vpu_reply *rep)
{
    struct vpu_request req = { 0, kernel, threads, n, in_off, out_off, aux_off, aux_len };
    return pvc_submit(h, req, rep, timeout_s, NULL);
}

/* The same for a caller that holds the lock. */
int pvc_api_call_locked(void *h, uint32_t kernel, uint32_t threads, uint64_t n, uint64_t in_off, uint64_t out_off,
                        uint64_t aux_off, uint64_t aux_len, double timeout_s, struct vpu_reply *rep)
{
    struct vpu_request req = { 0, kernel, threads, n, in_off, out_off, aux_off, aux_len };
    return pvc_exchange(h, req, rep, timeout_s, NULL);
}

void pvc_api_close(void *h)
{
    struct pvc *w = h;
    munmap((void *)w->base, w->len);
    free(w);
}
