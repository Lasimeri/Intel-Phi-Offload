# Front aquifer: Aquifer.computeSubstance as a batch over a chunk

Everything below was read with `javap -p -c -constants -cp "$HOME/.minecraft/versions/26.3/26.3.jar" '<class>'`
(dumps kept in `out/harness/aquifer/dump/`). Types are the bytecode's: int (i), long (l), float (f), double (d).
Differences from the Minecraft versions the community documents are real (this 26.3 passes the density as a double,
has `skipSamplingAboveY` ahead of the lava test, uses `Mth.floor(float)` = `(int) Math.floor((double) f)`, reads every
sampler through `DensitySampler$Bound.sampleValue`); this file is the authority for 26.3 only.

## 1. Where the decision sits

`NoiseChunk(RandomState, Beardifier, NoiseGeneratorSettings, Aquifer$FluidPicker, Blender, DensityVolume)` builds the aquifer:
if `settings.aquifers()` is present, `Aquifer$Config.create(cachingSamplers, state.getOrCreateRandomFactory("minecraft:aquifer"), volume, picker)`
gives a `NoiseBasedAquifer`; otherwise `Aquifer.createDisabled(picker)`. `cachingSamplers` is
`RandomState.samplersWithContext(SamplerContext with enableCaches)`: the aquifer reads its six functions through
`DensitySamplerSet.get(function)` into `DensitySampler$Bound` records (sampler plus context).

`NoiseBasedChunkGenerator.createFluidPicker(settings)` (static, private) is the global picker, a function of y only:
`lava = FluidStatus(-54, LAVA)`, `sea = FluidStatus(settings.seaLevel(), settings.defaultFluid())`,
`computeFluid(x, y, z) = y < min(-54, seaLevel) ? lava : sea` (a `DEBUG_DISABLE_FLUID_GENERATION` constant, false in play, returns an air status first).
`FluidStatus.at(y) = y < fluidLevel ? fluidType : AIR`. Equality of two FluidStatus is the record's: same level and same type
(types here are always default block states, so "same type" is "same class").

`doFill` (private) per chunk: `finalDensity` once over the volume (`sampleVolume`, floats), then loops
`z` outer, `x`, `y` from `sizeY - 1` down to 0 and per block
`state = aquifer.computeSubstance(blockX, blockY, blockZ, (double) density[index])`; null becomes `settings.defaultBlock()`;
`debugPreliminarySurfaceLevel` (DEBUG_AQUIFERS only); AIR is skipped; otherwise `setBlockState`, two `Heightmap.update`,
and `if (aquifer.shouldScheduleFluidUpdate() && !state.getFluidState().isEmpty()) chunk.markPosForPostProcessing(pos)`.
The flag is read after the call for the same block only, so the output of the batch is the pair (class, flag) per block.

## 2. The decision, as pseudocode with exact types

`computeSubstance(int x, int y, int z, double density)`; helper names are the game's. Constants first.

```
X_SPACING = 16 (shift 4)  Y_SPACING = 12  Z_SPACING = 16     X_RANGE = 10  Y_RANGE = 9  Z_RANGE = 10
SAMPLE_OFFSET = (-5, +1, -5)   cell loop dx in 0..1, dy in -1..1, dz in 0..1 (outer to inner)
FLOWING_UPDATE_SIMULARITY (double) = similarity(square(10), square(12)) = 1.0 - (double)(144 - 100) / 25.0   (= -0.76)
gridX(i) = i >> 4   gridY(i) = Math.floorDiv(i, 12)   gridZ(i) = i >> 4
fromGridX(g, o) = (g << 4) + o   fromGridY(g, o) = g * 12 + o   fromGridZ(g, o) = (g << 4) + o
similarity(int a, int b) (double) = 1.0 - (double)(b - a) / 25.0                 // int subtract, i2d, ddiv, dsub
```

Constructor state (all int): `minGridX = gridX(minBlockX - 5)`, `gridSizeX = gridX(maxBlockX - 5) + 1 - minGridX + 1`;
`minGridY = gridY(minBlockY + 1) - 1`, `maxGridY = gridY(maxBlockY + 1) + 1`; `minGridZ`, `gridSizeZ` as X;
cache arrays `aquiferCache[FluidStatus]` and `aquiferLocationCache[long]` of `gridSizeX * gridSizeY * gridSizeZ`
(location cache filled with `Long.MAX_VALUE` = empty); `getIndex(gx, gy, gz) = ((gy - minGridY) * gridSizeZ + (gz - minGridZ)) * gridSizeX + (gx - minGridX)`.
`skipSamplingAboveY = fromGridY(gridY(adjust(maxSurfaceLevel(fromGridX(minGridX,0), fromGridZ(minGridZ,0), fromGridX(maxGridX,9), fromGridZ(maxGridZ,9))) + 12) + 1, 11) - 1`,
`adjustSurfaceLevel(s) = s + 8`.

```
computeSubstance(x, y, z, density):                                   // density is (double) of a float
  if density > 0.0: schedule = false; return null                    // class 0
  g = globalPicker.computeFluid(x, y, z)
  if y > skipSamplingAboveY: schedule = false; return g.at(y)
  if g.at(y) is LAVA: schedule = false; return LAVA                  // not DEBUG_DISABLE_FLUID_GENERATION
  gx = gridX(x - 5); gy = gridY(y + 1); gz = gridZ(z - 5)
  d1..d4 = Integer.MAX_VALUE; k1..k4 = 0                             // the four nearest cells, sorted
  for dx in 0..1: for dy in -1..1: for dz in 0..1:
      i = getIndex(gx + dx, gy + dy, gz + dz)
      loc = aquiferLocationCache[i]  (if empty: r = factory.at(gx+dx, gy+dy, gz+dz);
              loc = BlockPos.asLong(fromGridX(gx+dx, r.nextInt(10)), fromGridY(gy+dy, r.nextInt(9)), fromGridZ(gz+dz, r.nextInt(10))); store)
      ex = getX(loc) - x; ey = getY(loc) - y; ez = getZ(loc) - z;  dist = ex*ex + ey*ey + ez*ez        // int, wraps
      if d1 >= dist: (d4,k4)=(d3,k3); (d3,k3)=(d2,k2); (d2,k2)=(d1,k1); (d1,k1)=(dist,i)
      elif d2 >= dist: (d4,k4)=(d3,k3); (d3,k3)=(d2,k2); (d2,k2)=(dist,i)
      elif d3 >= dist: (d4,k4)=(d3,k3); (d3,k3)=(dist,i)
      elif d4 >= dist: (d4,k4)=(dist,i)
  s1 = getAquiferStatus(k1)                                          // computeFluid of the cell's centre, cached
  sim12 = similarity(d1, d2);  at1 = s1.at(y)                       // DEBUG_DISABLE: air
  if sim12 <= 0.0:
      schedule = (sim12 >= FLOWING) ? !s1.equals(getAquiferStatus(k2)) : false;  return at1
  if at1 is WATER and globalPicker.computeFluid(x, y-1, z).at(y-1) is LAVA: schedule = true; return at1
  mut = NaN                                                          // MutableDouble, the barrier cache of THIS call
  s2 = status(k2)
  p12 = sim12 * calculatePressure(x, y, z, mut, s1, s2)
  if density + p12 > 0.0: schedule = false; return null
  s3 = status(k3); sim13 = similarity(d1, d3)
  if sim13 > 0.0:  p13 = (sim12 * sim13) * calculatePressure(.., mut, s1, s3);  if density + p13 > 0.0: schedule = false; return null
  sim23 = similarity(d2, d3)
  if sim23 > 0.0:  p23 = (sim12 * sim23) * calculatePressure(.., mut, s2, s3);  if density + p23 > 0.0: schedule = false; return null
  bl1 = !s1.equals(s2);  bl2 = sim23 >= FLOWING && !s2.equals(s3);  bl3 = sim13 >= FLOWING && !s1.equals(s3)
  if bl1 || bl2 || bl3: schedule = true
  else schedule = sim13 >= FLOWING && similarity(d1, d4) >= FLOWING && !s1.equals(status(k4))
  return at1
```

`calculatePressure(x, y, z, mut, sa, sb)` (double):

```
a = sa.at(y); b = sb.at(y)
if (a is LAVA and b is WATER) or (a is WATER and b is LAVA): return 2.0
d = Math.abs(sa.level - sb.level)  (int);  if d == 0: return 0.0
half = 0.5 * (double)(sa.level + sb.level)         // int add, i2d
o = (double) y + 0.5 - half
q = (double) d / 2.0 - Math.abs(o)
if o > 0.0: v = 0.0 + q;  p = v > 0.0 ? v / 1.5 : v / 2.5
else:       v = 3.0 + q;  p = v > 0.0 ? v / 3.0 : v / 10.0
if p < -2.0 or p > 2.0: barrier = 0.0                  // NOT a zero result: the return below still adds p
else: if isNaN(mut): mut = (double) barrierNoise.sampleValue(x, y, z); barrier = mut
return 2.0 * (barrier + p)
```

Cell status, `getAquiferStatus(i)` caches `computeFluid(cx, cy, cz)` of the centre (int, int, int):

```
computeFluid(x, y, z):                                               // x, y, z = the cell centre
  g = globalPicker.computeFluid(x, y, z);  minSurface = Integer.MAX_VALUE;  i6 = y + 12;  i7 = y - 12;  bl8 = false
  for k in 0..12:   (ox, oz) = SURFACE_SAMPLING_OFFSETS_IN_CHUNKS[k] =
        (0,0) (-2,-1) (-1,-1) (0,-1) (1,-1) (-3,0) (-2,0) (-1,0) (1,0) (-2,1) (-1,1) (0,1) (1,1)
      bx = x + (ox << 4); bz = z + (oz << 4)
      surf = surfaceLevel(bx, bz);  adj = surf + 8
      bl17 = (ox == 0 and oz == 0)
      if bl17 and i7 > adj: return g
      bl18 = i6 > adj
      if bl18 or bl17:  gs = globalPicker.computeFluid(bx, adj, bz)
                        if not gs.at(adj).isAir(): { if bl17: bl8 = true;  if bl18: return gs }
      minSurface = Math.min(minSurface, surf)
  level = computeSurfaceLevel(x, y, z, g, minSurface, bl8)
  return FluidStatus(level, computeFluidType(x, y, z, g, level))

computeSurfaceLevel(x, y, z, g, minSurface, bl):
  if (double) exclusion.sampleValue(x, y, z) > 0.0:  d7 = d9 = -1.0
  else: i11 = (minSurface + 8) - y
        d13 = bl ? Mth.clampedMap((double) i11, 0.0, 64.0, 1.0, 0.0) : 0.0
        d15 = Mth.clamp((double) floodedness.sampleValue(x, y, z), -1.0, 1.0)
        d17 = Mth.map(d13, 1.0, 0.0, -0.3, 0.8);  d19 = Mth.map(d13, 1.0, 0.0, -0.8, 0.4)
        d7 = d15 - d19;  d9 = d15 - d17
  if d9 > 0.0: return g.level
  if d7 > 0.0: return computeRandomizedFluidSurfaceLevel(x, y, z, minSurface)
  return DimensionType.WAY_BELOW_MIN_Y

computeRandomizedFluidSurfaceLevel(x, y, z, minSurface):
  gx = floorDiv(x, 16); gy = floorDiv(y, 40); gz = floorDiv(z, 16);  base = gy * 40 + 20
  d12 = (double)( spread.sampleValue(gx, gy, gz) * 10.0f )          // float multiply, then f2d; sampled at the COARSE coordinates
  return Math.min(minSurface, base + Mth.quantize(d12, 3))          // quantize(d, n) = floor(d / (double) n) * n (int multiply)

computeFluidType(x, y, z, g, level):
  t = g.fluidType
  if level <= -10 and level != WAY_BELOW_MIN_Y and g.fluidType != LAVA.defaultBlockState():
      if Math.abs((double) lava.sampleValue(floorDiv(x, 64), floorDiv(y, 40), floorDiv(z, 64))) > 0.3: t = LAVA
  return t

surfaceLevel(x, z):  qx = QuartPos.toBlock(QuartPos.fromBlock(x)) = (x >> 2) << 2 (same for z)
  surfaceLevelCache.computeIfAbsent(ChunkPos.pack(qx, qz), k -> Mth.floor(surfaceLevelSampler.sampleValue(qx, 0, qz)))
maxSurfaceLevel(x0, z0, x1, z1) (constructor only): a DensityVolume of (qx1-qx0+1, 1, qz1-qz0+1) at (toBlock(qx0), 0, toBlock(qz0)), step (4,1,4),
  surfaceLevelSampler.sampleVolume(volume); every value goes through Mth.floor(float) into surfaceLevelCache (key ChunkPos.pack of the block x, z) and the maximum is returned.
```

Mth helpers (26.3): `inverseLerp(x,a,b) = (x - a) / (b - a)`, `lerp(t,a,b) = a + t * (b - a)`, `clampedLerp(t,a,b) = t<0 ? a : t>1 ? b : lerp`,
`map(x,a,b,c,d) = lerp(inverseLerp(x,a,b),c,d)`, `clampedMap(x,a,b,c,d) = clampedLerp(inverseLerp(x,a,b),c,d)`,
`clamp(x,lo,hi) = x < lo ? lo : Math.min(x, hi)`, `floor(float f) = (int) Math.floor((double) f)`.

Positional random (all integer, no float):

```
Mth.getSeed(x, y, z): l = (long)(x * 3129871)  ^  ((long) z * 116129781L)  ^  (long) y        // x * 3129871 is an INT multiply (wraps), then widened
                      l = l * l * 42317861L + l * 11L;   return l >> 16                          // arithmetic shift
XoroshiroPositionalRandomFactory(seedLo, seedHi).at(x,y,z) = new XoroshiroRandomSource(getSeed(x,y,z) ^ seedLo, seedHi)
Xoroshiro128PlusPlus(lo, hi): if (lo | hi) == 0: lo = -7046029254386353131, hi = 7640891576956012809
  nextLong: r = rotl(lo + hi, 17) + lo;  hi ^= lo;  lo' = rotl(lo, 49) ^ hi ^ (hi << 21);  hi' = rotl(hi, 28)
  nextInt() = (int) nextLong()
  nextInt(bound) = Lemire: m = (nextInt() as unsigned) * bound; low = m & 0xFFFFFFFF;
      if low < bound: threshold = remainderUnsigned(-bound, bound); while low < threshold: redraw;  return (int)(m >>> 32)
LegacyPositionalRandomFactory(seed).at(x,y,z) = new LegacyRandomSource(getSeed(x,y,z) ^ seed)    // used when settings.useLegacyRandomSource(); no vanilla preset sets it
  setSeed(s) = (s ^ 25214903917) & (2^48 - 1);  next(bits): s = (s * 25214903917 + 11) & (2^48 - 1); return (int)(s >>> (48 - bits))
  nextInt(bound) (BitRandomSource): power of two: (int)((bound * (long) next(31)) >> 31); else loop bits = next(31); v = bits % bound; until bits - v + (bound-1) >= 0
The aquifer's factory = RandomState.random.fromHashOf("minecraft:aquifer").forkPositional(): seeds come from the state, not from this decision.
BlockPos.asLong / getX / getY / getZ: 26 bit x and z, 12 bit y, sign extended; centres never leave that range (the C hash replicates the round trip).
```

## 3. What is integer, float, double

| Part | Type |
| --- | --- |
| position hash, grid indices, cell centres, squared distances, the 4-nearest insertion, `similarity` numerator, level and y arithmetic, status equality | int / long (wrapping) |
| `density > 0.0`, `density + p > 0.0` | float widened to double, then double add and compare |
| the sampler values (barrier, floodedness, spread, lava, exclusion, surface) | float32 results of `sampleValue`; barrier, flood, exclusion, lava go to double at once; spread is multiplied by the float `10.0f` first; surface goes through `Mth.floor(float)` to int |
| `similarity`, `calculatePressure`, `Mth.map` and friends, `quantize` | double (with divisions) |

## 4. Samplers read, where, how often, and what is cached

| Sampler | Form | Point | Times per chunk |
| --- | --- | --- | --- |
| barrier noise | `sampleValue(x, y, z)` | the block asked about, lazily, once per `computeSubstance` call that reaches a pressure with p in [-2, 2] (the value is cached per call in `mut`, not across calls) | data dependent, at most once per block of the volume; table form: `sampleVolume` over the chunk volume |
| exclusion | `sampleValue(cx, cy, cz)` | the centre of a cell | once per cell whose `computeFluid` does not return early |
| floodedness | `sampleValue(cx, cy, cz)` | the centre of a cell | same |
| spread | `sampleValue(floorDiv(cx,16), floorDiv(cy,40), floorDiv(cz,16))` | coarse integer coordinates, NOT block coordinates | same, only when level reaches the randomized branch |
| lava | `sampleValue(floorDiv(cx,64), floorDiv(cy,40), floorDiv(cz,64))` | coarse | same, only when level <= -10 |
| surface level | constructor: one `sampleVolume` over the grid's quart columns (step 4); later `sampleValue(qx, 0, qz)` for columns outside it | quart aligned columns | 13 columns per cell, memoised in `surfaceLevelCache` |

Cells: `gsx * gsy * gsz` (3 x 3 x about 35 for a 384 block overworld chunk, 315 measured: see the log), so about 315 cells and at most 315 x (4 + 13) point samples a chunk.

State between calls: `aquiferLocationCache`, `aquiferCache`, `surfaceLevelCache` are memos of pure functions (centre of a cell, status of a cell,
surface level of a column). The only cross-call dependence is that a surface column inside the constructor's volume holds the VOLUME value while
one outside holds the POINT value; both are deterministic, so the answer for a block does NOT depend on the order in which blocks were asked.
`shouldScheduleFluidUpdate` is a field set by the last call, read right after it. Measured: a second pass in the reverse order on a fresh `NoiseChunk`
gave the same bytes (gate, "game order check"). Also measured: the barrier table from `sampleVolume` equals `sampleValue` bit for bit at 445,200 points a preset (gate).

## 5. Design

```
 host, per chunk                                         host (dp_aquifer_prepare, scalar double)     card or host (kernel)
 AquiferTables.build ------------------------------>   cells: centre by hash, status (level,type)    dp_aquifer_chunk(params, density, out)
   barrier volume (sampleVolume), 315 x 4 point          SoA arrays cx cy cz level type, ytab         16 blocks (one column run) a step, kncv
   samples, 13 x 315 surface columns, tables of          (about 315 cells; Java does the sampling)    out: 1 byte a block, class | 0x80 flag
   Java divisions (pressure p, similarity)
```

Why the split: the per-cell status is about 315 evaluations a chunk against 98,304 blocks, is dominated by noise point samples that only the host
(or a future point-sampler on the card) can supply, and uses double division and compares (no card form: `kncv.h` forbids both). The per-block
decision is where 7.6 % of the CPU goes, and it needs no division: every `ddiv` in it has an exact integer numerator and a small set of values:

* `similarity(a, b)` depends on the int `b - a` only; `> 0` exactly when `b - a < 25`, `>= FLOWING` exactly when `b - a <= 44` (same expression as the constant, division and subtraction are monotone); the value for `0..24` is a table (`off_sim`).
* `calculatePressure`'s `v` is a multiple of 0.5: with `s = 2y + 1 - (la + lb)` (int), `kq = |la - lb| - |s|`, `o > 0` exactly when `s > 0`, `v = kq / 2` (branch o > 0) or `v = (kq + 6) / 2`; `p` is a function of the int `kv = kq` or `kq + 6` and the branch, so Java builds `p[branch][kv]` with its own division (`off_p`) and the flag "inside [-2, 2]" (`off_in`). The table covers `kv` in [-kmax, kmax], `kmax = 2 * (sy + 512) + 16` rounded to 16; a block whose `kv` falls outside gets the output bit 0x40 (UNRESOLVED), never a wrong class silently. With `la = WAY_BELOW_MIN_Y` the large terms cancel (`kq = 2 la' - 2y - 1` for the other level `la'`), so the table range holds.
* The double arithmetic left is `density + (simA * simB) * (2.0 * (b + p))` with `+` and `*` only (v8d lanes), and the sign test `x > 0.0`, done on the bits of the double (high dword sign clear, remaining 63 bits not all zero). NaN density or barrier become -infinity (every use is `x > 0`, false for NaN and for -inf); a float denormal density or barrier becomes a signed zero (it cannot change a decision: a nonzero `p` term is at least 1e-9, a zero one leaves `x = density <= 0`; the exception, a barrier below 1e-38 with p exactly 0, is a measure-zero input, stated, not proven by the gate).

## 6. Files

| File | Role |
| --- | --- |
| `src/card/dp/aquifer.h` | params block, output byte format, entry points |
| `src/card/dp/aquifer.c` | `dp_aquifer_check`, `dp_aquifer_chunk`: the kernel, kncv vectors only, one source for host and card |
| `src/card/dp/aquifer_host.c` | host only: position hash, per-cell status (`dp_aquifer_prepare`), scalar reference `dp_aquifer_chunk_ref` |
| `mod/src/main/java/io/github/lasimeri/phioffload/dp/aquifer/AquiferTables.java` | fills the block from the game's objects |
| `mod/src/main/java/io/github/lasimeri/phioffload/dp/aquifer/AquiferLayout.java` | generated from the C struct offsets by `out/harness/aquifer/genlayout.c` |
| `out/harness/aquifer/Gate.java`, `run-gate.sh` | the gates |

## 7. What has no card form, and the plan

* `dp_aquifer_prepare` (aquifer_host.c) turns the sampled values of the roughly 315 cells of a chunk into fluid statuses with scalar double arithmetic,
  real divisions and double compares. It is host only and fenced by `#error` against the card build. Cost: about 315 cells against 98,304 blocks, so it is
  not the part that matters, but the sampler values it consumes (315 x 4 point samples, 315 x 13 surface columns) are host work today.
  Plan for a card form: put the 315 cells in lanes of v8d; the divisions all vanish (`/ 64.0` and `inverseLerp(.., 1.0, 0.0)` are exact scalings by a power of two and by -1;
  `floor(d12 / 3.0)` with `d12` a float widened is `k` with `3k <= d12 < 3k + 3`, which is a pair of exact compares because a float is never within a double ulp of a multiple of 3
  without being it); the double compares use the bit test of `dpos_pair` in aquifer.c; `Mth.clamp` and `Math.min` become integer-bit selects; the 13-column loop is a lane loop with early exits as masks.
* The barrier table (`off_barrier`, float[16 x H x 16], 393,216 bytes for H = 384, 76 % of the 519 KB block) is the barrier noise over the chunk volume. It should be produced on the card by the
  density-program front (a `noise` operation over the same volume the density uses), not shipped; the gate shows the volume form equals the point form bit for bit (445,200 points a preset).
* The sampler values of the cells (exclusion, floodedness, spread, lava, surface level) are point samples. They have no card form until a point-sampler exists there.
* `dp_aquifer_chunk` has the signature `(params, density, out bytes)`, not `dp_kernel` of mcdensity.h (the output is one byte a block, not a float register). The coordinator maps it onto a request kind.

## 8. Final report

Files built (all inside the front's paths): `src/card/dp/aquifer.h`, `aquifer.c`, `aquifer_host.c`; `mod/src/main/java/io/github/lasimeri/phioffload/dp/aquifer/AquiferTables.java`,
`AquiferLayout.java` (generated by `out/harness/aquifer/genlayout.c`); `out/harness/aquifer/Gate.java`, `run-gate.sh`, `genlayout.c`, `libaquifer.so`, `aquifer-card.s`, `dump/` (javap output);
this file. Zero diagnostics: C with `clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off`, Java with `-Xlint:all,-restricted -Werror` (the restricted-method lint of `java.lang.foreign` is off, the JVM runs with `--enable-native-access=ALL-UNNAMED`).

Gates (command `out/harness/aquifer/run-gate.sh 240 <log> [seed]`; every JVM through `flock out/harness/run.lock`, `-Xmx1g`, run from `out/harness/aquifer/run/`). 240 chunks a preset: 64 around the origin (-4..3), 40 within 100 chunks, 50 at 1,000 to 1,800,000 chunks (both signs), 40 in the negative quadrant (-60000..-1), 46 anywhere to 1,800,000. The game's side is `NoiseChunk.aquifer().computeSubstance` and `shouldScheduleFluidUpdate()` in doFill's order (z, x, y descending), density from `finalDensity` by the game's own sampler.

| Preset | Aquifer | Blocks compared | Different, reference | Different, kernel | Unresolved | Classes default / air / water / lava | Fluid-update flags (game = kernel) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| overworld | yes | 23,592,960 | 0 | 0 | 0 | 7,445,571 / 15,710,515 / 431,137 / 5,737 | 111,218 |
| large_biomes | yes | 23,592,960 | 0 | 0 | 0 | 7,194,680 / 15,775,743 / 617,645 / 4,892 | 90,863 |
| amplified | yes | 23,592,960 | 0 | 0 | 0 | 8,055,084 / 15,005,192 / 530,352 / 2,332 | 22,356 |
| nether | no | 7,864,320 | 0 | 0 | 0 | 4,809,560 / 2,701,748 / 0 / 353,012 | 0 |
| end | no | 7,864,320 | 0 | 0 | 0 | 1,054,110 / 6,810,210 / 0 / 0 | 0 |
| caves | no | 11,796,480 | 0 | 0 | 0 | 6,393,328 / 2,701,748 / 2,701,404 / 0 | 0 |
| floating_islands | no | 15,728,640 | 0 | 0 | 0 | 4,010,186 / 11,718,454 / 0 / 0 | 0 |

Log of that run (seed 20261115): `logs/gate/20261115-061207-aquifer-gate-240.txt`, PASS. Second run, same chunks, seed 987654321: `logs/gate/20261115-061403-aquifer-gate-240-seed987654321.txt`, PASS, also 0 different everywhere
(overworld classes 7,551,750 / 15,674,261 / 363,320 / 3,629; large_biomes 6,950,366 / 15,867,453 / 770,952 / 4,189; amplified 8,487,788 / 14,597,375 / 504,618 / 3,179). Earlier logs
`20261115-060609`, `-060722`, `-060847` in the same directory are superseded runs of the same gate from before its control and chunk-choice fixes (their control lines reported NOT REPORTED); they are not evidence of anything else, and were not deleted.

Other measured lines in the same logs, per aquifer preset: cell centres from the C hash against the game's random factory 75,600 compared, 0 different; barrier table (`sampleVolume`) against `sampleValue` 445,200 points, 0 different;
order independence of the game itself 5,898,240 blocks (a reverse-order pass on a fresh NoiseChunk, every fourth chunk), 0 different. Position hash alone (`dp_aquifer_center` against `PositionalRandomFactory.at` plus `nextInt`, xoroshiro and legacy source, 400,000 positions each, grid coordinates to 2.1e9): 800,000 compared, 0 different.
The legacy random path is proven by that unit gate only (no vanilla preset uses it, so no chunk gate reaches it).

Controls (same logs, "control" lines): a cell's floodedness sample raised by 0.7 gave 177 (overworld), 6 (large_biomes) and 478 (amplified) different blocks in the reference and the same number in the kernel; one barrier table entry set to -500.0 gave 1 different block in the reference and 1 in the kernel
(overworld entry 127 of chunk -30634 -59787, large_biomes entry 82, amplified entry 76073); for the presets without aquifer, `sea_level + 400` and the other fluid type gave 3,286 (nether), 32,768 (end), 15,473 (caves), 31,091 (floating_islands) different blocks, in reference and kernel alike; the unperturbed run of that chunk differed in 0. All REPORTED.

Card assembly (`logs/gate/20261115-061607-aquifer-card-asm.txt`, command of INDEX 1.8 on `src/card/dp/aquifer.c`): compiler diagnostics none; x87 instructions 0; scalar SSE float instructions 0; calls 35, all `mc_gather16`; vector instructions: vmovaps 352, vpbroadcastd 102, vpblendmd 59, vpcmpltd 35, vpcmpeqd 25, vpandd 18, vpord 17, vpaddd 16, vpsllvd 15, vpsubd 13, vaddpd 6, vmulpd 4, vpmaxsd 5, vpminsd 4, vpmulld 4, vpsrlvd 4, vpxord 3, vcmpltps 1; 2,004 assembly lines.

```
╔════════════════════ host: JVM and C (the gate loads libaquifer.so, clang) ═════════════════════╗
║  ┌────────────────────────────┐  density float32[16 x H x 16]  ┌─────────────────────────┐     ║
║  │ doFill: finalDensity       │ ──────────────────────────────▶│ Gate.java: the game's   │     ║
║  │ sampleVolume (the game)    │                                │ bytes, doFill order     │     ║
║  └────────────────────────────┘                                └─────────────────────────┘     ║
║  ┌────────────────────────────┐  params block 519 KB (H = 384): barrier float[16 x H x 16],    ║
║  │ AquiferTables.build (Java) │  315 cells x 17 samples, pressure tables 87 KB, sim[25], ytab  ║
║  └─────────────┬──────────────┘                                                                ║
║                ▼                                                                               ║
║  ┌────────────────────────────┐                                                                ║
║  │ dp_aquifer_prepare (HOST)  │  cells: hash centre, status (level, type), SoA arrays          ║
║  │ scalar double, 315 cells   │  no card form (plan in section 7)                              ║
║  └─────────────┬──────────────┘                                                                ║
║                ▼  params + density in, one byte a block out                                    ║
╚════════════════════════════════════════════════════════════════════════════════════════════════╝
╔═══════════════════ card 7120A: assembly proof only, never run by this front ═══════════════════╗
║  ┌────────────────────────────────────────────────────────────────────────────────────────┐    ║
║  │ dp_aquifer_chunk (aquifer.c, kncv.h): 16 blocks of one column a step                   │    ║
║  │ density > 0 | 12 cells, 4 nearest | similarity, pressure by table | x > 0 by v8d bits  │    ║
║  │ proof: 0 x87, 35 calls (mc_gather16 only), vpcmpltd 35, vpblendmd 59, vmulpd 4         │    ║
║  └────────────────────────────────────────────────────────────────────────────────────────┘    ║
╚════════════════════════════════════════════════════════════════════════════════════════════════╝
```

Not done, failed, or unverified (expected versus happened):

* Nothing was run on the card (rule 3). The card form is proven only as assembly. Semantics of the card instructions the kernel relies on that the host build cannot prove: bitcasts between v8d and v16i, `vpsllvd` / `vpsrlvd` as logical shifts on `v16u`, `vpmulld`, and `mc_gather16` used with eight-byte tables as dword pairs. The host build runs the same source with kncv.h's plain-C bodies; those bodies are what the 0-different counts prove, not the card's instructions.
* Cell stage (`dp_aquifer_prepare`) has no card form (section 7). It is the one host-only piece.
* Float denormals: the kernel flushes a float denormal density or barrier to a signed zero (the card's float unit does the same); the reference does not. The gate saw 0 unresolved and 0 different, but 23.6 million blocks a preset do not prove the absence of a denormal barrier; the argument that it cannot change a decision is in section 5 and has one stated exception (barrier below 1e-38 with p exactly 0).
* The kernel's cost was not measured (no card run, and the host build here has no AVX-512: a host timing says nothing about the card). Estimate only, labelled so: about 125 gathers per 16 blocks that reach the pressure path, none for solid groups.
* Unresolved bit (0x40): table range `kmax` is derived from the chunk's height; any block outside it is marked rather than guessed. Measured: 0 blocks in 228,065,280 (two seeds, all seven presets).
* Sampling is eager in `AquiferTables` (every sampler at every cell), the game's is lazy. Cheaper on the host side if made lazy; correctness is unchanged because the samplers are pure.
* `DEBUG_DISABLE_FLUID_GENERATION` and `DEBUG_AQUIFERS` (static debug flags, false in play) are not modelled.
* `AquiferTables` reads the random factory's seeds by reflection (`seedLo`, `seedHi`, `seed`, private fields): there is no public accessor. If the mod must avoid reflection, a mixin accessor is needed (the coordinator's file).

What I need changed in shared files: nothing is blocking. For the integration: (1) a request kind for stage 50 must carry `dp_aquifer_params` (about 519 KB for H = 384, of which 393 KB is the barrier volume that the density program front should leave on the card) and call `dp_aquifer_check`, then `dp_aquifer_chunk`;
(2) `mcdensity.h` has no type for a byte-output stage: `dp_aquifer_chunk(const struct dp_aquifer_params *, const float *density, uint8_t *out)` is the proposal; (3) `kncv.h` could add the helpers this front wrote locally (`dpos_pair`, `f2d`, pair-layout gathers) if another front needs double compares.
