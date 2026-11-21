/* replay_blocks_glue.c: a thin layer between replay_blocks.c (built by the card's scalar compiler, which must not see kncv.h's vector types) and
 * the blocks kernel (src/card/dp/blocks.c, built by the vector compiler). This file is built WITH the kernel (the vector compiler on the card,
 * clang on the host); it holds no logic of its own: every function forwards, and the static assertions pin the layout the scalar side relies on. */
#include <stddef.h>
#include "blocks.h"

_Static_assert(sizeof(struct dp_blocks_sec) == 32, "section record");
_Static_assert(offsetof(struct dp_blocks_sec, kind) == 0 && offsetof(struct dp_blocks_sec, bits) == 4 && offsetof(struct dp_blocks_sec, npal) == 8 &&
    offsetof(struct dp_blocks_sec, nlongs) == 12 && offsetof(struct dp_blocks_sec, counts) == 16 && offsetof(struct dp_blocks_sec, npost) == 24, "section fields");
_Static_assert(DP_BLOCKS_PAL_STRIDE == 256u && DP_BLOCKS_LONGS_STRIDE == 512u && DP_BLOCKS_POST_STRIDE == 4096u && DP_BLOCKS_HM_STRIDE == 64u, "strides");

int rp_blocks_check(const void *p, uint64_t len) { return dp_blocks_check(p, len); }
int rp_blocks_chunk(const void *p, const uint8_t *cls, void *scratch, void *out) { return dp_blocks_chunk((const struct dp_blocks_params *)p, cls, scratch, out); }
int rp_blocks_chunk_ref(const void *p, const uint8_t *cls, void *scratch, void *out) { return dp_blocks_chunk_ref((const struct dp_blocks_params *)p, cls, scratch, out); }
uint32_t rp_blocks_scratch_bytes(void) { return DP_BLOCKS_SCRATCH; }
uint64_t rp_blocks_out_bytes(uint32_t nsec) { return dp_blocks_out_bytes(nsec); }
uint64_t rp_blocks_pal_off(uint32_t nsec) { return dp_blocks_pal_off(nsec); }
uint64_t rp_blocks_longs_off(uint32_t nsec) { return dp_blocks_longs_off(nsec); }
uint64_t rp_blocks_post_off(uint32_t nsec) { return dp_blocks_post_off(nsec); }
uint64_t rp_blocks_hm_off(uint32_t nsec) { return dp_blocks_hm_off(nsec); }
