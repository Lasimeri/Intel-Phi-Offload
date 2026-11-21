/* glue.c: the gate's entries beside libdplink.so: a run over a prefix of a program (the first k + 1 nodes, node k the root) for the bisection, and the
 * kernel and check tables' sizes. Not part of the product. */
#include "link.h"

/* dp_run over nodes 0..k of a program, the root register of node k (any domain) copied out (npad of ITS domain floats). Returns 0 or a DP_E_* code; *nout = floats copied.
 * The block is not checked here (the root of a prefix is not in domain 0); the caller checked the whole program first. */
int dpl_prefix(void *blk, uint64_t len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len, uint32_t k, float *out, uint32_t *nout,
    uint32_t out_cap)
{
    struct dp_head *h = (struct dp_head *)blk;
    const uint32_t nn = h->nnodes, root = h->root;
    if (k >= nn) return DP_E_ARG;
    h->nnodes = k + 1;
    h->root = k;
    float *rr = 0;
    struct dp_run_stats st;
    struct dp_vol v = *vol;
    int rc = dp_vol_fill(&v) ? DP_E_VOL : dp_run(blk, len, &v, dp_link_kernels, (float *)arena, arena_len / 4u, (float *const *)host_regs, h->nhost, 0, &rr, &st);
    h->nnodes = nn;
    h->root = root;
    if (rc) return rc;
    const struct dp_node *nd = (const struct dp_node *)((const uint8_t *)blk + h->nodes_off);
    const struct dp_dom *dm = (const struct dp_dom *)((const uint8_t *)blk + h->doms_off);
    struct dp_vol vols[DP_MAX_DOMS];
    vols[0] = v;
    for (uint32_t d = 1; d < h->ndoms; d++)
        if (dp_vol_derive(dm[d].kind, dm[d].a, dm[d].b, dm[d].c, &vols[dm[d].parent], &vols[d])) return DP_E_VOL;
    const uint32_t cnt = vols[nd[k].dom].npad;
    if (cnt > out_cap) return DP_E_ARG;
    for (uint32_t i = 0; i < cnt; i++) out[i] = rr[i];
    *nout = cnt;
    return 0;
}
