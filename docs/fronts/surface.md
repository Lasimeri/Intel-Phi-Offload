# Front "surface": the surface stage (MaterialSystem.buildSurface) as a per-chunk program

Written 2026-11-15. Game 26.3 (unobfuscated jar), project `/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload`.
Everything below was read from bytecode (`javap -p -c -constants`, dumps in `out/harness/surface/ref/`) and then proven against the
game's own code on real chunks (section 6). Numbers carry their log in `logs/gate/`.

## 1. Decode notes

### 1.1 The caller

`NoiseBasedChunkGenerator.buildTerrain` runs, in one task and in this order: `createNoiseChunk`, `doFill(NoiseChunk, ChunkAccess)`,
`buildSurface(chunk, noiseChunk, randomState, biomeManager, possibleBiomes, settings.materialRule().value())`, `generateCarvers`.
`buildSurface` returns at once when `SharedConstants.debugVoidTerrain(pos)` or `DEBUG_DISABLE_SURFACE`; else it builds
`new WorldGenerationContext(generator, chunk.getHeightAccessorForGeneration())` and calls
`randomState.surfaceSystem().buildSurface(randomState, biomeManager, context, chunk, noiseChunk, rule, possibleBiomes)`.
`possibleBiomes` only feeds `BiomeCondition.compile` (a condition whose biomes are all absent from the set becomes constant false, one
that contains the whole set constant true): an optimisation that does not change a result when the set is accurate.
`doFill` (not part of this front) writes blocks top-down per column, skips results equal to AIR, and updates the heightmaps
`OCEAN_FLOOR_WG` and `WORLD_SURFACE_WG` itself.

### 1.2 MaterialSystem.buildSurface, exact order

Setup, once per chunk: `minX, minZ` of the chunk; `minY, maxY` of the generation accessor; a `BlockColumn` over the chunk (below);
`topY = sectionY(highestFilledSectionIndex) * 16 + 15`; `expectedVolume = DensityVolume(16, max(topY - noiseVolume.minBlockY + 1, 1), 16,
minBlockX, minBlockY, minBlockZ)`; a `MaterialRuleContext`; `evaluator = rule.compile(context)` (this is where the two ore vein rules
sample their density functions over `expectedVolume`, see 1.6).

Loop: `for xl in 0..15 { for zl in 0..15 {` (x outer, z inner; this order matters, see the heightmap below):

1. `x = minX + xl, z = minZ + zl`, `startY = heightmap(WORLD_SURFACE_WG, xl, zl) + 1` (`ChunkAccess.getHeight` is the first free y minus 1,
   so `startY` is the first free y: one above the highest non-air block).
2. `biome = biomeManager.getBiome(x, startY, z)` (zoomed, 1.7).
3. If the biome is `ERODED_BADLANDS`: `erodedBadlandsExtension(column, x, z, startY, chunk)` (1.5).
4. `startY2 = heightmap + 1` again (the extension may have raised it), `gx = gradientX(xl, zl)`, `gz = gradientZ(xl, zl)`,
   `context.updateXZ(x, z, gx, gz)` which also computes `surfaceDepth = getSurfaceDepth(x, z)`.
   `gradientX = H(min(xl + 1, 15), zl) - H(max(xl - 1, 0), zl)`, `gradientZ = H(xl, min(zl + 1, 15)) - H(xl, max(zl - 1, 0))`, `H` the live
   `WORLD_SURFACE_WG` heightmap: the neighbour at smaller x or z is already processed (and may have been changed by its extension or
   by a rule that wrote AIR), the neighbour at larger x or z is not.
5. State carried down the column, reset at the column start: `stoneDepthAbove = 0`, `waterHeight = MIN_INT`, `lowerY = MAX_INT`.
6. `for y = startY2 down to chunk.minY`:
   - `b = column.getBlock(y)`; AIR (`isAir`): `stoneDepthAbove = 0; waterHeight = MIN_INT; next y`.
   - fluid state not empty: `if waterHeight == MIN_INT: waterHeight = y + 1; next y` (it does not touch `stoneDepthAbove`).
   - else (a non-air block without fluid): `if lowerY >= y { lowerY = DimensionType.WAY_BELOW_MIN_Y; for y2 = y-1 down to minY-1: if
     !isStone(getBlock(y2)) { lowerY = y2 + 1; break } }` where `isStone(s) = !s.isAir() && s.getFluidState().isEmpty()`;
     `stoneDepthAbove++`; `stoneDepthBelow = y - lowerY + 1`; `context.updateY(stoneDepthAbove, stoneDepthBelow, waterHeight, y)`;
     if `y < minY || y > maxY` skip; `state = evaluator.tryApply(x, y, z)`; if not null `column.setBlock(y, state)`.
   - A block that is neither air nor fluid but not "stone" cannot occur (the two predicates cover every state), so every solid block is
     asked; `stoneDepthBelow` is the thickness of the stone run from `y` down to the first non-stone block (`lowerY` is cached down a run).
7. After the loop, if the column's first biome is `FROZEN_OCEAN` or `DEEP_FROZEN_OCEAN`:
   `frozenOceanExtension(context.getMinSurfaceLevel(), biome.value(), column, pos, x, z, startY)` (`startY` of step 1, not `startY2`).

`BlockColumn` (`MaterialSystem$1`): `getBlock(y) = chunk.getBlockState(pos.setY(y))` (out of range gives VOID_AIR); `setBlock(y, s)` is
ignored outside `[minY, maxY]`, else `chunk.setBlockState(pos, s)` (flags 0), and when `s.getFluidState()` is not empty also
`chunk.markPosForPostProcessing(pos)`. `ProtoChunk.setBlockState` updates the heightmaps in `status.heightmapsAfter()`; for every status
up to BIOMES (the one a chunk has during this stage) that is `{WORLD_SURFACE_WG, OCEAN_FLOOR_WG}` (measured, `Probe2`). `Heightmap.update(x,y,z,state)`
for `WORLD_SURFACE_WG` (predicate NOT_AIR): `first = firstAvailable; if y <= first - 2 return; if opaque(state) { if y >= first: set(y+1) }
else if first - 1 == y { scan down from y-1 to minY for the first opaque block: set(that+1), none: set(minY) }`.

### 1.3 MaterialRuleContext

Fields set by `updateXZ(x, z, gx, gz)`: blockX, blockZ, surfaceGradientX/Z, `surfaceDepth`; by `updateY(above, below, water, y)`: stone depths,
waterHeight, blockY, and the cached biome is dropped. `lastUpdateXZ` and `lastUpdateY` counters invalidate the lazy values:
`LazyXZCondition` (per column: Hole, Steep, the 2D noise threshold, `getSurfaceSecondary`, `getMinSurfaceLevel`) and `LazyYCondition` (per
block: Biome, StoneDepth, Water, Y, VerticalGradient, the 3D noise threshold). The cache only skips recomputation: every condition is a
pure function of the context state, so an evaluator without caches gives the same answers (proven by the gate).

- `getBiome()` = `biomeGetter.apply(pos.set(blockX, blockY, blockZ))` = `biomeManager.getBiome(pos)`, once per block (the y of the block).
- `getMinSurfaceLevel()` = `Mth.floor(preliminarySurfaceFunction at (blockX, 0, blockZ)) + surfaceDepth - 8` (constant
  `HOW_FAR_BELOW_PRELIMINARY_SURFACE_LEVEL_TO_BUILD_SURFACE = 8`); the function is sampled as a (16, 1, 16) volume at the first use in a
  chunk, then read by index, float32 result, `Mth.floor(float)`.
- `getNoiseSampler(key, is3d)`: `randomState.getOrCreateNoise(key)` wrapped in a lazy `DoubleSupplier`: 2D value =
  `(double) noise.get((double) blockX, 0.0, (double) blockZ)`, 3D = `(double) noise.get(blockX, blockY, blockZ)`. `Noise.get(DDD)F` returns a float.
- `getOrCreateRandomFactory(id)` = `randomState.getOrCreateRandomFactory(id)`; `resolveAnchorY(anchor)` = `anchor.resolveY(worldGenerationContext)`.
- `getDensitiesInChunk(df, true)`: samples `densitySamplers.get(df)` over `expectedVolume` into an unpooled buffer once; a read at a block
  outside the volume (`indexOfBlock == -1`) calls `sampleValue(x, y, z)` instead. `(df, false)` always samples the point.

### 1.4 The conditions, each exactly (types and constants from the bytecode)

| Class | Per | Value |
| --- | --- | --- |
| `AbovePreliminarySurfaceCondition` | block | `blockY >= getMinSurfaceLevel()` |
| `BiomeCondition(biomes)` | block | `biomes.contains(getBiome())` |
| `HoleCondition` | column | `surfaceDepth <= 0` |
| `NoiseThresholdCondition(noise, min, max, is3d)` | column (2D) or block (3D) | `v = (double) float noise; v >= min && v <= max` (a NaN is false); doubles |
| `NotCondition(target)` | | `!target` |
| `SteepCondition` | column | `gradientX <= -4 \|\| gradientZ >= 4` |
| `StoneDepthCondition(offset, addSurfaceDepth, secondaryDepthRange, surfaceType)` | block | `d = (CEILING ? stoneDepthBelow : stoneDepthAbove); d <= 1 + offset + (addSurfaceDepth ? surfaceDepth : 0) + (range == 0 ? 0 : (int) Mth.map(getSurfaceSecondary(), -1, 1, 0, range))` |
| `TemperatureCondition` | block | `biome.coldEnoughToSnow(blockPos, seaLevel)`; no preset tree contains one (census) |
| `VerticalGradientCondition(randomName, trueAtAndBelow, falseAtAndAbove)` | block | `y <= t: true; y >= f: false; else factory(randomName).at(x, y, z).nextFloat() < Mth.map(y, t, f, 1.0, 0.0)` (float widened to double) |
| `WaterCondition(offset, multiplier, addStoneDepth)` | block | `waterHeight == MIN_INT \|\| y + (addStoneDepth ? stoneDepthAbove : 0) >= waterHeight + offset + surfaceDepth * multiplier` |
| `YCondition(anchor, multiplier, addStoneDepth)` | block | `y + (addStoneDepth ? stoneDepthAbove : 0) >= anchorY + surfaceDepth * multiplier` |

Rules: `SequenceRule` = first non-null of its children (a one-child sequence compiles to the child); `ConditionRule(ifTrue, thenRun)` =
`ifTrue ? thenRun : null`; `BlockRule(state)` = `state`; `HolderHolder` = the held rule or condition by reference;
`BandlandsRule` = `context.getBand(x, y, z)`; `OreVeinRule` (1.6).

Constants of the overworld (census): noise thresholds from -0.909 to 1.7976931348623157E308 (positive infinity stand-in) as doubles
(0.5454, 0.1818, 0.0125, 0.025, 0.05, 0.6, 0.35, 0.45, 0.58, 1.2000000476837158, the 1/33 steps 0.12121212121212122, 0.21212121212121213,
0.24242424242424243, -0.06060606060606061, -0.11515151515151514, -0.12121212121212122 ...); `StoneDepthCondition` offsets all 0,
secondary ranges 0, 6, 30; `WaterCondition` offsets -1, -6 with multipliers 0, -1; `YCondition` anchors 62, 63, 60, 74, 97, 256 (absolute)
with multipliers 0, 1, 2, -1; vertical gradients `bedrock_floor` (0 above bottom to 5 above bottom) and `deepslate` (0 to 8 absolute).

### 1.5 The two column extensions (rare, double arithmetic)

`erodedBadlandsExtension(column, x, z, startY, chunk)`: with `s = abs(badlands_surface(x,0,z) * 8.25)` (float to double),
`p = (double)(badlands_pillar(x*0.2, 0, z*0.2) * 15.0f)` (a float multiply), `v8 = Math.min(s, p)`; return unless `v8 > 0`;
`roof = abs(badlands_pillar_roof(x*0.75, 0, z*0.75) * 1.5)`; `top = floor(64.0 + Math.min(v8*v8*2.5, ceil(roof*50.0) + 24.0))`;
return if `startY > top`; scan down from `top` to the first block that `is(defaultBlock.getBlock())` (return at once if a `WATER` block comes first);
then from `top` down while the block is air write the default block.
`frozenOceanExtension(minSurface, biome, column, pos, x, z, startY)`: `s = abs(iceberg_surface(x,0,z) * 8.25)`,
`p = (double)(iceberg_pillar(x*1.28, 0, z*1.28) * 15.0f)`, `v10 = min(s, p)`; return unless `v10 > 1.8`;
`roof = abs(iceberg_pillar_roof(x*1.17, 0, z*1.17) * 1.5)`; `v20 = min(v10*v10*1.2, ceil(roof*40.0) + 14.0)`; if
`biome.shouldMeltFrozenOceanIcebergSlightly(pos(x, seaLevel, z), seaLevel)` then `v20 -= 2.0`; return unless `v20 > 2.0`;
`gap = seaLevel - v20 - 7.0`, `top = v20 + seaLevel`; `rnd = noiseRandom.at(x, 0, z)`, `a = 2 + rnd.nextInt(4)`, `b = seaLevel + 18 + rnd.nextInt(10)`,
`n = 0`; for `y = max(startY, (int) top + 1)` down to `minSurface`: a block is replaced when (it is air and `y < (int) top` and
`rnd.nextDouble() > 0.01`) or (it is a WATER block and `y > (int) gap` and `y < seaLevel` and `rnd.nextDouble() > 0.15`); the replacement is
SNOW_BLOCK while `n <= a && y > b` (then `n++`), else PACKED_ICE. These write blocks above the surface and change the heightmap.

### 1.6 Ore veins, bands, depth, secondary

- `OreVeinRule(ore, raw, filler, rawOreChance = 0.02f, density, richness, fillerGap)`: `d = density(x,y,z)` (volume), return null unless `d > 0`;
  `r = ore-factory.at(x,y,z)` (factory name `minecraft:ore`); `r.nextFloat() > d` gives null; `rich = richness(x,y,z)` (volume); if
  `r.nextFloat() < rich && fillerGap(x,y,z) < 0` (point sample) then `r.nextFloat() < rawOreChance ? raw : ore` else `filler`. Two instances
  in the overworld: copper (copper_ore / raw_copper_block / granite) and iron (deepslate_iron_ore / raw_iron_block / tuff).
- `getSurfaceDepth(x, z) = (int)(surface.get(x,0,z) * 2.75 + 3.0 + noiseRandom.at(x, 0, z).nextDouble() * 0.25)`.
- `getSurfaceSecondary(x, z) = surface_secondary.get(x, 0, z)`.
- `getBand(x, y, z) = clayBands[(y + Math.round(clay_bands_offset.get(x,0,z) * 4.0f) + 192) % 192]` (float multiply, `Math.round(float)`);
  `clayBands` (192 states) is built once per world from `noiseRandom.fromHashOf("clay_bands")` by `generateBands` (terracotta base, orange,
  yellow, brown, red bands by `nextInt` runs, then 9 to 15 white strips with light gray neighbours): a constant table of the world.
- `topMaterial(rule, ..., pos, flag)`: one-block evaluation for other callers (features):
  `updateY(1, 1, flag ? y + 1 : MIN_INT, y)`; not part of the chunk stage.

### 1.7 Randoms, noises, biomes

- Positional random: `XoroshiroPositionalRandomFactory.at(x,y,z) = new XoroshiroRandomSource(Mth.getSeed(x,y,z) ^ seedLo, seedHi)`;
  `Mth.getSeed(x,y,z)`: `l = (long)(x * 3129871) ^ ((long) z * 116129781L) ^ (long) y; l = l*l*42317861L + l*11L; return l >> 16` (the first
  product is a 32-bit int multiply); the generator is Xoroshiro128++ (`next = rotl(s0 + s1, 17) + s0`, `s1 ^= s0`, `s0 = rotl(s0,49) ^ s1 ^ (s1 << 21)`,
  `s1 = rotl(s1, 28)`; both seeds zero become -7046029254386353131 and 7640891576956012809); `nextFloat = (nextLong >>> 40) * 2^-24` (exact),
  `nextDouble = (nextLong >>> 11) * 1.1102230246251565E-16`, `nextInt(n)` the unsigned multiply-high method of `XoroshiroRandomSource`. Factories in
  the overworld program: `noiseRandom` (surface depth, frozen ocean), `minecraft:bedrock_floor`, `minecraft:deepslate`, `minecraft:ore`.
- Noises read (all through `RandomState.getOrCreateNoise`): `surface`, `surface_secondary`, `clay_bands_offset`, `badlands_surface`,
  `badlands_pillar`, `badlands_pillar_roof`, `iceberg_surface`, `iceberg_pillar`, `iceberg_pillar_roof` (MaterialSystem); in rule trees 2D at `(x, 0, z)`:
  `surface`, `surface_swamp`, `packed_ice`, `ice`, `powder_snow`, `calcite`, `gravel`, `small_patch`; 3D at `(x, y, z)`: `sulfur_cave_gradient` (only in the
  `sulfur_caves` biome subtree, 9 conditions).
- `BiomeManager.getBiome(x, y, z)` (zoom): `i = x-2, j = y-2, k = z-2`; cell `(i>>2, j>>2, k>>2)`; fractions `(i&3)/4.0` (and for j, k); for `n = 0..7`
  (bit 4 selects x+1, bit 2 y+1, bit 1 z+1; a set bit also turns the fraction `f` into `f - 1.0`): `dist = sq(dz + f3) + sq(dy + f2) + sq(dx + f1)` where
  `f1, f2, f3` are the first three `getFiddle` values of the LCG chain `s = seed; s = next(s, cx); next(s, cy); next(s, cz)` twice, then
  `next(s, seed)` between fiddles, `getFiddle(s) = (floorMod(s >> 24, 1024) / 1024.0 - 0.5) * 0.9`, `next(s, a) = s * (s * 6364136223846793005 + 1442695040888963407) + a`;
  the first strictly smallest `dist` wins; result `biomeSource.getNoiseBiome(cell)` (the quart cell). In the game the source is the chunks' stored biomes.
- Block states read: `getBlockState` per block (palette lookup), `isAir`, `getFluidState().isEmpty()`, `is(defaultBlock.getBlock())`, `is(WATER)`.
  Written: `setBlockState`, `markPosForPostProcessing` (fluid), heightmaps `WORLD_SURFACE_WG` and `OCEAN_FLOOR_WG`.

### 1.8 Traps met while building the harness (each cost a run)

1. `BiomeSource.createUncachedResolver(randomState)` is stateful: asking for the same quart cell twice can give different biomes (measured: cell
   (-4514, 10, 5781): warm_ocean the first time, desert the second and third). It cannot stand for stored biomes. The harness gives the game the biomes
   the game stores: `ChunkGenerator.doCreateBiomes(Blender.empty(), randomState, chunk)` on a ProtoChunk per 16 x 16 area, status set to BIOMES (`ProtoChunk.getNoiseBiome`
   refuses an earlier status), read through a small least-recently-used map. The first gate run, on the stateful resolver, showed 124 blocks different
   (desert, mountains); with stored biomes 0.
2. `PalettedContainerFactory`'s default block state is the empty section's state: it must be AIR (with STONE every section is born stone).
3. The vein sampler leaves its volume above the highest filled section: after the eroded badlands extension a solid block can lie above it, and the
   game then samples that point on its own; the CHUNK block carries the rows up to y 175 for such chunks (section 5).
4. `Boot.lookup()` must run before the first game class is touched in every `main` (a static initializer that runs earlier throws "Not bootstrapped").

## 2. Census

`docs/fronts/surface-census.txt` (generator `out/harness/surface/src/Census.java`, run `jr Census`): per preset nodes per class, depth, constants, block
states, noises, biomes, and the indented overworld tree. Overworld, large_biomes and amplified share one tree: 570 nodes (263 leaves), maximum depth 18;
`caves` 573, `floating_islands` 564, `nether` 135 (no ore veins, two vertical gradients), `end` 1 (a single BlockRule). Classes in the
overworld tree: ConditionRule 149, BlockRule 110, HolderHolder 101, SequenceRule 53, BiomeCondition 43, NoiseThresholdCondition 43,
StoneDepthCondition 23, WaterCondition 19, YCondition 10, SteepCondition 5, NotCondition 4, HoleCondition 3, BandlandsRule 2, OreVeinRule 2,
VerticalGradientCondition 2, AbovePreliminarySurfaceCondition 1. 32 distinct block states can be produced. TemperatureCondition appears in no preset.
Flattened (HolderHolder removed): 469 nodes.

## 3. The headless harness (`out/harness/surface/`)

`src/SurfaceHarness.java` runs the game's real stage without a server: `NoiseBasedChunkGenerator(MultiNoiseBiomeSource of the overworld preset,
settings holder)`, a `ProtoChunk` (palette factory with AIR default and the biome IdMapper from the registry, status BIOMES), `Boot.noiseChunk`,
the private `doFill` and the private `buildSurface(chunk, noiseChunk, randomState, biomeManager, possibleBiomes, rule)` by reflection, a `BiomeManager`
over the stored biomes (1.8), `WorldGenerationContext`. No structures (`Beardifier.EMPTY`), no blending. Everything that decides a block is the game's
code; the glue is mine. Probes (`Probe1/2`, `VeinProbe`, `ColProbe`, `ZoomProbe*`, `IdName`) are the debug aids used for the traps of 1.8.
Run: `source out/harness/surface/env.sh; jc <file.java>; jr <Class> <args>` (env.sh wraps `javac`/`java` in `flock out/harness/run.lock`, `-Xmx1g`, cwd `out/harness/surface/run`).
Smoke log: `logs/gate/20261115-055825-surface-harness-smoke.txt` (three chunks, game stage 150 to 309 ms cold).

## 4. Analysis: can the tree run on 16 columns or 16 blocks with masks, and what does the card need

### 4.1 What the measurements say about the shape of the work (`logs/gate/20261115-062325-surface-shape-stats.txt`, 260 chunks, 66,560 columns)

- The stage asks the rule tree about 8,261,156 solid blocks: 124.1 a column, 31,775 a chunk.
- 83.4% of them (6,889,192) lie below the preliminary surface level (`AbovePreliminarySurfaceCondition` false): for those only the root's bedrock gradient,
  the two ore veins, the sulfur biome test and the deepslate gradient can answer; 16.6% (1,371,964) enter the large subtree.
- 43.0% of the asked blocks are left unchanged by the rules (57.0% written: 4,710,031 of 8,261,915 evaluated).
- Biome zoom: 89.9% of blocks have eight candidate quart cells with one biome id (the zoom cannot change the biome); 91.1% at or above the preliminary surface;
  91.9% of all 2 x 2 x 2 cell neighbourhoods of the grids. The scalar program calls the zoom once per asked block (8,116,740 calls for 8,261,915 blocks) because the
  root's sulfur test is a BiomeCondition: a per-cell "all eight in the set / none in the set" bit would remove about nine tenths of them.
- Per asked block the scalar program visits 15.5 nodes (127,725,518 visits for 8,261,915 blocks): the short-circuit order of the tree matters.
- The game changed the heightmap of 1,450 of 66,560 columns (2.2%) during the stage (eroded badlands raise it; frozen ocean holes write AIR).
  The gate over-samples the rare biomes (7,996 columns of frozen or deep frozen ocean and 1,121 of eroded badlands, 13.7%, because two of the seven
  ordered categories are those); a real world has a smaller share. That share is not measured here.

### 4.2 What is data-parallel, what carries state, what is special

| Part | Dependence | Vector form |
| --- | --- | --- |
| Per column values: surfaceDepth, secondary terms, minSurfaceLevel, 2D noise conditions, band offset | (x, z) only | 16 columns on `v16f`/`v16i`; noise thresholds as float compares: `f >= (double) min` holds exactly when `f >= ceilFloat(min)` (`ceilFloat` the least float not below the double), so the card compares floats against two host-computed float thresholds per condition |
| Hole, Steep, Water, Y, StoneDepth, AbovePreliminary | integer function of (column values, y, stoneDepthAbove/Below, waterHeight) | `v16i` compares with `k_lt_i`/`k_eq_i`, masks combined with `k_and/k_or/k_not` |
| BiomeCondition | biome of the zoomed cell at (x,y,z) | per-cell bits "set contains this cell" for the 3D quart grid; a block needs the zoom only where the 2 x 2 x 2 neighbourhood is not uniform (10%); `zoom_biome` (8 lanes of float64) handles that |
| VerticalGradient, OreVein | positional Xoroshiro128++ per (x,y,z), 64-bit integer ops | no 64-bit vector integer op exists in `kncv.h`: scalar integer code, executed only for blocks on the random gradient rows (4 + 7) or where the vein tables are non-negative |
| State down a column: stoneDepthAbove, waterHeight, lowerY | prefix scan along y per column | a lane per column, the y loop outside, masks for columns that have ended (ragged tops: start from the highest `startY` of the 16) |
| Heightmap gradient | neighbour columns, order dependent only when a column writes AIR or runs an extension (2.2% of columns) | evaluate with the initial heightmap; recompute the columns after the first changed one in x-major order, scalar |
| Rare: eroded badlands, frozen ocean | `ceil`, `floor`, double compares, `nextDouble` | host-only (`host_eroded`, `host_frozen`); kncv.h forbids `floor`, `ceil`, `trunc` and float64 compares for kernels |
| Rare: bandlands | one table lookup per block with a per-column offset | gather from a 192-entry table (`gather_i`) |

Masked evaluation of the whole tree for all 16 lanes visits every node of the taken branch set for every block (up to 469) instead of 15.5, so a plain
SIMT port loses. What wins: (1) a cheap pass for the 83.4% below the preliminary surface (rows with no rule that can answer are skipped by closed-form row
tests: bedrock is certain at minY and random on the 4 rows above it, deepslate is certain at y <= 0 and random on y 1 to 7, a vein answers only where its table is non-negative), (2) lanes over columns inside the surface band with `k_any` skips of whole
subtrees (the first condition of the large subtree is the preliminary surface; each biome branch is skipped when no lane is in the set), (3) the zoom only where a
neighbourhood is mixed. The scalar interpreter `dp_surface_run` is the reference and the fallback; no 16 column form is written yet (section 7).

### 4.3 Design: inputs, program, output

Inputs per chunk, all fixed size (`surface.h` has the slots): block ids u16[98,304] (196,608 B, produced by the aquifer/storage front on the card); biome grid u8[6 x 98 x 6]
(3,528 B, from the biome stage's stored containers); per column int32: surfaceDepth, minSurfaceLevel, two secondary terms, band offset (5 KB);
2D noise condition bits 34 x 256 B (8.7 KB; with the float-threshold form above the card can compute them from the noise floats of the
Perlin front instead of receiving bits); heightmap int32[256] (1 KB); vein thresholds int32[2 veins][2][256][128] (524,288 B; the card
can derive them from the density floats of the density program as `floor(d * 2^24)` and `ceil(r * 2^24)` with the `kncv.h` float to int conversion);
3D noise bits 9 x 98,304 B only when a sulfur cave quart is present (20 of 260 chunks); extension floats (3 KB) and melt flags (256 B) for
host-only columns. Measured CHUNK block: mean 704,722 B, minimum 546,176 B, maximum 1,561,984 B.
Per preset/seed once: PARAMS 56,960 B (class table 29 KB for the state registry, 469 nodes of 24 B, biome sets, factory seeds, 192 band ids,
1024 fiddle doubles, thresholds). Program format: preorder array of `struct dps_node {op, a, b, c, d, size}` with a subtree size, ops listed in `surface.h`.
Output: the block array rewritten in place, the WORLD_SURFACE_WG heightmap, an error code, and (not yet written) a bitset of positions where a fluid state
was placed for `markPosForPostProcessing`.

### 4.4 What stays on the host, and an honest estimate

Measured with this gate, JIT-warm, one thread, headless (not an in-game profile; INDEX section 2 owns the in-game 20.1%):
the game's own `buildSurface` costs 9.4 ms a chunk (9.4 in the second run, 10.2 on the second seed); the C evaluator on flat arrays costs 3.3 to 3.4 ms a
chunk on the same CPU (clang -O2, scalar); the host tables cost 13.0 to 15.1 ms a chunk (seed 20261115, two runs; 24.5 ms on seed 987654321 where 9 of 86 chunks
carry 3D tables), made of: biome grid 5.2 ms (harness lookups through a map, not a palette copy), column tables 1.1 to 1.3, 3D noise 2.2 to 2.9 (mean over all chunks), vein
thresholds 2.4 to 3.1, assembly 1.3 to 1.6. The game computes the vein density volumes and the column noises inside its 9.4 ms too.
So: moving only the evaluator to the card, with the tables built the way this front builds them, would cost the host more (13 to 15 ms of table work) than it
removes (at most 9.4 ms). The move pays only when the table producers move too: the density program (vein volumes, minSurfaceLevel), the noise kernels (2D noise),
and the biome grid copied from the stored containers. By subtraction (estimate, not measured inside the game) the game's rule tree, zoom, block access and heightmap
work is at most 9.4 - 2.4..3.1 (veins) - 1.1..1.3 (column tables) = 5.0 to 5.9 ms of the stage, 53 to 63% of it; at 20.1% of generation CPU that is an upper bound of
10.7 to 12.7% of generation CPU that this front's evaluator can take from the host, and 7.4 to 9.4% that depends on other fronts' kernels. What stays: the extension columns of
two biomes, post-processing marks, section counters and the second heightmap, the request glue, and any chunk for which the card answers with an error code.
Card cost is not measured (rule 3). The scalar program is branchy integer code: by INDEX 1.4 an in-order core is much slower than a host thread, so one chunk on one of
the 120 threads is expected to take tens of milliseconds, not 3 ms (unmeasured estimate); throughput is then bounded by the link, not by this kernel.


## 5. The reference evaluator

`src/card/dp/surface.h` (layout, ops, error codes, entry points), `src/card/dp/surface.c` (evaluator and check), Java side
`mod/src/main/java/io/github/lasimeri/phioffload/dp/surface/SurfaceTables.java` (fills PARAMS and CHUNK from the game's objects) and `SurfaceLayout.java`
(generated from the header by `out/harness/surface/genlayout.sh`, so the slot numbers cannot drift).

- `dp_surface_check(params, plen, chunk, clen)`: magic, alignment (64), every table offset and count inside its block, node subtree sizes
  re-derived by a recursive walk (depth at most 64), table indices of every node inside range. Returns 0 or -1.
- `dp_surface_run(params, chunk, blocks, hm_out, stats)`: the column walk of 1.2, the rule tree of 1.4 over the flat program, the heightmap mirror, the
  biome zoom, the positional random, bandlands, ore veins, 2D and 3D noise bits; returns 0 or `DPS_E_*`. In the host build it also runs the two extensions.
- `dp_surface_column_biome(params, chunk, col)`: the zoomed biome at the top of a column (tells the dispatcher which columns need the host).
- Contract difference to `mcdensity.h`: this is a per-chunk program with a chunk-sized input, not a `dp_kernel` over a `dp_vol`; its check has the
  `dp_check` purpose with two blocks. Everything is integer except `zoom_biome` (v8d, `+ - *` only, minimum taken on the bit patterns of non-negative sums,
  in both builds). HOST ONLY functions: `host_eroded` and `host_frozen` (scalar double code with `ceil`, `floor`, a double compare), compiled only when
  `KNCV_CARD` is not defined; the card build ends a run with `DPS_E_HOST_ONLY` at such a column.
- Host conversions to integers (all in `SurfaceTables`, shown at each place): noise thresholds applied on the host (bits); vertical gradient
  `nextFloat() < p` becomes `next24 < ceil(p * 2^24)` (the scale is exact); ore vein `r > d` becomes `next24 > floor(d * 2^24)`, `r < rich` becomes `next24 < ceil(rich * 2^24)`
  (clamped at 2^25, a NaN or non-positive density is "no vein", the filler gap `< 0` is folded into the richness threshold).
- Coverage of the rule tree: all 469 flattened nodes of the overworld program (every node class that occurs in any preset except `TemperatureCondition`, which
  no preset uses and `flatten` rejects with an exception). The other presets (large_biomes, amplified: the same tree; caves, floating_islands, nether, end)
  flatten structurally but were not run.

## 6. Gates (all on the host; the card was never run: rule 3)

Method: the game's own `doFill` then its private `buildSurface` on a real `ProtoChunk` (section 3); the CHUNK block is built from the same chunk before the
game's stage runs; `surface_replay` (`src/card/dp/surface_replay.c`) runs `dp_surface_run` on a copy of the blocks before the stage and compares every
block id and the 256 heightmap values with the game's result, plus controls. Chunks are chosen by the chunk-centre biome of the stored biomes at y 64
(deep: at y -40 for sulfur caves), random positions within 3000 chunks of the origin, quota per category.

| Gate | Chunks | Blocks compared | Different | Heightmap columns compared / different | Controls | Log |
| --- | --- | --- | --- | --- | --- | --- |
| seed 20261115 | 260 (32 plains, 32 desert, 32 badlands (5 eroded centres), 32 frozen ocean, 32 mountains, 32 swamp, 32 deep ocean, 30 other, 6 sulfur caves) | 25,559,040 | 0 | 66,560 / 0 | 4 of 4 reported | `logs/gate/20261115-062408-surface-gate-seed20261115-final.txt` |
| seed 987654321 | 86 (10 each, 10 other, 6 sulfur) | 8,454,144 | 0 | 22,016 / 0 | 4 of 4 reported | `logs/gate/20261115-062437-surface-gate-seed987654321-final.txt` |
| final build at -O2, -O0, and -O1 with ASan and UBSan | both data sets | 25,559,040 and 8,454,144 | 0 | 0 | | `logs/gate/20261115-062541-surface-replay-final-build.txt` |

(The per-biome table is in the logs: one line per biome id with blocks compared and different, 45 biome ids on the first seed, ids named in the "biome ids" line of the Java part.
Per category: 3,145,728 blocks each for the seven named categories, 2,949,120 for other, 589,824 for sulfur, all 0 different.)

Controls (each perturbs one input of one chunk and must change the answer; the first chunk where it does is reported): surface depth +1 in every column: 112
blocks of 98,304 differ; biome grid shifted by one id: 251; all 2D noise bits inverted: 256 (after 6 tries); bedrock-floor random seed inverted: 560. On the second seed 258, 1,071, 1,369, 319.
Blocks the game's stage changed: 4,726,414 of the 25,559,040 (so a no-op program would have been reported as 4,726,414 different). The program wrote 4,710,031 blocks and visited
127,725,518 nodes; it called the zoom 8,116,740 times. The data survived one run-to-run repeat (the second run of the Java part, `main2.bin`, replayed with the same 0 and the same counts).
Earlier logs of the same front without the per-biome table or with a stateful biome resolver stay in `logs/gate/` (they cannot be removed): `20261115-062131-...`,
`20261115-062206-...`, `20261115-062325-surface-card-proof.txt` and `20261115-062454-surface-card-proof-final.txt` (superseded by `-final2`); the first gate run, the one with the stateful resolver, was not logged
(124 different, see 1.8).

### 6.1 Card proof (`logs/gate/20261115-062541-surface-card-proof-final2.txt` is the last; command as INDEX 1.8, assembly only)

`src/card/dp/surface.c` with `-DKNCV_CARD`: 0 diagnostics; 2,038 assembly lines; x87 instructions 0; calls: 12, all to functions of the file (`check_tree` 5,
`eval_cond` 2, `eval_rule` 2, `zoom_biome` 3), none to `mc_gather16`, `memcpy` or `memset`; vector instructions 15, all in `zoom_biome` (`vmovaps` 7, `vaddpd` 5, `vmulpd` 3). The rest is scalar integer code (the 64-bit
integer operations of the random and the LCG are scalar, as the brief allows). Not proven: execution on the card, and the stack use of the recursion (depth about 20).

## 7. Not done, failed, or open

1. No 16 lane (columns on masks) form of the evaluator: the analysis of 4.2 says where it wins, the scalar interpreter is what is proven. Expected: a first vector
   version; happened: only the scalar reference. Reason: the bit-exact reference and the harness, the stored-biome fault and the vein volume fault took the time.
2. The card never ran the program (rule 3): speed on the card, stack depth of the recursion and the 64-bit integer code on the in-order core are unmeasured.
3. Presets other than the overworld are not gated: large_biomes and amplified share the tree and the noise, but the harness builds only `OVERWORLD`; nether, end, caves and
   floating_islands have other minY, height, default block and sea level (the program carries them in PARAMS) and were not run.
4. `OCEAN_FLOOR_WG` is not mirrored or compared (the game updates it during the stage; its predicate is blocksMotion). Only `WORLD_SURFACE_WG` is, because the stage reads it.
   The post-processing marks of placed fluids (swamp water, frozen ocean holes), the section counters and light flags that `setBlockState` maintains are outputs the program does not
   yet produce (the bitset of 4.3 is designed, not written).
5. The 3D noise path (sulfur caves) is gated on 29 chunks that carry 3D tables (20 on the first seed, 9 on the second; 12 of them were picked as sulfur cave centres, the others
   have a sulfur cave quart in their grid). The host fills a full 9 x 98,304 B table for such chunks: a design for the card would instead sample 3D noise only at blocks of that biome.
6. Host cost: the CHUNK tables cost more than the stage they feed (4.4). That is a finding, not a defect of the program, but it means the front alone does not reduce host CPU.
7. The gate takes the game's stored biomes from `doCreateBiomes` without blending and without structures (`Beardifier.EMPTY`). A world with blending (old chunks) or structure
   beards is not covered. The real game's BiomeManager reads a `WorldGenRegion`; the harness's 3 x 3 area map is the same data source (stored chunk biomes) but not the same object.
8. The 3D `sulfur_caves` biome appears in this game version only; nothing was checked about whether the real server feeds `possibleBiomes` with a smaller set (it must not change a result, 1.1).

## 8. Final report

Files built (all inside the front's own paths):
- `src/card/dp/surface.h` (125 lines), `src/card/dp/surface.c` (512), `src/card/dp/surface_replay.c` (115, host gate program).
- `mod/src/main/java/io/github/lasimeri/phioffload/dp/surface/SurfaceTables.java` (580), `SurfaceLayout.java` (89, generated).
- `out/harness/surface/`: `env.sh`, `genlayout.sh`, `diagram.sh`, `flt.sh`, `stats.c`, `src/{Census,SurfaceHarness,SurfaceGate,VeinProbe,Probe1,Probe2,ColProbe,ZoomProbe,ZoomProbe2,IdName}.java`,
  `ref/` (javap dumps), `data/` (gate data, 285 MB per large file, regenerable), `classes/`, `run/`, `stray/` (files my first javap loop misnamed; moved, not deleted).
- `docs/fronts/surface.md` (this file), `docs/fronts/surface-census.txt`; logs listed above.

Gates: section 6. Compared 25,559,040 + 8,454,144 blocks and 66,560 + 22,016 heightmap columns, 0 different, controls reported, card assembly clean (x87 0, vector 15, calls only inside the file).

Share of the rule tree covered by the evaluator: 469 of 469 flattened overworld nodes (100%), 15 of 15 node classes used by any preset (TemperatureCondition is in none).
The extension columns (eroded badlands, frozen ocean) run in the host build only; on the card they end the run with an error code.

Needs changed in shared files (the coordinator owns them; none is blocking):
1. `docs/INDEX.md`: list the new files; note in 1.8 that `NoiseBasedChunkGenerator.buildSurface` is also where `markPosForPostProcessing` and both WG heightmap updates happen.
2. `out/harness/boot/Boot.java`: its "what it does not give" can now say: a ProtoChunk needs a palette factory whose default block state is AIR; the climate resolver of
   `BiomeSource.createUncachedResolver` is stateful and must not stand for stored biomes (use `ChunkGenerator.doCreateBiomes`, status BIOMES). `SurfaceHarness` is the ready recipe.
3. `mcdensity.h`: a per-chunk program kind is not described (this front's `dp_surface_check`/`dp_surface_run` differ from `dp_kernel`); the coordinator must give the surface a request kind and decide
   who produces the vein thresholds, the 2D noise values and the biome grid.
4. `kncv.h`: nothing required. A 64-bit integer vector add, shift and rotate would let the positional random run 16 lanes wide; today it is scalar.

## 9. Design diagram

```
╔═ HOST: JVM, the mod (Ryzen 7 5800X), per chunk after doFill, before buildSurface ════════════════╗
║ ┌─ SurfaceTables.chunk(): game objects -> CHUNK block (mean 704,722 B; PARAMS 56,960 B once) ──┐ ║
║ │ biome grid 6 x 98 x 6 u8 = 3,528 B from stored chunk biomes             5.2 ms (harness)     │ ║
║ │ per column int32: depth, minSurface, 2 secondary terms, band offset       1.1 to 1.3 ms      │ ║
║ │ 2D noise bits 34 x 256 B; 3D bits 9 x 98,304 B in 20 of 260 chunks        0 to 2.9 ms mean   │ ║
║ │ vein thresholds 2 x 2 x 256 x 128 x 4 B = 524,288 B (density volumes)     2.4 to 3.1 ms      │ ║
║ │ game heightmap int32[256], extension noise floats, melt flags                                │ ║
║ └──────────────────────────────────────────────────────────────────────────────────────────────┘ ║
║ ┌─ stays on the host for good ─────────────────────────────────────────────────────────────────┐ ║
║ │ eroded badlands and frozen ocean columns: host_eroded, host_frozen (ceil, floor)             │ ║
║ │ post-processing marks of placed fluids; section counters; OCEAN_FLOOR_WG (kind 50 front)     │ ║
║ └──────────────────────────────────────────────────────────────────────────────────────────────┘ ║
╚══════════════════════════════════════════════════════════════════════════════════════════════════╝
        │                                                                                           
        ▼ PARAMS once; per chunk CHUNK + blocks u16[98,304] = 196,608 B (link 0.76 to 1.2 GB/s)     
╔═ CARD: Xeon Phi 7120A, one chunk on one of 120 threads (card assembly: x87 0, vector 15) ════════╗
║ ┌─ dp_surface_check -> dp_surface_run: 256 columns, x outer, z inner, top-down ────────────────┐ ║
║ │ heightmap mirror -> gradient x,z -> stone depth above and below, water height                │ ║
║ │ rule tree 469 nodes, 15.5 visited a block; 83.4% of blocks end at bedrock, veins, deepslate  │ ║
║ │ zoom_biome: BiomeManager.getBiome on 8 float64 lanes (v8d + - * , argmin on bit patterns)    │ ║
║ │ Xoroshiro128++ at(x,y,z): scalar 64-bit integers (bedrock, deepslate, ore veins)             │ ║
║ └──────────────────────────────────────────────────────────────────────────────────────────────┘ ║
╚══════════════════════════════════════════════════════════════════════════════════════════════════╝
        │                                                                                           
        ▼ reply: blocks u16 rewritten in place, heightmap int32[256], code 0 or DPS_E_*             
╔═ GATE (host only): the real game stage on the same chunk, block for block ═══════════════════════╗
║ doFill + private buildSurface by reflection: 25,559,040 blocks compared, 0 different             ║
╚══════════════════════════════════════════════════════════════════════════════════════════════════╝
```
