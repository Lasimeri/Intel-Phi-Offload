/* surface_replay.c: HOST gate program. Reads the data file written by out/harness/surface/src/SurfaceGate.java (inputs of the CHUNK
 * block, the chunk before the game's buildSurface, and every block and the heightmap after it), runs dp_surface_run on each chunk and
 * compares. Prints the count of blocks compared, the count different, per category counts, and controls (one perturbed input each),
 * which must be reported as different. Exit 0 only when the count different is 0 and every control was seen. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "surface.h"

static const char *CATS[] = {"plains", "desert", "badlands", "frozen_ocean", "mountains", "swamp", "deep_ocean", "other", "sulfur"};
#define NCAT 9

static void *abuf(size_t n) { void *p = aligned_alloc(64, (n + 63) & ~(size_t)63); if (!p) { fprintf(stderr, "out of memory\n"); exit(2); } return p; }
static int rd(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n ? 0 : -1; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: surface_replay data-file\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    int32_t head[16];
    if (rd(f, head, 64) || head[0] != 0x31475344) { fprintf(stderr, "bad header\n"); return 2; }
    int nchunks = head[1], plen = head[2], H = head[3];
    int32_t *params = abuf((size_t)plen);
    if (rd(f, params, (size_t)plen)) return 2;
    size_t nb = (size_t)256 * H;
    uint16_t *before = abuf(nb * 2), *after = abuf(nb * 2), *work = abuf(nb * 2);
    int32_t hm_after[256], hm_run[256];
    long long cmp[NCAT] = {0}, dif[NCAT] = {0}, hmdif[NCAT] = {0}, hmcmp[NCAT] = {0};
    long long bcmp[128] = {0}, bdif[128] = {0};
    int nchunk[NCAT] = {0}, bad_chunks[NCAT] = {0}, err_chunks = 0, check_fail = 0;
    long long changed_by_game = 0, tot_cmp = 0, tot_dif = 0;
    struct dps_stats tot = {0, 0, 0, 0, 0};
    double t_run = 0;
    int ctl_seen[4] = {0, 0, 0, 0}, ctl_tries[4] = {0, 0, 0, 0};
    for (int ci = 0; ci < nchunks; ci++) {
        int32_t rh[4];
        if (rd(f, rh, 16)) { fprintf(stderr, "short file at chunk %d\n", ci); return 2; }
        int cat = rh[0], clen = rh[3];
        int32_t *chunk = abuf((size_t)clen);
        if (rd(f, chunk, (size_t)clen) || rd(f, before, nb * 2) || rd(f, after, nb * 2) || rd(f, hm_after, 1024)) { fprintf(stderr, "short file in chunk %d\n", ci); return 2; }
        if (dp_surface_check(params, (uint64_t)plen, chunk, (uint64_t)clen)) { check_fail++; free(chunk); continue; }
        memcpy(work, before, nb * 2);
        struct dps_stats st = {0, 0, 0, 0, 0};
        double t0 = now();
        int err = dp_surface_run(params, chunk, work, hm_run, &st);
        t_run += now() - t0;
        tot.blocks_scanned += st.blocks_scanned; tot.blocks_evaluated += st.blocks_evaluated; tot.blocks_written += st.blocks_written;
        tot.nodes_visited += st.nodes_visited; tot.zoom_calls += st.zoom_calls;
        if (err) { err_chunks++; fprintf(stderr, "chunk %d (%d,%d) category %s: run returned %d\n", ci, rh[1], rh[2], CATS[cat], err); }
        long long d = 0;
        for (size_t i = 0; i < nb; i++) { d += work[i] != after[i]; changed_by_game += before[i] != after[i]; }
        long long hd = 0;
        for (int i = 0; i < 256; i++) hd += hm_run[i] != hm_after[i];
        if (d || hd) {
            bad_chunks[cat]++;
            int shown = 0;
            for (size_t i = 0; i < nb && shown < 3; i++) if (work[i] != after[i]) {
                int col = (int)(i / (size_t)H), y = (int)(i % (size_t)H);
                fprintf(stderr, "  chunk %d (%d,%d) %s: block col %d (x %d z %d) y-minY %d: program %u game %u before %u\n", ci, rh[1], rh[2], CATS[cat], col, col % 16, col / 16, y, work[i], after[i], before[i]);
                shown++;
            }
        }
        for (int col = 0; col < 256; col++) {
            int bid = dp_surface_column_biome(params, chunk, col);
            long long cd = 0;
            for (int yy = 0; yy < H; yy++) cd += work[(size_t)col * H + yy] != after[(size_t)col * H + yy];
            bcmp[bid & 127] += H; bdif[bid & 127] += cd;
        }
        cmp[cat] += (long long)nb; dif[cat] += d; hmcmp[cat] += 256; hmdif[cat] += hd; nchunk[cat]++;
        tot_cmp += (long long)nb; tot_dif += d;
        /* controls: each perturbs one input of this chunk and must change the result; a control is retried on later chunks until it is reported */
        for (int k = 0; k < 4; k++) {
            if (ctl_seen[k] || ci % 3 != 1) continue;
            int32_t *c2 = abuf((size_t)clen);
            memcpy(c2, chunk, (size_t)clen);
            const char *what = "";
            uint64_t *fs = (uint64_t *)((char *)params + (uint32_t)params[DPS_P_FACT_OFF]);
            uint64_t saved = fs[2];
            if (k == 0) { what = "surface depth +1 in every column"; int32_t *dp = (int32_t *)((char *)c2 + (uint32_t)c2[DPS_C_DEPTH_OFF]); for (int i = 0; i < 256; i++) dp[i] += 1; }
            if (k == 1) { what = "biome grid shifted by one id"; uint8_t *g = (uint8_t *)c2 + (uint32_t)c2[DPS_C_BIOMES_OFF]; int n = c2[DPS_C_NQX] * c2[DPS_C_NQY] * c2[DPS_C_NQZ]; for (int i = 0; i < n; i++) g[i] = (uint8_t)((g[i] + 1) % params[DPS_P_NBIOMES]); }
            if (k == 2) { what = "2D noise bits all inverted"; uint8_t *g = (uint8_t *)c2 + (uint32_t)c2[DPS_C_N2D_OFF]; for (int i = 0; i < params[DPS_P_N2D] * 256; i++) g[i] ^= 1; }
            if (k == 3) { what = "bedrock floor random seed inverted"; fs[2] = ~fs[2]; }
            memcpy(work, before, nb * 2);
            struct dps_stats s2 = {0, 0, 0, 0, 0};
            dp_surface_run(params, c2, work, NULL, &s2);
            fs[2] = saved;
            long long cd = 0;
            for (size_t i = 0; i < nb; i++) cd += work[i] != after[i];
            ctl_tries[k]++;
            if (cd) { ctl_seen[k] = 1; printf("control %d (chunk %d, %s, %s): %lld of %zu blocks differ from the game's answer [reported, after %d tries]\n", k, ci, CATS[cat], what, cd, nb, ctl_tries[k]); }
            free(c2);
        }
        free(chunk);
    }
    printf("data %s: %d chunks, %d failed dp_surface_check, %d runs returned an error code\n", argv[1], nchunks, check_fail, err_chunks);
    printf("%-14s %7s %14s %10s %10s %12s\n", "category", "chunks", "blocks compared", "different", "bad chunks", "heightmap d");
    for (int c = 0; c < NCAT; c++) printf("%-14s %7d %14lld %10lld %10d %12lld\n", CATS[c], nchunk[c], cmp[c], dif[c], bad_chunks[c], hmdif[c]);
    printf("per biome (the biome id BiomeManager gives at the top of each column; names: the id table in the Java part of the log):\n");
    for (int b = 0; b < 128; b++) if (bcmp[b]) printf("  biome id %3d: %10lld blocks compared, %lld different\n", b, bcmp[b], bdif[b]);
    printf("TOTAL blocks compared %lld, different %lld; blocks the game's buildSurface changed %lld\n", tot_cmp, tot_dif, changed_by_game);
    printf("program totals: scanned %llu, evaluated %llu, written %llu, rule+condition nodes visited %llu, zoom calls %llu; host run %.1f ms for %d chunks (%.2f ms a chunk)\n",
           (unsigned long long)tot.blocks_scanned, (unsigned long long)tot.blocks_evaluated, (unsigned long long)tot.blocks_written, (unsigned long long)tot.nodes_visited,
           (unsigned long long)tot.zoom_calls, t_run, nchunks, nchunks ? t_run / nchunks : 0.0);
    int controls_ok = ctl_seen[0] && ctl_seen[1] && ctl_seen[2] && ctl_seen[3];
    for (int k = 0; k < 4; k++) if (!ctl_seen[k]) printf("control %d was never reported in %d tries [NOT REPORTED]\n", k, ctl_tries[k]);
    int pass = tot_dif == 0 && check_fail == 0 && err_chunks == 0 && controls_ok;
    long long hmd = 0; for (int c = 0; c < NCAT; c++) hmd += hmdif[c];
    printf("heightmap columns compared %d, different %lld\n", nchunks * 256, hmd);
    printf("%s\n", pass && hmd == 0 ? "GATE PASS" : "GATE FAIL");
    return pass && hmd == 0 ? 0 : 1;
}
