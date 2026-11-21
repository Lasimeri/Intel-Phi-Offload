/* replay_terrain: terrain jobs (request kind 49, DPW_J_TERRAIN, src/card/dpworker.h) through the worker's own dpw_check and dpw_slice on ONE
 * thread (slice 0 of 1), against the expected output blocks in the file DumpTerrain.java wrote. It runs where no JVM does: on the card.
 * For every chunk of the file: a one-job request block is built in memory (head, job, the folded finalDensity program, the volume, the
 * terrain params block), dpw_check must accept it, dpw_slice runs the job (dp_density into the slice's scratch, then dp_terrain_chunk), the
 * status word must be 0 and the output block must equal the expected one byte for byte. On a difference dp_density alone is rerun and its
 * floats are compared with the game's own floats stored in the file, to say whether the density already differed.
 * Integer code only in this file: floats are held and compared as bit patterns, times are integer nanoseconds, no float appears (on the card a
 * scalar float travels through the x87 stack). It includes no header with vector types (not terrain.h, not blocks.h).
 * Controls: (1) one bit of one expected byte flipped must be reported as exactly 1 different byte; (2) a terrain params block with one bit of its
 * magic flipped and (3) a job whose height field is changed must be refused by dpw_check.
 *   replay_terrain FILE [FILL]     FILL: the byte the output buffer is filled with before a job (default 0xa5; the kernel must write every byte) */
#include "dpworker.h"
#include "link.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *al(uint64_t bytes)
{
    void *p = NULL;
    uint64_t m = (bytes + 63) & ~(uint64_t)63;
    if (posix_memalign(&p, 64, m ? m : 64)) { fprintf(stderr, "replay_terrain: out of memory (%llu bytes)\n", (unsigned long long)m); exit(2); }
    memset(p, 0, m ? m : 64);
    return p;
}

static uint64_t up64(uint64_t v) { return (v + 63) & ~(uint64_t)63; }

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* bytes that differ */
static uint64_t diff_bytes(const uint8_t *a, const uint8_t *b, uint64_t n)
{
    uint64_t bad = 0;
    for (uint64_t i = 0; i < n; i++) bad += a[i] != b[i];
    return bad;
}

/* floats that differ as bits and are not both NaN; *nan_only counts both-NaN lanes with different bits */
static uint64_t diff_floats(const uint32_t *a, const uint32_t *b, uint32_t n, uint64_t *nan_only)
{
    uint64_t bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] == b[i]) continue;
        int na = (a[i] & 0x7f800000u) == 0x7f800000u && (a[i] & 0x007fffffu), nb = (b[i] & 0x7f800000u) == 0x7f800000u && (b[i] & 0x007fffffu);
        if (na && nb) (*nan_only)++; else bad++;
    }
    return bad;
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!f) { fprintf(stderr, "usage: replay_terrain FILE [FILL] (from DumpTerrain)\n"); return 2; }
    const int fill = argc > 2 ? (int)strtol(argv[2], NULL, 0) : 0xa5;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = al((uint64_t)size);
    if (size < 64 || fread(d, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "replay_terrain: cannot read the file\n"); return 2; }
    fclose(f);
    if (rd32(d) != 0x43525254u || rd32(d + 4) != 1 || rd64(d + 16) != (uint64_t)size) { fprintf(stderr, "replay_terrain: not a TRRC version 1 file of this size\n"); return 2; }
    uint32_t npre = rd32(d + 8);
    long at = 64;
    uint64_t tot_chunks = 0, tot_bytes = 0, tot_bad = 0, tot_status = 0, tot_refused = 0, tot_dens_bad = 0, tot_dens_chunks = 0;
    int64_t control = -1, control_check = -1, control_height = -1;
    printf("%-17s %6s %6s %12s %9s %9s %8s %8s %11s %11s\n", "preset", "height", "chunks", "bytes cmp", "different", "bad stat", "refused", "dens bad", "us density+", "us terrain");
    for (uint32_t p = 0; p < npre; p++) {
        if (at + 128 > size) { fprintf(stderr, "replay_terrain: file ends inside preset %u\n", p); return 2; }
        const char *name = (const char *)(d + at);
        uint64_t plen = rd64(d + at + 96);
        uint32_t nchunks = rd32(d + at + 104), height = rd32(d + at + 112);
        at += 128;
        const uint8_t *prog = d + at;
        at += (long)up64(plen);
        uint64_t cmp = 0, bad = 0, bad_status = 0, refused = 0, dens_bad = 0, ns = 0, nruns = 0;
        for (uint32_t c = 0; c < nchunks; c++) {
            if (at + 128 > size) { fprintf(stderr, "replay_terrain: file ends inside %s\n", name); return 2; }
            uint32_t params_len = rd32(d + at + 12), out_len = rd32(d + at + 16), dens_bytes = rd32(d + at + 20);
            const struct dp_vol *vol = (const struct dp_vol *)(d + at + 64);
            const uint8_t *params = d + at + 128;
            const uint8_t *want = params + up64(params_len);
            const uint32_t *dens = (const uint32_t *)(want + up64(out_len));
            at += 128 + (long)(up64(params_len) + up64(out_len) + up64(dens_bytes));
            if (at > size) { fprintf(stderr, "replay_terrain: file ends inside %s\n", name); return 2; }
            tot_chunks++;
            /* the one-job request block */
            const int64_t arena = dp_density_arena_bytes(prog, plen, vol);
            if (arena < 0) { refused++; continue; }
            const uint32_t prog_off = 128, vol_off = (uint32_t)(prog_off + up64(plen)), terr_off = vol_off + 64, total = (uint32_t)(terr_off + params_len);
            const uint32_t status = dpw_status_bytes(1), out_bytes = (uint32_t)(status + up64(out_len));
            uint8_t *blk = al(total);
            struct dpw_head *h = (struct dpw_head *)blk;
            struct dpw_job *j = (struct dpw_job *)(blk + 64);
            memcpy(blk + prog_off, prog, plen);
            memcpy(blk + vol_off, vol, 64);
            memcpy(blk + terr_off, params, params_len);
            *j = (struct dpw_job){ .kind = DPW_J_TERRAIN, .prog_off = prog_off, .prog_len = (uint32_t)plen, .vol_off = vol_off, .out_off = status,
                                   .out_len = (uint32_t)up64(out_len) };
            j->terr_off = terr_off;
            j->terr_len = params_len;
            j->height = height;
            *h = (struct dpw_head){ .magic = DPW_MAGIC, .version = DPW_VERSION, .njobs = 1, .jobs_off = 64, .total_bytes = total, .out_bytes = out_bytes,
                                    .slice_scratch = (uint32_t)up64(dpw_terrain_job_scratch((uint64_t)arena, height)) };
            uint8_t *out = al(out_bytes);
            uint8_t *scratch = al(h->slice_scratch);
            if (dpw_check(blk, total, out_bytes, h->slice_scratch, 1) != 0) { refused++; free(blk); free(out); free(scratch); continue; }
            if (control_check < 0) { /* the check's controls, once: a flipped magic of the params block, a wrong height in the job */
                blk[terr_off] ^= 1;
                control_check = dpw_check(blk, total, out_bytes, h->slice_scratch, 1) != 0;
                blk[terr_off] ^= 1;
                j->height ^= 16;
                control_height = dpw_check(blk, total, out_bytes, h->slice_scratch, 1) != 0;
                j->height ^= 16;
                if (dpw_check(blk, total, out_bytes, h->slice_scratch, 1) != 0) { control_check = control_height = 0; }
            }
            memset(out, fill, out_bytes);
            struct dpw_ctx ctx = { blk, out, scratch, h->slice_scratch };
            uint64_t t0 = now_ns();
            dpw_slice(&ctx, 0, 1);
            uint64_t t1 = now_ns();
            ns += t1 - t0;
            nruns++;
            int32_t st = ((int32_t *)out)[0];
            uint64_t b = diff_bytes(out + status, want, out_len);
            cmp += out_len;
            bad += b;
            bad_status += st != 0;
            if (control < 0) { /* the judge's own control, once: one bit of one expected byte */
                uint8_t *w2 = al(out_len);
                memcpy(w2, want, out_len);
                w2[out_len / 2] ^= 1;
                control = (int64_t)diff_bytes(out + status, w2, out_len) - (int64_t)b;
                free(w2);
            }
            if (b != 0 || st != 0) { /* is the density already different? */
                void *a2 = al((uint64_t)arena);
                uint32_t *o2 = al(4ull * vol->npad);
                int rc = dp_density(prog, plen, vol, NULL, a2, (uint64_t)arena, (float *)o2);
                uint64_t nan = 0;
                uint64_t db = rc != 0 ? vol->n : diff_floats(o2, dens, vol->n, &nan);
                dens_bad += db != 0;
                printf("  DIFFERENT %s chunk %d %d: status %d, output bytes different %llu of %u, dp_density alone: rc %d, floats different from the game's %llu of %u (NaN payload only %llu)\n",
                       name, (int)rd32(d + (at - 128 - (long)(up64(params_len) + up64(out_len) + up64(dens_bytes)))), (int)rd32(d + (at - 124 - (long)(up64(params_len) + up64(out_len) + up64(dens_bytes)))),
                       st, (unsigned long long)b, out_len, rc, (unsigned long long)db, vol->n, (unsigned long long)nan);
                free(a2);
                free(o2);
            }
            free(blk);
            free(out);
            free(scratch);
        }
        printf("%-17s %6u %6u %12llu %9llu %9llu %8llu %8llu %11llu\n", name, height, nchunks, (unsigned long long)cmp, (unsigned long long)bad, (unsigned long long)bad_status,
               (unsigned long long)refused, (unsigned long long)dens_bad, nruns ? (unsigned long long)(ns / nruns / 1000) : 0ull);
        tot_bytes += cmp; tot_bad += bad; tot_status += bad_status; tot_refused += refused; tot_dens_bad += dens_bad; tot_dens_chunks += nchunks;
    }
    printf("TOTAL presets %u, chunks %llu, output bytes compared %llu, different %llu, jobs with a status other than 0: %llu, requests refused by dpw_check: %llu, chunks whose density differed: %llu\n",
           npre, (unsigned long long)tot_chunks, (unsigned long long)tot_bytes, (unsigned long long)tot_bad, (unsigned long long)tot_status, (unsigned long long)tot_refused,
           (unsigned long long)tot_dens_bad);
    printf("output buffer filled with 0x%02x before every job\n", fill & 0xff);
    printf("control 1: one flipped bit in one expected byte was reported as %lld different bytes (must be 1)\n", (long long)control);
    printf("control 2: dpw_check refuses a params block with a flipped magic bit: %lld (must be 1); control 3: refuses a job with the wrong height: %lld (must be 1)\n",
           (long long)control_check, (long long)control_height);
    int pass = tot_bytes > 0 && tot_bad == 0 && tot_status == 0 && tot_refused == 0 && control == 1 && control_check == 1 && control_height == 1;
    puts(pass ? "replay_terrain: PASS" : "replay_terrain: FAIL");
    (void)tot_dens_chunks;
    return !pass;
}
