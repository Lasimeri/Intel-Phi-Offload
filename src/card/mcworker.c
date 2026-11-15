/* mcworker.c: the worker's side of the Perlin volume-fill kind (K_MC_PERLIN): a check of the request
 * block before any thread follows its offsets, and the function the pool runs, one slice a thread,
 * fill i on slice i mod nslices. Integer code only; freestanding. See mcperlin.h. */
#include "mcperlin.h"

struct mc_job {
    const uint8_t *base; /* the request block, pulled from the window */
    float *out;          /* the output buffer */
};

/* 0 when every offset and size of the block stays inside len bytes and out_bytes of output, else -1. */
int mc_check(const uint8_t *base, uint64_t len, uint64_t out_bytes)
{
    const struct mc_head *h = (const struct mc_head *)base;
    if (len < sizeof *h || h->magic != MC_MAGIC || h->version != MC_VERSION) return -1;
    if (h->total_bytes > len || (uint64_t)h->out_floats * 4 > out_bytes) return -1;
    if ((h->fills_off & 63) || (uint64_t)h->fills_off + (uint64_t)h->nfills * sizeof(struct mc_fill) > h->total_bytes) return -1;
    const struct mc_fill *f = (const struct mc_fill *)(base + h->fills_off);
    for (uint32_t i = 0; i < h->nfills; i++) {
        const uint64_t total = h->total_bytes, sx = f[i].sx, sy = f[i].sy, sz = f[i].sz, syp = f[i].syp;
        if (!sx || !sy || !sz || syp != ((sy + 15) & ~(uint64_t)15)) return -1;
        if (sx > 65536 || sz > 65536 || syp > 65536) return -1;
        if ((f[i].noise_off | f[i].xtab_off | f[i].ytab_off | f[i].ztab_off) & 63) return -1;
        if ((uint64_t)f[i].noise_off + 1024 > total || (uint64_t)f[i].xtab_off + 16 * sx > total) return -1;
        if ((uint64_t)f[i].ztab_off + 12 * sz > total || (uint64_t)f[i].ytab_off + 12 * syp > total) return -1;
        if ((f[i].out_index & 15) || (uint64_t)f[i].out_index + sx * sz * syp > h->out_floats) return -1;
    }
    return 0;
}

/* vpu_pool_map's function: (arg, slice, nslices). */
void mc_slice(void *arg, uint32_t slice, uint32_t nslices)
{
    const struct mc_job *j = arg;
    const struct mc_head *h = (const struct mc_head *)j->base;
    const struct mc_fill *f = (const struct mc_fill *)(j->base + h->fills_off);
    for (uint32_t i = slice; i < h->nfills; i += nslices) mc_perlin_fill(j->base, &f[i], j->out);
}
