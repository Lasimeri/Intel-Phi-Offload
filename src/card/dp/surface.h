/* surface.h: the surface stage (NoiseBasedChunkGenerator.buildSurface -> MaterialSystem.buildSurface) as a per-chunk integer program.
 *
 * Two blocks, both plain arrays of little-endian int32 slots followed by tables, every table named by a byte offset from the start of
 * its block (the contract of mcdensity.h: no pointers, a check before any use):
 *   PARAMS  one per generator preset and seed: the flattened rule tree, block classes, noise random seeds, band table, constants.
 *   CHUNK   one per chunk: everything the game's context computes from noise or from the climate (host tables), see below.
 * and the chunk's block storage, uint16 state ids, index (z * 16 + x) * height + (y - minY), which the program rewrites in place.
 *
 * What the program computes itself (integers only): the column walk, the stone depth above and below, the water height, the surface
 * gradient from a heightmap it keeps up to date, the rule tree, the positional random of the vertical gradient and ore vein rules
 * (Xoroshiro128++), the biome zoom of BiomeManager.getBiome (v8d lanes = the 8 candidate cells; plus, in the HOST build only, the
 * two column extensions of eroded badlands and frozen ocean, which need ceil, floor and a double compare).
 * What the host supplies per chunk (CHUNK): surface depth, the secondary-depth term, the minimum surface level, one byte per
 * 2D noise condition and column, one byte per 3D noise condition and block, the clay band offset, the extension noise values,
 * the iceberg melt flag, the biome grid (quart cells), the three-way vein thresholds, the heightmap the game holds.
 *
 * dp_surface_check validates PARAMS and CHUNK before dp_surface_run follows an offset. The run returns 0 or a nonzero code (below),
 * and counts what it did in struct dps_stats. */
#ifndef SURFACE_H
#define SURFACE_H
#include <stdint.h>

#define DPS_MAGIC_P 0x31505344 /* "DSP1" */
#define DPS_MAGIC_C 0x31435344 /* "DSC1" */

/* ---- PARAMS slots (int32 index) ---- */
#define DPS_P_MAGIC 0
#define DPS_P_MINY 1
#define DPS_P_HEIGHT 2
#define DPS_P_SEALEVEL 3
#define DPS_P_NSTATES 4
#define DPS_P_CLASSES_OFF 5 /* uint8[nstates]: bit 0 air, 1 fluid state not empty, 2 default block, 3 water block */
#define DPS_P_NNODES 6
#define DPS_P_NODES_OFF 7 /* struct dps_node[nnodes], preorder, root 0 */
#define DPS_P_NBIOMES 8
#define DPS_P_NSETS 9
#define DPS_P_SETS_OFF 10 /* uint32[nsets][4]: a 128 bit mask of biome ids */
#define DPS_P_ERODED 11   /* biome ids, -1 when absent */
#define DPS_P_FROZEN 12
#define DPS_P_DEEP_FROZEN 13
#define DPS_P_NSEC 14 /* number of distinct secondary depth ranges in the program (a CHUNK table each) */
#define DPS_P_NVG 15
#define DPS_P_VG_OFF 16 /* struct dps_vgrad[nvg] */
#define DPS_P_NVEIN 17
#define DPS_P_VEIN_OFF 18 /* struct dps_vein[nvein] */
#define DPS_P_NFACT 19
#define DPS_P_FACT_OFF 20 /* uint64[nfact][2]: seedLo, seedHi of a positional random factory */
#define DPS_P_NBANDS 21
#define DPS_P_BANDS_OFF 22 /* uint32[nbands] state ids */
#define DPS_P_N2D 23
#define DPS_P_N3D 24
#define DPS_P_ZSEED_LO 25 /* BiomeManager.biomeZoomSeed */
#define DPS_P_ZSEED_HI 26
#define DPS_P_FIDDLE_OFF 27 /* uint64[1024]: bits of (m / 1024.0 - 0.5) * 0.9 */
#define DPS_P_FRAC_OFF 28   /* uint64[8]: bits of f/4.0 for f = 0..3, then f/4.0 - 1.0 */
#define DPS_P_DEFAULT_ID 29
#define DPS_P_AIR_ID 30
#define DPS_P_SNOW_ID 31
#define DPS_P_ICE_ID 32
#define DPS_P_WAY_BELOW 33
#define DPS_P_NOISE_FACT 34 /* factory index of MaterialSystem.noiseRandom */
#define DPS_P_SLOTS 40

/* ---- CHUNK slots ---- */
#define DPS_C_MAGIC 0
#define DPS_C_X0 1
#define DPS_C_Z0 2
#define DPS_C_QX0 3 /* first quart cell of the biome grid */
#define DPS_C_QZ0 4
#define DPS_C_QY0 5
#define DPS_C_NQX 6
#define DPS_C_NQY 7
#define DPS_C_NQZ 8
#define DPS_C_BIOMES_OFF 9  /* uint8[nqz][nqx][nqy] biome ids, index (qz * nqx + qx) * nqy + qy */
#define DPS_C_DEPTH_OFF 10  /* int32[256], column index z * 16 + x: MaterialRuleContext.surfaceDepth */
#define DPS_C_MINSURF_OFF 11 /* int32[256]: getMinSurfaceLevel */
#define DPS_C_SEC_OFF 12    /* int32[nsec][256]: (int) Mth.map(secondary, -1, 1, 0, range) of each range, range 0 gives 0 */
#define DPS_C_N2D_OFF 13    /* uint8[n2d][256] */
#define DPS_C_N3D_OFF 14    /* uint8[n3d][256 * height], 0 when no column needs it */
#define DPS_C_BAND_OFF 15   /* int32[256]: Math.round(clayBandsOffsetNoise * 4) */
#define DPS_C_EXT_OFF 16    /* uint32[256][3]: float bits of the three noise values of the column extensions (0 when unused) */
#define DPS_C_MELT_OFF 17   /* uint8[256]: shouldMeltFrozenOceanIcebergSlightly at the column */
#define DPS_C_VEIN_H 18     /* rows of the vein volume */
#define DPS_C_VEIN_OFF 19   /* int32[nvein][2][256 * vein_h]: (density threshold or -1, richness threshold) */
#define DPS_C_HM_OFF 20     /* int32[256]: WORLD_SURFACE_WG first available y the game holds before the stage */
#define DPS_C_SLOTS 24

/* ---- node ops ---- */
#define DPS_R_SEQ 1   /* a = children; first rule that answers wins */
#define DPS_R_COND 2  /* child 1 a condition, then a rule */
#define DPS_R_BLOCK 3 /* a = state id */
#define DPS_R_BANDS 4
#define DPS_R_VEIN 5  /* a = vein index */
#define DPS_K_NOT 16
#define DPS_K_BIOME 17  /* a = set index */
#define DPS_K_HOLE 18
#define DPS_K_STEEP 19
#define DPS_K_ABOVE 20
#define DPS_K_STONE 21  /* a offset, b add surface depth, c secondary table (-1 none), d ceiling */
#define DPS_K_WATER 22  /* a offset, b multiplier, c add stone depth */
#define DPS_K_Y 23      /* a anchor y, b multiplier, c add stone depth */
#define DPS_K_VGRAD 24  /* a vgrad index */
#define DPS_K_N2 25     /* a table */
#define DPS_K_N3 26     /* a table */

struct dps_node { int32_t op, a, b, c, d, size; }; /* size: nodes in the subtree, this one included */
struct dps_vgrad { int32_t true_at, false_at, fact, thr_off; }; /* thr_off: int32[false_at - true_at - 1], index y - true_at - 1 */
struct dps_vein { int32_t ore, raw, filler, raw_thr, fact; };

/* ---- results ---- */
#define DPS_OK 0
#define DPS_E_BIOME_GRID 1  /* a zoom lookup left the biome grid */
#define DPS_E_VEIN_ROWS 2   /* a vein lookup left the volume */
#define DPS_E_NO_3D 3       /* a 3D noise condition was reached and the chunk has no table */
#define DPS_E_HOST_ONLY 4   /* card build: a column needs an extension (eroded badlands, frozen ocean) */
#define DPS_E_BAD 5

struct dps_stats { uint64_t blocks_scanned, blocks_evaluated, blocks_written, nodes_visited, zoom_calls; };

int dp_surface_check(const void *params, uint64_t plen, const void *chunk, uint64_t clen);
/* blocks: uint16[256 * height], rewritten in place; hm_out (may be NULL): int32[256] the heightmap after the stage */
int dp_surface_run(const void *params, const void *chunk, uint16_t *blocks, int32_t *hm_out, struct dps_stats *st);
/* the biome id at the top of a column (zoomed), 0 .. nbiomes-1; a column of eroded badlands, frozen ocean or deep frozen ocean needs the host */
int dp_surface_column_biome(const void *params, const void *chunk, int col);
#endif
