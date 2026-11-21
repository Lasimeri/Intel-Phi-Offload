/* replay_blocks: the blocks kernel (src/card/dp/blocks.c, through replay_blocks_glue.c) over the game's own answers (cases.bin from DumpBlocks.java).
 *   replay_blocks CASES.BIN
 * Kernels: 1 dp_blocks_chunk (the vector kernel), 2 dp_blocks_chunk_ref (the scalar reference on the same input), 3 dp_blocks_check on a corrupted
 * params block (status -1 expected; the case with the intact block expects 0), and the class-byte error path inside kernel 1 (status -2).
 * Input 0 is the class byte of every block (y + (x + z * 16) * height). The expected output of kernels 1 and 2 is the output block as the game's own chunk
 * (a ProtoChunk filled by doFill's loop) implies it, in the kernel's layout; only the bytes that carry data are compared (outcmp 3, the same
 * regions as the gate: header words, per section the record, the palette entries, the packed longs, the post-processing positions, and the
 * heightmap longs). Float-free (replay.h); the glue is the only file that sees the vector header. */
#include "../replay.h"

int rp_blocks_check(const void *p, uint64_t len);
int rp_blocks_chunk(const void *p, const uint8_t *cls, void *scratch, void *out);
int rp_blocks_chunk_ref(const void *p, const uint8_t *cls, void *scratch, void *out);
uint32_t rp_blocks_scratch_bytes(void);
uint64_t rp_blocks_out_bytes(uint32_t nsec);
uint64_t rp_blocks_pal_off(uint32_t nsec);
uint64_t rp_blocks_longs_off(uint32_t nsec);
uint64_t rp_blocks_post_off(uint32_t nsec);
uint64_t rp_blocks_hm_off(uint32_t nsec);

static const struct rp_kernel KERNELS[] = { { "-", "-" }, { "chunk (vector)", "bytes" }, { "chunk_ref (scalar)", "bytes" }, { "check, corrupted params", "calls" } };

static int check(uint32_t k, const void *params, uint64_t len)
{
    (void)k; (void)params; (void)len;
    return 0; /* the engine's accept test does not apply: kernel 3 IS the check test, and kernels 1 and 2 run it themselves below */
}

static int exec(const struct rp_run *r)
{
    const struct rp_chead *h = r->c->h;
    int st;
    void *scratch = NULL;
    if (h->kernel == 3) return rp_blocks_check(r->params, h->params_len) == 0 ? 0 : -1;
    if (rp_blocks_check(r->params, h->params_len) != 0) return -1; /* kernels 1 and 2 only run on a block the check accepts */
    if (posix_memalign(&scratch, 64, rp_blocks_scratch_bytes())) { fprintf(stderr, "replay: out of memory\n"); exit(2); }
    memset(scratch, 0, rp_blocks_scratch_bytes());
    st = h->kernel == 1 ? rp_blocks_chunk(r->params, (const uint8_t *)r->in[0], scratch, r->out[0])
                        : rp_blocks_chunk_ref(r->params, (const uint8_t *)r->in[0], scratch, r->out[0]);
    free(scratch);
    return st;
}

/* bytes of a field that differ between got and want, both from the same offset */
static uint64_t bytes_diff(const uint8_t *got, const uint8_t *want, uint64_t off, uint64_t n, uint64_t *units)
{
    uint64_t d = 0;
    for (uint64_t i = 0; i < n; i++) d += got[off + i] != want[off + i];
    *units += n;
    return d;
}

static uint64_t special(uint32_t kernel, const uint8_t *got, const uint8_t *want, uint32_t len, uint64_t *units)
{
    uint64_t d = 0;
    uint32_t nsec = rp_ld32(want + 4);
    (void)kernel;
    if (nsec < 1 || nsec > 64 || rp_blocks_out_bytes(nsec) != len) { *units += 1; return 1; }
    uint64_t pal = rp_blocks_pal_off(nsec), lon = rp_blocks_longs_off(nsec), post = rp_blocks_post_off(nsec), hm = rp_blocks_hm_off(nsec);
    d += bytes_diff(got, want, 0, 16, units);
    uint32_t hml = rp_ld32(want + 12);
    for (uint32_t s = 0; s < nsec; s++) {
        uint64_t rec = 64u + 32u * s;
        uint32_t npal = rp_ld32(want + rec + 8), nlongs = rp_ld32(want + rec + 12), npost = rp_ld32(want + rec + 24);
        d += bytes_diff(got, want, rec, 28, units); /* kind, bits, npal, nlongs, the four counters, npost; the pad word is not data */
        if (npal > 256 || nlongs > 512 || npost > 4096) { d++; continue; }
        d += bytes_diff(got, want, pal + 256u * s, npal, units);
        d += bytes_diff(got, want, lon + 4096u * s, 8u * nlongs, units);
        d += bytes_diff(got, want, post + 8192u * s, 2u * npost, units);
    }
    if (hml > 64) return d + 1;
    for (uint32_t m = 0; m < 2; m++) d += bytes_diff(got, want, hm + 512u * m, 8u * hml, units);
    return d;
}

static const struct rp_family FAMILY = { "blocks", 5, 3, KERNELS, check, exec, NULL, special };


int main(int argc, char **argv) { return rp_main(argc, argv, &FAMILY); }
