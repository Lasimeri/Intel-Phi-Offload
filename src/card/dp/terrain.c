/* terrain.c: aquifer kernel, then blocks kernel, one thread, one params block, one check. See terrain.h
 * and docs/fronts/terrain.md. Integer glue only; one source for the host (clang) and the card. */
#include "terrain.h"

static inline int aligned64(const void *p) { return p && !((uintptr_t)p & 63u); }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return off <= len && bytes <= len - off; }

int dp_terrain_check(const void *params, uint64_t len)
{
    const struct dp_terrain_params *t = (const struct dp_terrain_params *)params;
    if (!aligned64(params) || len < sizeof(*t) || (len & 63u) || len > 0xffffffffull) return -1;
    if (t->magic != DP_TERRAIN_MAGIC || t->version != DP_TERRAIN_VERSION || t->size != len) return -1;
    for (int i = 0; i < 8; i++) if (t->reserved[i]) return -1;
    if (t->height < 16 || t->height > DP_BLOCKS_MAX_HEIGHT || (t->height & 15u)) return -1;
    if ((t->off_aq & 63u) || (t->off_bl & 63u) || t->off_aq < sizeof(*t)) return -1;
    if (!span_ok(t->off_aq, t->aq_len, len) || !span_ok(t->off_bl, t->bl_len, len)) return -1;
    if (t->bl_len < sizeof(struct dp_blocks_params) || t->aq_len < sizeof(struct dp_aquifer_params)) return -1;
    /* the two sections do not overlap each other (the head is below both) */
    if (t->off_aq < t->off_bl ? (uint64_t)t->off_aq + t->aq_len > t->off_bl : (uint64_t)t->off_bl + t->bl_len > t->off_aq) return -1;
    const uint8_t *base = (const uint8_t *)params;
    if (dp_aquifer_check(base + t->off_aq, t->aq_len) != 0) return -1;
    if (dp_blocks_check(base + t->off_bl, t->bl_len) != 0) return -1;
    const struct dp_aquifer_params *a = (const struct dp_aquifer_params *)(base + t->off_aq);
    const struct dp_blocks_params *b = (const struct dp_blocks_params *)(base + t->off_bl);
    /* the cross conditions: one chunk column grid, the same height, the blocks kernel reading the aquifer's byte as it is */
    if (a->sx != 16 || a->sz != 16 || (uint32_t)a->sy != t->height || b->height != t->height) return -1;
    if (b->post_bit != 1 || b->nclasses < DP_TERRAIN_CLASSES) return -1;
    if (b->min_y != a->y0) return -1;
    return 0;
}

int dp_terrain_chunk(const void *params, const float *density, void *scratch, void *out)
{
    const struct dp_terrain_params *t = (const struct dp_terrain_params *)params;
    if (!aligned64(params) || !aligned64(density) || !aligned64(scratch) || !aligned64(out)) return -3;
    const uint8_t *base = (const uint8_t *)params;
    uint8_t *cls = (uint8_t *)scratch;
    dp_aquifer_chunk((const struct dp_aquifer_params *)(base + t->off_aq), density, cls);
    return dp_blocks_chunk((const struct dp_blocks_params *)(base + t->off_bl), cls, cls + 256u * (uint64_t)t->height, out);
}
