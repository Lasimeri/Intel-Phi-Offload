/* replay_density: whole density programs through dp_density (src/card/dp/link.c) against the game's
 * own answers, from the file DumpDensity.java wrote. It runs where no JVM does: on the card. Integer
 * code only in this file: answers are read, held and compared as bit patterns, times are integer
 * nanoseconds; no float appears, because on the card a scalar float travels through the x87 stack.
 * Two NaNs with different payloads count as equal and are counted apart (Java defines no payload).
 * Control: one bit of one expected answer is flipped and the judge must report exactly that lane.
 *   replay_density FILE */
#include "link.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int nan4(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x007fffffu); }

static void *al(uint64_t bytes)
{
    void *p = NULL;
    uint64_t m = (bytes + 63) & ~(uint64_t)63;
    if (posix_memalign(&p, 64, m ? m : 64)) { fprintf(stderr, "replay_density: out of memory (%llu bytes)\n", (unsigned long long)m); exit(2); }
    memset(p, 0, m ? m : 64);
    return p;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* lanes whose bits differ and are not both NaN; *nan_only counts both-NaN lanes with different bits */
static long judge(const uint32_t *got, const uint32_t *want, uint32_t n, long *nan_only)
{
    long bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (got[i] == want[i]) continue;
        if (nan4(got[i]) && nan4(want[i])) (*nan_only)++;
        else bad++;
    }
    return bad;
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!f) { fprintf(stderr, "usage: replay_density FILE (from DumpDensity)\n"); return 2; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = al((uint64_t)size);
    if (size < 64 || fread(d, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "replay_density: cannot read the file\n"); return 2; }
    fclose(f);
    const uint32_t *head = (const uint32_t *)d;
    if (head[0] != 0x44435044u || head[1] != 1) { fprintf(stderr, "replay_density: not a DPCD version 1 file\n"); return 2; }
    uint32_t nprog = head[2];
    long at = 64, total = 0, total_bad = 0, total_nan = 0, total_rc = 0, total_cases = 0, control = -1;
    printf("%-34s %5s %5s %10s %9s %8s %6s %12s\n", "program", "nodes", "cases", "compared", "different", "nan-only", "errors", "us a chunk");
    for (uint32_t p = 0; p < nprog; p++) {
        if (at + 128 > size) { fprintf(stderr, "replay_density: file ends inside program %u\n", p); return 2; }
        const char *name = (const char *)(d + at);
        uint64_t plen;
        uint32_t ncases, nnodes;
        memcpy(&plen, d + at + 96, 8);
        memcpy(&ncases, d + at + 104, 4);
        memcpy(&nnodes, d + at + 108, 4);
        at += 128;
        const uint8_t *prog = d + at;
        at += (long)((plen + 63) & ~(uint64_t)63);
        long cmp = 0, bad = 0, nan = 0, rcbad = 0;
        uint64_t chunk_ns = 0, chunk_runs = 0;
        for (uint32_t c = 0; c < ncases; c++) {
            if (at + 64 > size) { fprintf(stderr, "replay_density: file ends inside %s\n", name); return 2; }
            struct dp_vol vol;
            memcpy(&vol, d + at, 64);
            at += 64;
            uint32_t *want = (uint32_t *)(d + at);
            at += 4l * vol.npad;
            if (at > size) { fprintf(stderr, "replay_density: file ends inside %s\n", name); return 2; }
            int64_t ab = dp_density_arena_bytes(prog, plen, &vol);
            if (ab < 0) { rcbad++; continue; }
            void *arena = al((uint64_t)ab);
            uint32_t *out = al(4ull * vol.npad);
            uint64_t t0 = now_ns();
            int rc = dp_density(prog, plen, &vol, NULL, arena, (uint64_t)ab, (float *)out);
            uint64_t t1 = now_ns();
            if (rc != 0) { rcbad++; free(arena); free(out); continue; }
            if (vol.sx == 16 && vol.sz == 16 && vol.stepx == 1) { chunk_ns += t1 - t0; chunk_runs++; }
            cmp += vol.n;
            bad += judge(out, want, vol.n, &nan);
            if (control < 0) { /* the judge's own control, once */
                long ignore = 0;
                want[vol.n / 2] ^= 1;
                control = judge(out, want, vol.n, &ignore) - judge(out, out, vol.n, &ignore);
                long before = bad;
                want[vol.n / 2] ^= 1;
                (void)before;
            }
            free(arena);
            free(out);
        }
        printf("%-34.95s %5u %5u %10ld %9ld %8ld %6ld %12llu\n", name, nnodes, ncases, cmp, bad, nan, rcbad,
               chunk_runs ? (unsigned long long)(chunk_ns / chunk_runs / 1000) : 0ull);
        total += cmp; total_bad += bad; total_nan += nan; total_rc += rcbad; total_cases += ncases;
    }
    printf("TOTAL programs %u, cases %ld, compared %ld, different %ld, NaN payload only %ld, runs refused or failed %ld\n", nprog, total_cases, total, total_bad,
           total_nan, total_rc);
    printf("control: one flipped bit in one expected answer was reported as %ld different (must be 1)\n", control);
    int pass = total > 0 && total_bad == 0 && total_rc == 0 && control == 1;
    puts(pass ? "replay_density: PASS" : "replay_density: FAIL");
    return !pass;
}
