/* asan_test.c: the kernel under AddressSanitizer and UBSan with output and scratch buffers of exactly the documented
 * sizes (dp_blocks_out_bytes, DP_BLOCKS_SCRATCH), random class mixes (1 to 254 classes, every height), vector
 * against scalar reference compared byte for byte on the used output. Prints the count compared and different. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "blocks.h"

static uint64_t rs = 88172645463325252ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 11); }

static int same(const uint8_t *a, const uint8_t *b, uint32_t nsec)
#define FAIL(w) do { fprintf(stderr, "differs at %s s=%u\n", w, s); return 0; } while (0)
{
    uint32_t s = 0;
    if (memcmp(a, b, 16)) FAIL("header");
    for (s = 0; s < nsec; s++) {
        const struct dp_blocks_sec *ra = (const struct dp_blocks_sec *)(a + 64) + s, *rb = (const struct dp_blocks_sec *)(b + 64) + s;
        if (memcmp(ra, rb, sizeof *ra)) FAIL("rec");
        if (memcmp(a + dp_blocks_pal_off(nsec) + 256u * s, b + dp_blocks_pal_off(nsec) + 256u * s, 256)) FAIL("pal");
        if (memcmp(a + dp_blocks_longs_off(nsec) + 4096u * s, b + dp_blocks_longs_off(nsec) + 4096u * s, 8u * ra->nlongs)) FAIL("longs");
        if (memcmp(a + dp_blocks_post_off(nsec) + 8192u * s, b + dp_blocks_post_off(nsec) + 8192u * s, 2u * ra->npost)) FAIL("post");
    }
    const uint32_t hl = ((const uint32_t *)a)[3];
    return !memcmp(a + dp_blocks_hm_off(nsec), b + dp_blocks_hm_off(nsec), 8u * hl) && !memcmp(a + dp_blocks_hm_off(nsec) + 512, b + dp_blocks_hm_off(nsec) + 512, 8u * hl);
}

int main(void)
{
    static const uint32_t heights[] = { 16, 64, 128, 256, 384, 1024 };
    long compared = 0, different = 0, errors = 0;
    for (int it = 0; it < 600; it++) {
        const uint32_t h = heights[rnd() % 6], nsec = h / 16;
        struct dp_blocks_params *p = aligned_alloc(64, sizeof *p);
        memset(p, 0, sizeof *p);
        p->magic = DP_BLOCKS_MAGIC; p->version = DP_BLOCKS_VERSION;
        const uint32_t kk[] = { 1, 2, 3, 4, 5, 16, 17, 40, 254 };
        p->nclasses = kk[rnd() % 9]; p->height = h; p->min_y = -64; p->schedule_fluid = rnd() & 1;
        for (uint32_t c = 0; c < p->nclasses; c++) p->flags[c] = (uint8_t)(rnd() & DP_BF_USED);
        p->init_class = (rnd() % 4) ? rnd() % p->nclasses : DP_BLOCKS_FOREIGN;
        p->init_flags = p->init_class < p->nclasses ? p->flags[p->init_class] : (rnd() & DP_BF_USED);
        if (dp_blocks_check(p, sizeof *p)) { errors++; free(p); continue; }
        const uint64_t nb = (uint64_t)h * 256;
        uint8_t *cls = aligned_alloc(64, nb);
        const uint32_t mode = rnd() % 4;
        for (uint64_t i = 0; i < nb; i++) cls[i] = (uint8_t)(mode == 0 ? rnd() % p->nclasses : mode == 1 ? (i / 16 + (rnd() % 50 == 0)) % p->nclasses : mode == 2 ? 0 : (rnd() % 9 ? 0 : rnd() % p->nclasses));
        uint64_t ob = (dp_blocks_out_bytes(nsec) + 63) & ~(uint64_t)63;
        uint8_t *o1 = aligned_alloc(64, ob), *o2 = aligned_alloc(64, ob);
        void *s1 = aligned_alloc(64, DP_BLOCKS_SCRATCH);
        memset(o1, 0xa5, ob); memset(o2, 0x5a, ob);
        const int r1 = dp_blocks_chunk(p, cls, s1, o1), r2 = dp_blocks_chunk_ref(p, cls, s1, o2);
        compared++;
        if (r1 || r2 || !same(o1, o2, nsec)) { different++; fprintf(stderr, "case %d: r1 %d r2 %d\n", it, r1, r2); }
        free(p); free(cls); free(o1); free(o2); free(s1);
    }
    printf("asan_test: %ld chunks compared, %ld different, %ld params refused by the check (must be 0, 0)\n", compared, different, errors);
    return different || errors;
}
