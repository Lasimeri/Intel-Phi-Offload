/* perlin_replay: the kernel alone on the card, against what the game computed (out/harness/PerlinRef).
 *   perlin_replay REQUEST EXPECT [ROUNDS]     every valid float compared bit for bit; one thread. */
#include "mcperlin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *slurp(const char *path, size_t align, size_t *len)
{
    FILE *f = fopen(path, "rb");
    void *p = NULL;
    long n;
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
    if (n <= 0 || posix_memalign(&p, align, ((size_t)n + 4095) & ~(size_t)4095)) { fprintf(stderr, "%s: empty or no memory\n", path); exit(2); }
    if (fread(p, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "%s: short read\n", path); exit(2); }
    fclose(f);
    *len = (size_t)n;
    return p;
}

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

static unsigned long compare(const uint8_t *base, const struct mc_head *h, const uint32_t *got, const uint32_t *want, int say)
{
    const struct mc_fill *f = (const struct mc_fill *)(base + h->fills_off);
    unsigned long wrong = 0;
    for (uint32_t i = 0; i < h->nfills; i++) {
        unsigned long w = 0;
        for (uint32_t col = 0; col < f[i].sx * f[i].sz; col++)
            for (uint32_t y = 0; y < f[i].sy; y++) {
                size_t at = f[i].out_index + (size_t)col * f[i].syp + y;
                if (got[at] != want[at]) {
                    if (say && !w) printf("  fill %u first difference at column %u y %u: card %08x game %08x\n", i, col, y, got[at], want[at]);
                    w++;
                }
            }
        if (say) printf("fill %u: %u x %u x %u, %u points, wrong %lu\n", i, f[i].sx, f[i].sy, f[i].sz, f[i].sx * f[i].sy * f[i].sz, w);
        wrong += w;
    }
    return wrong;
}

int main(int argc, char **argv)
{
    size_t rlen, elen;
    int rounds = argc > 3 ? atoi(argv[3]) : 3;
    if (argc < 3) { fprintf(stderr, "usage: perlin_replay REQUEST EXPECT [ROUNDS]\n"); return 2; }
    uint8_t *base = slurp(argv[1], 4096, &rlen);
    uint32_t *want = slurp(argv[2], 4096, &elen);
    const struct mc_head *h = (const struct mc_head *)base;
    if (h->magic != MC_MAGIC || h->version != MC_VERSION || h->total_bytes != rlen || (size_t)h->out_floats * 4 != elen) {
        fprintf(stderr, "perlin_replay: not a matching pair (magic %08x version %u, request %zu of %u bytes, expect %zu of %zu bytes)\n",
                h->magic, h->version, rlen, h->total_bytes, elen, (size_t)h->out_floats * 4);
        return 2;
    }
    const struct mc_fill *f = (const struct mc_fill *)(base + h->fills_off);
    float *out = NULL;
    unsigned long points = 0, wrong, control;
    double best = 1e300;
    if (posix_memalign((void **)&out, 4096, (elen + 4095) & ~(size_t)4095)) return 2;
    for (uint32_t i = 0; i < h->nfills; i++) points += (unsigned long)f[i].sx * f[i].sy * f[i].sz;
    for (int r = 0; r < rounds; r++) {
        memset(out, 0xa5, elen);
        double t0 = now_us();
        for (uint32_t i = 0; i < h->nfills; i++) mc_perlin_fill(base, &f[i], out);
        double dt = now_us() - t0;
        if (dt < best) best = dt;
    }
    wrong = compare(base, h, (const uint32_t *)out, want, 1);
    /* the comparator's control: one expected float flipped must be exactly one more difference */
    want[f[0].out_index] ^= 1;
    control = compare(base, h, (const uint32_t *)out, want, 0);
    printf("perlin_replay: %u fills, %lu points, wrong %lu, control %lu (want %lu); best of %d: %.1f us, %.2f ns a point, one thread\n",
           h->nfills, points, wrong, control, wrong + 1, rounds, best, best * 1e3 / (double)points);
    puts(wrong == 0 && control == 1 ? "PASS" : "FAIL");
    return !(wrong == 0 && control == 1);
}
