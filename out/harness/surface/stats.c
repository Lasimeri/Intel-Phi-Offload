/* stats.c: shape statistics of the gate data (which blocks the rule tree is asked about, how uniform the biome cells are, how deep
 * the evaluation goes), for the design analysis in docs/fronts/surface.md. tcc out/harness/surface/stats.c -I src/card/dp -o ... */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "surface.h"
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    int32_t head[16];
    if (!f || fread(head, 1, 64, f) != 64 || head[0] != 0x31475344) return 2;
    int nch = head[1], plen = head[2], H = head[3];
    int32_t *P = malloc(plen);
    if (fread(P, 1, plen, f) != (size_t)plen) return 2;
    const uint8_t *cls = (const uint8_t *)P + P[DPS_P_CLASSES_OFF];
    size_t nb = (size_t)256 * H;
    uint16_t *before = malloc(nb * 2), *after = malloc(nb * 2);
    long long solid = 0, above_pre = 0, below_pre = 0, uniform8 = 0, grid_cells = 0, grid_uniform = 0;
    long long cols = 0, cols_air_only = 0, solid_unchanged = 0, startsum = 0, evalsum = 0;
    long long uni_surface = 0, surf_total = 0;
    int minY = P[DPS_P_MINY];
    for (int ci = 0; ci < nch; ci++) {
        int32_t rh[4];
        if (fread(rh, 1, 16, f) != 16) return 2;
        int32_t *C = malloc(rh[3]);
        int32_t hm[256];
        if (fread(C, 1, rh[3], f) != (size_t)rh[3] || fread(before, 2, nb, f) != nb || fread(after, 2, nb, f) != nb || fread(hm, 4, 256, f) != 256) return 2;
        const uint8_t *g = (const uint8_t *)C + C[DPS_C_BIOMES_OFF];
        const int32_t *ms = (const int32_t *)((const char *)C + C[DPS_C_MINSURF_OFF]);
        int nqx = C[DPS_C_NQX], nqy = C[DPS_C_NQY], nqz = C[DPS_C_NQZ];
        /* uniformity of every 2 x 2 x 2 neighbourhood of quart cells (the cells BiomeManager.getBiome can pick from) */
        for (int qz = 0; qz + 1 < nqz; qz++) for (int qx = 0; qx + 1 < nqx; qx++) for (int qy = 0; qy + 1 < nqy; qy++) {
            int b0 = g[(qz * nqx + qx) * nqy + qy], u = 1;
            for (int n = 1; n < 8; n++) u &= g[((qz + (n & 1)) * nqx + qx + ((n & 4) != 0)) * nqy + qy + ((n & 2) != 0)] == b0;
            grid_cells++; grid_uniform += u;
        }
        for (int col = 0; col < 256; col++) {
            int x = C[DPS_C_X0] + col % 16, z = C[DPS_C_Z0] + col / 16;
            cols++;
            int first = hm[col], cnt = 0;
            for (int y = first; y >= minY; y--) {
                int yi = y - minY;
                if (yi >= H) continue;
                unsigned c = cls[before[(size_t)col * H + yi]];
                if (c & 3) continue; /* air or fluid */
                solid++; cnt++;
                if (y >= ms[col]) above_pre++; else below_pre++;
                solid_unchanged += before[(size_t)col * H + yi] == after[(size_t)col * H + yi];
                int i = x - 2, j = y - 2, k = z - 2;
                int qx = (i >> 2) - C[DPS_C_QX0], qy = (j >> 2) - C[DPS_C_QY0], qz = (k >> 2) - C[DPS_C_QZ0];
                int u = 1, b0 = g[(qz * nqx + qx) * nqy + qy];
                for (int n = 1; n < 8; n++) u &= g[((qz + (n & 1)) * nqx + qx + ((n & 4) != 0)) * nqy + qy + ((n & 2) != 0)] == b0;
                uniform8 += u;
                if (y >= ms[col]) { surf_total++; uni_surface += u; }
            }
            evalsum += cnt;
            startsum += first - minY;
            if (cnt == 0) cols_air_only++;
        }
        free(C);
    }
    printf("chunks %d, columns %lld\n", nch, cols);
    printf("solid blocks the stage asks the rule tree about: %lld (%.1f a column, %.1f%% of the %lld-high column up to its heightmap)\n", solid, (double)solid / cols, 100.0 * solid / (double)startsum, (long long)H);
    printf("  at or above the preliminary surface level (the big subtree runs): %lld (%.1f%%); below it (bedrock, ore veins, sulfur biome test, deepslate only): %lld (%.1f%%)\n", above_pre, 100.0 * above_pre / solid, below_pre, 100.0 * below_pre / solid);
    printf("  blocks the rules left unchanged: %lld (%.1f%%)\n", solid_unchanged, 100.0 * solid_unchanged / solid);
    printf("biome zoom: blocks whose 8 candidate quart cells hold one biome id (the zoom cannot change the answer): %lld of %lld (%.1f%%); of those at or above the preliminary surface: %lld of %lld (%.1f%%)\n",
           uniform8, solid, 100.0 * uniform8 / solid, uni_surface, surf_total, surf_total ? 100.0 * uni_surface / surf_total : 0.0);
    printf("quart-cell neighbourhoods uniform over the whole biome grid: %lld of %lld (%.1f%%)\n", grid_uniform, grid_cells, 100.0 * grid_uniform / grid_cells);
    return 0;
}
