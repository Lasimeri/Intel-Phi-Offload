# Front interp: cell interpolation, slices, gradients, distance, top surface, volume and caches

Decoded from the game's bytecode (`javap -p -c -constants -cp ~/.minecraft/versions/26.3/26.3.jar`, dumps in
`out/harness/interp/dump/`). Package `net.minecraft.world.level.levelgen.densityfunction`. Notation: `L(t, a, b)` is
`Mth.lerp(t, a, b)` = `a + t * (b - a)`, three float32 operations in that order (fsub, fmul, fadd, each rounded). Every
float is float32; `i2f` is the int to float conversion, round to nearest even.

## 1. DensityVolume (decoded: every method)

A record of nine ints: `sizeX, sizeY, sizeZ, minBlockX, minBlockY, minBlockZ, stepBlockX, stepBlockY, stepBlockZ`.
The constructor throws IllegalArgumentException unless every size and every step is at least 1; a short constructor sets all
steps to 1.

| Method | Arithmetic |
| --- | --- |
| `indexUnchecked(x, y, z)` | `y + (x + z * sizeX) * sizeY` (int, wraps) |
| `blockX(i)`, `blockY(i)`, `blockZ(i)` | `minBlock + i * stepBlock` |
| `maxBlockX()`, `Y`, `Z` | `minBlock + size * stepBlock - 1`. It is the last block the volume COVERS (the whole step of the last point), not the block of the last point |
| `size()` | `sizeX * sizeY * sizeZ` |
| `intersects(BoundingBox)` | `box.intersects(minX, minY, minZ, maxBlockX, maxBlockY, maxBlockZ)` |
| `containsBlockRelative(rx, ry, rz)` (private) | `rx, ry, rz >= 0`, `rx < sizeX * stepX` (likewise y, z), and `floorMod(r, step) == 0` on every axis |
| `indexOfBlock(x, y, z)` | `rx = x - minBlockX`, ...; with all steps 1: in range gives `indexUnchecked(rx, ry, rz)`; else `containsBlockRelative` then `indexUnchecked(floorDiv(rx, stepX), floorDiv(ry, stepY), floorDiv(rz, stepZ))`; not a lattice point gives `-1` (NO_BLOCK) |

`TilingMode` is a plain enum `CLAMP_TO_EDGE, REPEAT, MIRRORED_REPEAT` (serialized names); it only picks the gradient sampler
class in `GradientFunction.compileSampler` (below). Nothing to compute.

## 2. InterpolatedFunction$Sampler (`op`), the cell interpolation

Record `(input, cellSizeXz, cellSizeY, cellSizeXzInv, cellSizeYInv)`. Compiled by `InterpolatedFunction.compileSampler`
with `cellSizeXzInv = 1.0f / (float) cellSizeXz`, `cellSizeYInv = 1.0f / (float) cellSizeY` (a float division: for a cell size
that is not a power of two the inverse is rounded, and the volume path multiplies by it; the point path divides).
The cell pairs the real routers hold (read from the toString of every router function of the presets, gate log): overworld (16, 1) (chunk
surface level) and (4, 8); nether (4, 8); end (8, 4); the gate runs the chunk volumes of all three with these pairs.

### 2.1 `sampleVolume(ctx, buffer, volume)` dispatch

1. Passthrough: if `(stepX == cellXz || sizeX == 1) && (stepY == cellY || sizeY == 1) && (stepZ == cellXz || sizeZ == 1)`
   and `floorMod(minX, cellXz) == 0 && floorMod(minY, cellY) == 0 && floorMod(minZ, cellXz) == 0`, the game calls
   `input.sampleVolume(ctx, buffer, volume)` with the SAME volume and returns. The kernel copies its input register.
2. Else if any step is not 1: `sampleWithNonBlockStep`.
3. Else: `sampleWithBlockStep(volume)` (all steps 1).

### 2.2 `sampleWithNonBlockStep`

Builds the block volume `B = DensityVolume(sizeX * stepX, sizeY * stepY, sizeZ * stepZ, minX, minY, minZ, 1, 1, 1)`, runs
`sampleWithBlockStep(B)` into a scoped buffer, then for every lattice point `(x, y, z)` of the requested volume copies the
block value at `(x * stepX, y * stepY, z * stepZ)` (index `B.indexUnchecked`). So a stepped volume is computed at block
resolution; the chain of section 2.3 runs over every block y, and only the sampled ones are kept.

### 2.3 `sampleWithBlockStep(B)`, the corner volume and the fill

Cell indices: `minC = floorDiv(B.min, cell)`, `maxC = floorDiv(B.maxBlock, cell)` per axis (`Mth.floorDiv` = `Math.floorDiv`,
cell xz for x and z, cell y for y), `n = maxC - minC + 1`. The CORNER VOLUME (the game's input is asked for it, one call to
`input.sampleVolume`):

    size  = n            if floorMod(B.maxBlock, cell) == 0 else n + 1      (per axis)
    min   = minC * cell                                                      (cell aligned, at or below B.min)
    step  = (cellXz, cellY, cellXz)

The extra corner column exists only when the last block is not itself a cell corner. Every value of the corner volume is the
input at that block, so a corner value never depends on the bounds of the request (only which corners exist does).
Verified: for 2,128 volumes the gate asks the game's own sampler with a Stub child and compares the volume the Stub was asked
for with `dp_interp_cell_plan`: 0 different.

Loops (order matters for nothing but the clamps): `cz` over `n_z` cells, `cx` over `n_x`, `cy` over `n_y`. Per column pair
`(cx, cz)`: `x1 = min(cx + 1, sizeX_corner - 1)`, `z1 = min(cz + 1, sizeZ_corner - 1)`, and per `cy`,
`y1 = min(cy + 1, sizeY_corner - 1)`. The eight corner values are
`a = P(x, y, z), b = P(x1, y, z), c = P(x, y1, z), d = P(x1, y1, z), e = P(x, y, z1), f = P(x1, y, z1), g = P(x, y1, z1), h = P(x1, y1, z1)`
(P over the corner buffer, `y` is the previous cell's `y1`, nothing is recomputed). `fillCell(buf, B, corner, cx, cy, cz, a..h)`:

    ox = corner.blockX(cx) - B.minX ; oy = corner.blockY(cy) - B.minY ; oz = corner.blockZ(cz) - B.minZ   (cell origin relative to B; <= 0 only for the first cell)
    xlo = max(0, -ox)  ylo = max(0, -oy)  zlo = max(0, -oz)
    xhi = min(cellXz, B.sizeX - ox) - 1 ; yhi = min(cellY, B.sizeY - oy) - 1 ; zhi = min(cellXz, B.sizeZ - oz) - 1
    for z in zlo..zhi:
        tz  = (float) z * cellSizeXzInv                       (z is the offset inside the cell)
        l27 = L(tz, a, e) ; l28 = L(tz, c, g) ; l29 = L(tz, b, f) ; l30 = L(tz, d, h)
        for x in xlo..xhi:
            tx  = (float) x * cellSizeXzInv
            l34 = L(tx, l27, l29)                              (bottom plane)
            l35 = L(tx, l28, l30)                              (top plane)
            l36 = (l35 - l34) * cellSizeYInv                    (the step per block in y)
            v   = l34 + l36 * (float) ylo
            index = B.indexUnchecked(ox + x, oy + ylo, oz + z)
            for y in ylo..yhi:  buf[index++] = v ;  v = v + l36
    (no interior is shared: a block belongs to exactly one cell)

THE ACCUMULATION: the value at in-cell y is `v` after `y - ylo` repeated additions of `l36`, each rounded. A closed form
(`l34 + l36 * y`) differs in the last bit. The kernel therefore keeps the chain.

Dependence on the request bounds (measured, section 9): the value at a block depends on `B.minY` only through `ylo` of the first
cell: when `B.minY` is not a multiple of cellY, the points of the first (partial) cell start the chain at `ylo`, and so differ
from the same blocks asked in a volume that starts on the cell boundary. x and z bounds never change a value except by signed
zero of an edge cell (see section 9).

### 2.4 `sampleValue(ctx, x, y, z)` (the point form)

`mx = floorMod(x, cellXz)`, `my = floorMod(y, cellY)`, `mz = floorMod(z, cellXz)`. If all three are 0: `input.sampleValue(x, y, z)`.
Else asks `input.sampleVolume` over a 2 x 2 x 2 volume at `(x - mx, y - my, z - mz)` with steps `(cellXz, cellY, cellXz)` and returns

    Mth.lerp3(mx / cellXz, my / cellY, mz / cellXz, v000, v100, v010, v110, v001, v101, v011, v111)   (true float divisions: (float) m / (float) cell)
    lerp3(fx, fy, fz, ...) = L(fz, lerp2(fx, fy, v000, v100, v010, v110), lerp2(fx, fy, v001, v101, v011, v111))
    lerp2(fx, fy, p, q, r, s) = L(fy, L(fx, p, q), L(fx, r, s))

The point form is NOT the volume form: different fractions (division against multiplication by the rounded inverse) and no
chain. `dp_interp_value` is the kernel of the point form over the lattice of a volume (8 input registers, one per corner).

## 3. SliceFunction$XSampler, YSampler, ZSampler, XzSampler (`op`)

Records `(input, x)`, `(input, y)`, `(input, z)`, `(input, x, z)`. `sampleVolume` of the X form: if `sizeX == 1 && minX == x` the volume
goes to the input unchanged. Else the input is asked over `DensityVolume(1, sizeY, sizeZ, x, minY, minZ, stepX, stepY, stepZ)` and
`out[y + (x' + z * sizeX) * sizeY] = slice[y + z * sizeY]` (a copy of each slice column to every x). Y form: volume
`(sizeX, 1, sizeZ, minX, y, minZ, steps)`, `out(x, y', z) = slice(x, 0, z)` by `setRange` (a fill of one float over `sizeY`). Z form: volume
`(sizeX, sizeY, 1, minX, minY, z, steps)`, `out(x, y, z') = slice(x, y, 0)`. XZ form: volume `(1, sizeY, 1, x, minY, z, steps)`,
`out(x', y, z') = slice(0, y, 0)` (index `y + (x' + z' * sizeX) * sizeY`). Pure copies: bit exact by construction; the gate proves the
index mapping. `sampleValue` of each form is `input.sampleValue` with the sliced coordinate replaced.

## 4. GradientFunction samplers (`generator`)

`GradientFunction(axis, tiling, fromCoordinate, toCoordinate, fromValue, toValue)`, validated: `from != to`. `compileSampler`:
`range = to - from` (int), `factor = (toValue - fromValue) / (float) range` (float division), then by `TilingMode.ordinal`:
`ClampedSampler(axis, from, min(from, to), max(from, to), fromValue, factor)`, `RepeatSampler(axis, from, range, fromValue, factor)`,
`MirroredRepeatSampler(axis, from, range, fromValue, factor)`. All implement `GradientSampler`, whose static `sampleVolume` calls
`compute(int)` once per coordinate of the axis (`blockX(i)`, `blockY(i)`, `blockZ(i)`) and fills: X: `setRange(index(x, 0, z), sizeY, v)` for each
z; Y: `set(index(x, y, z), v)` for each (z, x); Z: `setRange(index(0, 0, z), sizeX * sizeY, v)`. `compute(c)`:

    clamped : fromValue + (float)(clamp(c, min, max) - from) * factor          clamp = min(max(c, min), max) (int)
    repeat  : fromValue + (float) floorMod(c - from, range) * factor
    mirrored: d = c - from ; q = floorDiv(d, range) ; r = d - q * range ; fromValue + (float)(q even ? r : range - r) * factor

(int wraps; `fromValue + (k * factor)`: multiply first, then add.) The values depend only on the axis coordinate, so a request over any
sub-volume is bit identical to the same blocks of a larger one.

## 5. DistanceToPointFunction$Sampler and DistanceMetric (`generator`)

`sampleVolume` calls `sampleValue(x', y', z')` for every point (z outer, x, y inner, index running). `sampleValue`:
`metric.compute((float)(px - x), (float)(py - y), (float)(pz - z))` (int subtraction, then i2f). `compute`: EUCLIDEAN
`Mth.length(dx, dy, dz)` = `Mth.sqrt(lengthSquared)` with `lengthSquared = dx*dx + dy*dy + dz*dz` (left to right) and
`Mth.sqrt(f) = (float) Math.sqrt((double) f)`; EUCLIDEAN_SQUARED `lengthSquared`; MANHATTAN `|dx| + |dy| + |dz|`;
CHEBYSHEV `max(max(|dx|, |dy|), |dz|)` (`Math.max` float). The (dx, dy) form is not reachable from this sampler.
`(float) Math.sqrt((double) f)` is the correctly rounded float square root (double rounding is innocuous for sqrt), so
the kernel implements an exact float sqrt (section 7).

## 6. FindTopSurfaceFunction$Sampler (`op`)

Record `(density, upperBound, lowerBound, cellHeight)`. `FindTopSurfaceFunction.compileSampler` returns
`new SliceFunction.YSampler(new Sampler(...), 0)`: the sampler is only ever asked over a volume with `sizeY == 1` (it throws
IllegalArgumentException otherwise). `sampleVolume`: `upperBound.sampleVolume` into the output buffer, then for every point,
in index order, `out[i] = (float) findSurfaceFrom(ctx, blockX, blockZ, out[i])`. `findSurfaceFrom(x, z, u)`:

    y = Mth.floor(u / (float) cellHeight) * cellHeight       Mth.floor(float) = (int) Math.floor((double) f); the float division is correctly rounded; NaN gives 0; saturates
    if (y <= lowerBound) return lowerBound
    while (y >= lowerBound) { if (density.sampleValue(ctx, x, y, z) > 0.0f) return y;  y -= cellHeight }
    return lowerBound

Dependence on other samplers: `density.sampleValue` is called at data dependent points, all with `y` a multiple of `cellHeight` and
`y >= lowerBound`: that set is a lattice (`first level = ceil(lowerBound / ch) * ch`, step `ch`), so the card kernel takes the density as a REGISTER over the
level volume (`dp_interp_top_plan`) instead of calling a sampler. Equal to the game exactly when the density's `sampleVolume` and
`sampleValue` agree at those points (true for every pointwise operation; NOT for a tree with an InterpolatedFunction, section 2.4).
A column that needs a level above the register gets NaN (never a guess); the flatten front must ask for levels up to
`floor(max of upperBound's range / ch) * ch`.

## 7. Kernel notes

* Float32 square root without a sqrt instruction (`sqrt_f` in `interp.c`): restoring digit recurrence over the 24-bit mantissa,
  26 steps, 16 lanes, rounding to nearest even from the guard bit and the remainder as sticky; subnormals scaled by 2^48 and back;
  zero, infinity, negative and NaN by masks. Proven over ALL 2^32 float patterns against the host's correctly rounded `sqrtf`
  (log `logs/gate/20261115-061541-interp-sqrt-exhaustive.txt`).
* The interpolation puts 16 consecutive x columns in the lanes (corner values by gather, fractions by int to float and one
  multiply), keeps the accumulated y chain in registers, and writes the y runs with int32 moves (the buffer's y is the contiguous
  axis, the card has no scatter and no unaligned vector store in `kncv.h`). Slices and gradients write whole registers when the
  destination is 64-byte aligned (`sizeY` a multiple of 16, as in the chunk volume) and int32 moves otherwise.
* Distance: the lane position tracker (section header of `interp.c`).
* FindTop: scalar integer code per column (the search is data dependent): `Mth.floor(u / ch)` is computed exactly from the bit
  pattern by an integer long division (`floor_quot`), the density test `d > 0.0f` by the bit pattern (`0 < bits <= 0x7F800000`), the
  result converted by one vector int to float.

## 8. Caches (documentation only)

**DensityFunctionCompiler.** `getSampler(f)` memoizes `rewrite(f).compileSampler(ctx)` per function in a ConcurrentHashMap
under a lock. `CacheFunction.compileSampler` throws "Cannot compile cache before it has been deduplicated": the rewrite rule
`DensityFunctionCompiler$1` replaces every `CacheFunction` by a `PreparedCache(id, range, domainAxes, cachingSampler)`.
`reuseOrPrepareCache(cf)` keys a map on `cf.input()` (function equality, a record), so structurally equal inputs share one
id; `prepareCache` takes `id = nextCacheId++` and builds `new CachingDensitySampler(id, rewrite(input).compileSampler(ctx))`.
`PreparedCache.compileSampler` returns that sampler.

**CachingDensitySampler(id, input)** forwards `sampleVolume` to `ctx.sampleVolumeCached(id, input, buffer, volume)` and
`sampleValue` to `ctx.sampleValueCached(id, input, x, y, z)`.

**SamplerContext.** `EMPTY_UNCACHED` (the one `Boot.sample` uses) has `cacheCells == null`: every cached call goes straight to
the input; there is no cache. A context built with `builder().enableCaches()` has an array of `CacheCell`, grown in steps of 16 on
demand, one cell per cache id: `CacheCell { DensityVolume volume; ScopedDensityBuffer buffer; long valueKey; float value = NaN }`.

* `sampleVolumeCached(id, input, buffer, volume)`: HIT if the cell's buffer exists and `volume.equals(cell.volume)` (all nine ints);
  else it closes the old buffer, stores `volume`, acquires a new buffer, evaluates `input.sampleVolume` into it. Either way
  `buffer.copyFrom(cell.buffer)` (sizes must match). KEY = the exact volume record; ONE entry per id (the last volume).
* `sampleValueCached(id, input, x, y, z)`: `key = BlockPos.asLong(x, y, z)`; HIT if `cell.valueKey == key && !isNaN(cell.value)`
  returns `cell.value`; else, if the cell holds a volume and buffer and `volume.indexOfBlock(x, y, z) != -1`, it returns the
  VOLUME buffer's value at that lattice point (without storing it); else `value = input.sampleValue(x, y, z)`, stores key and value.
* A NaN value is never a hit (it is recomputed every time); the initial `valueKey` 0 with value NaN is not a hit either.

**Can a cached result differ from a fresh evaluation?** Measured on the game (`logs/gate/20261115-061507-interp-final.txt`):
1. Volume form: a hit equals a fresh `sampleVolume` over the same volume bit for bit (10,240 compared, 0 different), because the key is the
   whole volume record and the child is deterministic. It is reused only for an equal volume, never for a smaller one inside it.
2. Value form: YES it can differ. With a volume cached, `sampleValue` returns the volume path's float; a fresh `sampleValue` of an
   InterpolatedFunction child uses the point path. Over the lattice points of one cached volume: 3,884 equal, 6,356 different (of 10,240).
3. The key packs `x, z` into 26 bits and `y` into 12 (`BlockPos.asLong`): `(5, 10, 7)` and `(5, 4106, 7)` share a key, and the cache
   answered with the value of the first for the second (wrong); the same for `x` and `x + 2^26`. The game's own coordinates stay inside
   the range, so this never fires in vanilla generation, but a card-side reuse must not rely on the key.

**Does the value at a lattice point depend on the bounds of the volume asked?** Per operation: constant, gradients, slices, distance,
pointwise operations and noise: NO (they depend on the block position only). Interpolated: YES when the volume's min y is not a
multiple of cellY (the first cell's chain starts at `ylo`): measured 13,086 of 575,173 blocks differ between a volume and nested
sub-volumes; when the nested volume's min y IS on a cell boundary, 0 of 153,600 differ for any x and z offset. Of the 13,086, 13,085 lie in the first partial
cell of one of the two volumes and 1 is a signed zero (`0.0` against `-0.0`, a clamped last cell). So a result computed over a larger volume may be reused for a smaller one
only when the smaller volume's min y is a multiple of cellY (or equals the larger's min y); the chunk volumes (min y = world min
y, a multiple of the cell height) satisfy it. FindTop: the result depends on the density at levels only, not on the volume.

## 9. The kernels (`src/card/dp/interp.c`, `interp.h`)

| Kernel | nin | Registers | Params |
| --- | --- | --- | --- |
| `dp_interp_cell` | 1 | `in[0]` over the corner volume of `dp_interp_cell_plan` (over `v` when it returns 1) | `struct dp_interp_cell` (cell sizes, the two floats, the corner volume) |
| `dp_interp_value` | 8 | the input at the 8 corners of each point's cell, over `v`'s lattice | `struct dp_interp_value` + two fraction tables (host computed `(float) m / (float) cell`) |
| `dp_interp_slice` | 1 | `in[0]` over `dp_interp_slice_vol` | `struct dp_interp_slice` (mode) |
| `dp_interp_gradient` | 0 | none | `struct dp_interp_gradient` (mode, axis, from, a, b, fromValue, factor) |
| `dp_interp_distance` | 0 | none | `struct dp_interp_distance` (point, metric) |
| `dp_interp_top` | 2 | `in[0]` upperBound over `v` (sizeY 1), `in[1]` density over the level volume of `dp_interp_top_plan` | `struct dp_interp_top` |

Every kernel has a `dp_check`. The cell kernel recomputes the corner volume from `v` and refuses (fills NaN) when the params disagree, so a
wrong register size can never be read. `DP_INTERP_NO_SQRT` makes the distance check refuse the euclidean metric (a build without the
square root, for a coordinator that measures it slower than it is worth on the card).

## 10. Final report

**Files built** (all mine): `src/card/dp/interp.c`, `src/card/dp/interp.h`, `docs/fronts/interp.md`; `out/harness/interp/`: `glue.c` (flat entry points for
the gate), `InterpGate.java`, `gate.sh`, `gate-asan.sh`, `card.sh`, `sqrtgate.c`, `sqrtbench.c`, `dump/` (the javap dumps),
`libinterp.so`, `libinterp-asan.so`, `interp-card.s`; logs below.

**Gates** (host build with clang, the kernels loaded into the JVM by `java.lang.foreign`, the game's own sampler records built by
reflection with a pure-function Stub child that records the volume it was asked and the floats it gave, which become the kernel's
input register; every comparison on raw float bits; command `out/harness/interp/gate.sh <name>`, log `logs/gate/20261115-061507-interp-final.txt`):

| Operation | Cases | Floats compared | Different | Control (must report) |
| --- | --- | --- | --- | --- |
| Interpolated sampleVolume (7 random cell pairs x 261 volumes + the real chunk volumes of overworld, nether, end with the cell pairs found in their routers) | 2,128 volumes (202 passthrough, 189 block step, 1,737 non block step, 75 single point) | 4,437,493 | 0 | one corner value + 1.0: 245 of 10,240 outputs differ |
| corner volume plan equal to the volume the game asked | 2,128 | 2,128 | 0 | |
| Interpolated sampleValue (point form, lerp3) | 659 volumes | 419,093 | 0 | |
| slices X, Y, Z, XZ (incl. passthrough) | 800 | 577,759 | 0 | one slice value + 1.0: 4 of 320 differ |
| slice volume plan | 800 | 800 | 0 | |
| gradients clamped, repeat, mirrored, 3 axes (negative ranges, 1 to 3 wide ranges, real chunk volumes) | 1,500 | 1,900,335 | 0 | fromValue + 1 ulp: 63 of 153 differ |
| distance (4 metrics, steps, coordinates near 2^24) | 800 | 1,135,175 | 0 | point x + 1: 144 of 144 differ |
| find top surface (cell heights 1 to 64, NaN, +-0, subnormal, infinity densities, u at k * ch +- 1 ulp, -0.0, tiny negative) | 400 | 17,111 | 0 | density register without the surface: 36 of 36 differ |
| find top surface, register too short (NaN where a level is missing, equal elsewhere) | 17,111 columns | 17,111 | 0 | |
| float32 sqrt, in the JVM against `(float) Math.sqrt((double))` (4 pattern families) | 4,194,305 | 4,194,305 | 0 | |
| float32 sqrt, all 2^32 patterns against `sqrtf` (C, 8 threads, 15.4 s wall) | 4,294,967,296 | 4,294,967,296 | 0 | perturbed expectation reported |

The same gate under AddressSanitizer and UndefinedBehaviorSanitizer with registers allocated with no slack
(`gate-asan.sh`, log `logs/gate/20261115-061356-interp-asan.txt`): same counts, 0 different, no sanitizer report: no read or write outside
any padded register, no signed overflow, no misaligned vector access.

**Card assembly** (`out/harness/interp/card.sh`, the command of INDEX 1.8, log `logs/gate/20261115-061537-interp-card-asm.txt`): 0 x87 instructions;
calls: 11 `mc_gather16@PLT` (gathers in the interpolation and the point form), no other call; vector instructions: 134 vmovaps, 73 vpbroadcastd, 28 vmulps,
23 vpaddd, 22 vpandd, 22 vaddps, 15 vpsubd, 14 vsubps, 14 vpord, 14 vblendmps, 12 vpcmpeqd, 11 vpsravd, 10 vpsllvd, 10 vpblendmd,
8 vpcmpltd, 8 vcvtfxpntdq2ps, 8 vbroadcastss, 7 vpmulld, 2 vgmaxps, 2 vcmpunordps, 1 vpsrlvd, 1 vpminsd; no scalar SSE instruction, no
vgatherd; 3,687 lines of assembly; the largest stack frame is 1,920 bytes.

**NOT DONE or not proven (expected versus happened)**
* Nothing ran on the card (rule 3). Bit exactness is proven for the host build of the same source; the card build is proven only to be x87 free
  and call free. The card's `vcvtfxpntdq2ps` rounding mode and `vgmaxps` NaN rule are taken from `kncv.h`, not retested.
* Speed on the card is unmeasured. Expected: the 16 lane kernels beat the scalar Java loops. The y runs of the interpolation and
  the narrow slice fills are int32 moves (no scatter, no unaligned store in `kncv.h`), so the interpolation moves about one scalar
  load and store per output float; the arithmetic is vectorized. On the host the recurrence sqrt is slower than the hardware sqrtss:
  158.1 to 188.6 against 656.2 to 921.1 Msqrt/s (`logs/gate/20261115-061541-interp-sqrt-exhaustive.txt`). The rule "a technique must be at least
  as fast as the plain form" cannot be met on the host and cannot be measured on the card by me; on the card the plain form (sqrt) is forbidden by `kncv.h`. The
  euclidean metric is therefore the one kernel part the coordinator should time on the card before enabling (`DP_INTERP_NO_SQRT` removes it).
* FindTop is bit exact against the game only where the density's volume and point forms agree (section 6), and the register must hold the levels the
  searches reach (NaN otherwise); the interpreter must derive the top level from the upperBound's range.
* `DensityVolume.intersects`, `indexOfBlock`, `containsBlockRelative` are host side logic of the volume (documented, no kernel).
* `docs/fronts/flatten-census.txt` did not exist while I worked; the cell pairs came from the routers directly.

**Needed in shared files**
* `kncv.h`: a vector scatter and an unaligned load and store (the interpolation, the slices and the gradient y runs are int32 moves for lack of them);
  my `sqrt_f` (exact over all 2^32 patterns, 26 integer steps) is a candidate for kncv.h section 2 so UnaryFunction.Sqrt and Length use the same code.
* `mcdensity.h`: a statement that a kernel may take input registers over volumes other than its own (interpolation, slices, top surface) and that
  the volume is given by the plan helper in the kernel's header (the interpreter must call `dp_interp_cell_plan`, `dp_interp_slice_vol`, `dp_interp_top_plan`).
* The flatten front: `dp_interp_cell` may not alias `out` with `in[0]` unless the plan said passthrough; the interpreter must evaluate the input once over
  the corner volume, never over the requested volume.
