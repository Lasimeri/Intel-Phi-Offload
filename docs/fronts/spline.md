# Front `spline`: cubic splines of the terrain on the card

Owner paths: `src/card/dp/spline.c`, `src/card/dp/spline.h`, `out/harness/spline/`,
`mod/src/main/java/io/github/lasimeri/phioffload/dp/spline/SplineFlattener.java`, this file, the logs
`logs/gate/*-spline-*.txt`. Everything below was read from the bytecode of the 26.3 jar with
`javap -p -c -constants -cp "$HOME/.minecraft/versions/26.3/26.3.jar" '<class>'`; the dumps are in
`out/harness/spline/ref/` (`spline-function.javap`, `cubic.javap`).

## 1. Decode notes (deliverable 1)

### 1.1 How a SplineFunction becomes a sampler

- `op.SplineFunction` is a record around `CubicSpline<SplineFunction$Coordinate>`; `Coordinate` is a record
  around a `DensityFunction`. `compileSampler(ctx)` is `new SplineFunction$Sampler(ctx, spline)`.
- The `Sampler` constructor makes a `HashMap<DensityFunction, SamplerCoordinate>`, and calls
  `spline.mapCoordinates(c -> map.computeIfAbsent(c.function(), fn -> new SamplerCoordinate(fn.compileSampler(ctx), map.size(), fn.range())))`.
  So equal coordinate functions (record equality) share one sampler and one index; indices are dense,
  0 .. coordinateCount-1, in order of first appearance in `mapCoordinates` (which walks the tree depth
  first, children in point order). `coordinateCount = map.size()`.
- Then `sampler = CubicSpline.asSampler(mapped)`: a `Multipoint` becomes `CubicSpline$1` (field
  `val$multipoint`, `apply(input)` = `Multipoint.sample(mp, input)`), a `Constant` becomes
  `BoundedFloatFunction.constant(value)` (a spline that is one Constant is a constant function; the game
  refuses a NaN there: `Interval.ofExact`).
- `SamplerCoordinate.apply(SplineInput in)` = `in.sampleCoordinate(sampler, index)`.
- `RandomState.getSampler` may wrap the whole thing: for the three real splines the object that comes back
  is `SliceFunction$YSampler` around the `SplineFunction$Sampler`. The spline's own arithmetic is the same.

### 1.2 The two input forms (volume and single value)

| | volume form `sampleVolume(ctx, buf, vol)` | value form `sampleValue(ctx, x, y, z)` |
| --- | --- | --- |
| input object | `BufferSplineInput(ctx, vol, coordinateCount)`, `ScopedDensityBuffer[] buffers` | `PointSplineInput(ctx, x, y, z, coordinateCount)`, `float[] cachedValues` filled with NaN |
| coordinate read | first use of coordinate `i`: `ctx.acquireBuffer(vol)`, `coordSampler.sampleVolume(ctx, buf, vol)`, kept in `buffers[i]`; then `buffers[i].get(index)` | `cachedValues[i]`; if it is NaN: `coordSampler.sampleValue(ctx, x, y, z)` and store it (a NaN coordinate is sampled again, same value) |
| per point | `in.index = i; buf.set(i, sampler.apply(in))` for i in 0 .. buf.size()-1 | `sampler.apply(new PointSplineInput(..))` |
| arithmetic | identical | identical |

The spline arithmetic is a pure function of the coordinate values (no state is carried from point to
point): lane `i` of the kernel depends only on lane `i` of the input registers. The only difference of
the two forms is where a coordinate value comes from. The kernel takes one register per distinct
coordinate, computed by the caller (the interpreter) with the coordinate's own sampler over the same
volume, which is the volume form. The gate proves that the game's own two forms agree for every point
tested (`paths!=` column, 0).

### 1.3 `CubicSpline$Multipoint.sample(coordinate, derivatives, locations, values, input)`

Order of evaluation, from `Multipoint.sample`:

1. `x = coordinate.apply(input)`  (float32)
2. `i = findIntervalStart(locations, x)`
3. `last = locations.length - 1`
4. `i < 0`: return `linearExtend(x, locations, sample(values.getFirst()), derivatives, 0)`
5. `i == last`: return `linearExtend(x, locations, sample(values.get(last)), derivatives, last)`
6. otherwise the Hermite form below, with both children sampled eagerly (`values.get(i)`, `values.get(i+1)`).

**Interval search and tie rule.** `findIntervalStart(locations, x) = Mth.binarySearch(0, n, k -> x < locations[k]) - 1`
(`lambda$findIntervalStart$0`: `fload x; faload loc[k]; fcmpg; ifge false`, so the test is the float
compare `x < loc[k]`, false for NaN). `Mth.binarySearch(min, max, p)`:

```
len = max - min
while (len > 0) { half = len / 2; mid = min + half;
                  if (p(mid)) len = half; else { min = mid + 1; len = len - (half + 1); } }
return min
```

So `idx = binarySearch(...)` is the first k with `x < loc[k]` for sorted tables (the game's builder enforces
strictly ascending locations, `Please register points in ascending order`, and a NaN location is
rejected), `0 .. n`. The kernel runs this same halving loop, per lane, so it also reproduces the game on a
table that is not sorted. `i = idx - 1`.

- Tie: `x == loc[k]` is not `x < loc[k]`, so a point exactly on a location belongs to the interval that
  STARTS there, `[loc[k], loc[k+1])`; on the LAST location `idx = n`, `i = last`: the extrapolation branch
  with `x - loc[last] = 0` (value plus slope times zero: the value, unless the slope is infinite, then NaN).
- NaN `x`: every test is false, `idx = n`, extrapolation above the last location. `x = +inf`: same.
  `x = -inf`: `idx = 0`, extrapolation below the first. `-0` and `+0` compare equal.

**Extrapolation** `linearExtend(x, locations, value, derivatives, k)`:

```
slope = derivatives[k];
if (slope == 0.0f) return value;        // fload slope; fconst_0; fcmpl; ifne -> compute. NaN slope: fcmpl = -1, so it computes. -0 == 0.
return value + slope * (x - locations[k]);
```

Below the first location `k = 0`, above the last `k = last`; `value` is the first (last) child's value.

**Hermite form** (interior, `x0 = loc[i]`, `x1 = loc[i+1]`, bytecode order, every operation one float32 rounding):

```
t  = (x - x0) / (x1 - x0)                 // fdiv
v0 = sample(values[i]);  v1 = sample(values[i+1]);   d0 = derivatives[i];  d1 = derivatives[i+1]
a  = d0 * (x1 - x0) - (v1 - v0)
b  = (-d1) * (x1 - x0) + (v1 - v0)         // fneg of d1, then fmul, then fadd
r  = lerp(t, v0, v1)  +  (t * (1 - t)) * lerp(t, a, b)
Mth.lerp(a, b, c) = b + a * (c - b)        // fload b; fload a; fload c; fload b; fsub; fmul; fadd
```

So `lerp(t,v0,v1) = v0 + t*(v1 - v0)`, `lerp(t,a,b) = a + t*(b - a)`; `(1 - t)` first, then `t * (1 - t)`, then
that times the second lerp, then added to the first lerp. No fused multiply-add anywhere in the spline.

**Nested splines.** A value that is a `Multipoint` is evaluated by the same `sample` with the same input
object, i.e. with its own coordinate (a different coordinate index, or the same one). A `Constant` is its
value. Both neighbours are always evaluated (the game has no short cut, and there is no side effect to
observe). The kernel evaluates every node for all lanes (a lane that does not pick a child ignores its
value), and each lane selects child `i` and `i+1` by a gather from the children's registers.

**Range.** `Multipoint.range()` (interval arithmetic for bounds) is not part of the value computation;
it is not implemented.

## 2. Table format (deliverable 2) and design

`src/card/dp/spline.h` is the authority; in short, little endian, byte offsets from the start of the block,
no pointers, 64-byte head, 64-byte ops, float tables. A spline tree is a list of ops in post order:

| op | meaning |
| --- | --- |
| `SETCONST` out, constbits | slot[out] = broadcast of the constant (a Constant child of a node with a nested spline) |
| `MP_CONST` out, coord, n, iters, loc, der, val | a multipoint whose values are all Constants: values in a float table; slot[out] = result |
| `MP_MIXED` out, coord, n, iters, loc, der, base | child k lives in slot `base + k` (written by earlier ops); slot[out] (= base) = result |

Slots are allocated by the flattener with a stack discipline (child k of a node at slot `base` is at
`base + k`; the temporaries of child k sit above it). `nslots` is at most 128 (8 KiB of stack for the slot
file). The root's result is in slot 0 (`root_kind` 1) or is a constant (`root_kind` 0, no ops).
`iters` is exactly `floor(log2 n) + 1`, the number of rounds after which the halving search of every lane
has `len == 0` (`len` at least halves each round).

`dp_spline_eval_check` (integers only) proves: magic, version, `len`; counts under their limits
(`ncoord` 256, `nslots` 128, `n` 4096, `nops` 65536); ops inside the block, aligned, tables inside the table
area, a node's children slots below `nslots`, `coord < ncoord`, `iters` exact; and the location rule:
every location finite, strictly ascending as floats, and zero or `2^-37 <= |loc| <= 2^60`.

Why the location rule: the card has no divide, so `t = (x - x0) / (x1 - x0)` is built from fused residuals
(section 3). The rule keeps `x1 - x0` in `[2^-60, 2^61]` (two nonzero locations differ by at least one
unit of the last place of the smaller one, `2^-60`; this includes zero as one end, `>= 2^-37`) and the
dividend `x - x0` either 0 or at least `2^-60`, except when `x0` is zero, where a dividend below `2^-64`
is scaled (section 3). The real splines are far inside the rule (locations about 0.01 to 1.5 in magnitude
and 0). A spline outside it is refused by the flattener (`NotOffloadable`) and stays on the host.
Values and derivatives are unrestricted float32 (denormals, NaN, infinities).

`SplineFlattener.flatten(DensitySampler)` reads the game's compiled `SplineFunction$Sampler` by
reflection (fields `sampler`, `coordinateCount`, `val$multipoint`; the coordinate's `index()` and
`sampler()`), validates the same rules, and returns the block, `coordinates[c]` (the game sampler to
evaluate into input register c over the volume), and the locations per coordinate. It copies no game code.

## 3. The kernel (deliverable 3): `src/card/dp/spline.c`

Per register of 16 points and per op, with kncv.h only (no scalar float, no compare operator, no vector
ternary, no divide):

1. binary search: per-lane `len`/`min` vectors, `gather_f(loc, min(mid, n-1))`, `k_lt_f`, `sel_i`,
   `iters` rounds (the game's exact halving, so the tie rule is the game's);
2. `ic = max(idx - 1, 0)`, `jc = min(ic + 1, n - 1)`: gathers of `loc`, `der`, and the two child values
   (`MP_CONST`: from the value table; `MP_MIXED`: from the slot file at `(base + k) * 16 + lane`). One clamp
   keeps every gather in range for every lane, used or not. Below the first location `ic = 0`, above the
   last `ic = n - 1`, so the extrapolation needs no further gather: `v0 + d0 * (x - x0)`, or `v0` when
   `d0 == 0` (`k_eq_f`, false for NaN as in the bytecode);
3. Hermite in the bytecode's order of operations, `t` by `div_hermite`, and a final `sel_f(edge, ext, herm)`.

**Division.** `t = a / b` for `0 <= a < b` (a may be `-0`), `2^-60 <= b <= 2^61`: reciprocal first guess
(`0x7EF311C3 - bits(b)`), three Newton steps in plain float operations, two fused refinements, a quotient and
one fused residual correction, then the nearest of `q`, `q+1ulp`, `q-1ulp` by exact fused residual (this last
step repairs the divisors whose mantissa is all ones, where the rounded reciprocal leaves the last bit
wrong: found by the test, 260,529 of 32 million pairs different before it), and `-0` kept. The fused
multiply-add here is not a game operation: it only makes a residual exact (kncv.h allows `fma` only
where the game calls `Math.fma`; this is the one exception and needs your decision, section 7). A nonzero
dividend below `2^-64` (only possible with `x0 == 0`) is scaled by `2^100`, divided, and scaled back by one
multiplication; when the scaled quotient sits exactly on a midpoint of the denormal grid it is first moved
one ulp toward the exact quotient by the sign of the residual (single rounding, no double rounding).

## 4. Gates (deliverable 4)

Commands: `out/harness/spline/run-gate.sh 4` (runs everything below, about 67 s). Logs:

| log | content |
| --- | --- |
| `logs/gate/20261115-060430-spline-divtest.txt` | division against the machine's, control |
| `logs/gate/20261115-060524-spline-gate-java.txt` | the Java side: what was found in the presets, cases written |
| `logs/gate/20261115-060532-spline-gate-host.txt` | the host build of the kernel over every case, per family table |
| `logs/gate/20261115-060536-spline-card-asm.txt` | card assembly counts |
| `logs/gate/20261115-055709-spline-divtest.txt`, `20261115-060213-spline-gate-host.txt` | SUPERSEDED, kept: the first division run (before the `-0` fix, still passing its own narrower test) and the host run that FAILED with 160 differences (signed zero: see section 6) |

**Division (`divtest.c`, includes spline.c).** 2,000,000,000 operand pairs compared against the machine's
`a / b` (b over the whole range, a zero, `-0`, near b, any exponent, tiny and denormal, and the edge
classes), different 0; of them 421,956,632 tiny-dividend lanes (different 0) and 128,141,208 denormal
quotients. Control (one result perturbed by one ulp): reported, exit 1.

**Spline gate.** Java builds each case with the game's own `new SplineFunction(spline).compileSampler(ctx)`:
the coordinates of the real or synthetic spline are replaced by `Proxy` handles whose `compileSampler`
gives a `Stub implements DensitySampler` (fills the buffer from a prepared float array); equal original
functions share one handle, as the game dedupes. The game's answers come by `sampleVolume` (a
`DensityVolume(4096,1,1)`) and by `sampleValue` per point. Coordinate values per point: uniform around the
locations, exactly on a location, next up, next down, NaN (positive, negative, signalling patterns),
`+-inf`, `+-0`, `+-MAX_VALUE`, `+-MIN_NORMAL`, denormals, tiny `2^-60 .. 2^-160`, huge. The C side
(`splinegate.c`) runs `dp_spline_eval_check`, the kernel, compares bits with both game paths, runs once
with `out` aliasing `in[0]`, and runs the control: one derivative of the root op perturbed (second try:
every derivative and value of the root op).

| family | cases | compared | different | NaN-payload-only | check refused | game paths differ | alias differ | control detected |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| real-overworld (offset, factor, jaggedness, stub coordinates, 8 point sets each) | 24 | 196,608 | 0 | 0 | 0 | 0 | 0 | 24/24 |
| real-large_biomes | 24 | 196,608 | 0 | 0 | 0 | 0 | 0 | 24/24 |
| real-amplified | 24 | 196,608 | 0 | 0 | 0 | 0 | 0 | 24/24 |
| realterrain-overworld (real coordinate samplers over 3 chunk volumes of 98,304 points, `RandomState` seed 20261115) | 9 | 1,769,472 | 0 | 0 | 0 | 0 | 0 | 9/9 |
| realterrain-large_biomes | 9 | 1,769,472 | 0 | 0 | 0 | 0 | 0 | 9/9 |
| realterrain-amplified | 9 | 1,769,472 | 0 | 0 | 0 | 0 | 0 | 9/9 |
| synthetic-flat (1 level, up to 10 points) | 240 | 1,966,080 | 0 | 0 | 0 | 0 | 0 | 240/240 |
| synthetic-wide (up to 200 points) | 160 | 1,310,720 | 0 | 0 | 0 | 0 | 0 | 160/160 |
| synthetic-point1 (one point) | 120 | 983,040 | 0 | 0 | 0 | 0 | 0 | 120/120 |
| synthetic-nested2 (values that are splines, 3 coordinates) | 240 | 1,966,080 | 0 | 22 | 0 | 0 | 0 | 240/240 |
| synthetic-nested3 (depth 3, 4 coordinates) | 240 | 1,966,080 | 0 | 134 | 0 | 0 | 0 | 240/240 |
| synthetic-extreme (locations at the rule's limits, values and slopes NaN, inf, denormal, 1e+-38) | 240 | 1,966,080 | 0 | 78,498 | 0 | 0 | 0 | 240/240 |
| synthetic-constant-root | 40 | 327,680 | 0 | 0 | 0 | 0 | 0 | 40/40 |
| TOTAL | 1,379 | 16,384,000 | 0 | 78,654 | 0 | 0 | 0 | 1,379/1,379 |

`compared` counts a point once per game path (volume and value). Presets: the walk over the
`NoiseRouter` of the seven presets found SplineFunctions in `overworld`, `large_biomes`, `amplified`: 3 each
(`offset`, `factor`, `jaggedness`: 66 ops, 20 slots, 3 coordinates; 67 ops, 15 slots, 4; 30 ops, 7 slots, 4);
0 in `nether`, `end`, `caves`, `floating_islands` (their routers hold no SplineFunction object). The walker
goes through every `DensityFunction`, `Holder` and `Collection` field by reflection and enters the
coordinates of each spline.

**NaN payload.** "different" means the bits differ and the two are not both NaN. The 78,654 NaN-payload-only
points are lanes where both the game and the kernel give NaN and the bit pattern (sign or payload) differs:
x86 returns the first NaN operand or the default NaN `0xFFC00000`, so the pattern depends on the operand
order of commutative operations, which the Java compiler and clang each choose. They occur only where a
coordinate value or a table entry is NaN, or `inf * 0` meets another NaN; no finite number, infinity or
zero differs anywhere. The game's own two paths agree on NaN bits with each other in every case, so the
difference is between the game and this kernel; the Java language does not define the payload. If the
consumer needs the NaN pattern as well, state it: it is not matched. Not a concern for real terrain (0
NaN-only points there, and a NaN coordinate does not occur).

**Control.** 1,379 of 1,379 cases report a difference when one table entry is perturbed (second try needed
for 16 extreme and 15 real-terrain cases; real-terrain data never reaches the extrapolation branch of the
first derivative). Limit of the control: a case whose every game output is NaN cannot show a perturbation
(a NaN to NaN change is not a difference by the gate's rule); in a first, smaller run of 329 cases one such
case, `synthetic-extreme#43` (0 of 4096 game outputs not NaN), was reported undetected; the final run has none.

## 5. Card proof (deliverable 5)

Command of INDEX 1.8 (`-DKNCV_CARD -march=knc`, `-Werror`, 0 diagnostics), output
`out/harness/spline/spline-card.s` (961 lines), log `logs/gate/20261115-060536-spline-card-asm.txt`:

- x87 instructions: 0 (the INDEX grep prints 0); scalar SSE float instructions: 0;
- calls: 8 call sites, all `callq mc_gather16@PLT` (the source has 9 gather uses; the compiler merged two);
- vector instructions (log, exact): `vmovaps` 92, `vmulps` 23, `vfmadd213ps` 19, `vpbroadcastd` 14, `vsubps` 13, `vpsubd` 11,
  `vpandd` 10, `vblendmps` 10, `vpaddd` 9, `vcmpltps` 8, `vbroadcastss` 7, `vpblendmd` 6, `vpsllvd` 4, `vaddps` 4,
  `vpxord` 3, `vpord` 3, `vpminsd` 3, `vpcmpltd` 3, `vpcmpeqd` 3, `vcmpeqps` 3, `vpsravd` 2, `vpmaxsd` 2; mask moves `kmov` 14.
  No `vdivps`, none was written.

NOT verified on the card (rule 3: no card runs by a front): that the card's vector unit and
`mc_gather16` give these results; that `vfmadd213ps` residuals are exact there; that denormal inputs and
results are kept by the vector unit under the worker's control word (the division path for tiny
dividends and denormal values/derivatives in tables assumes IEEE denormal arithmetic); that a thread's
stack holds the 8 KiB slot file (+ frame). The host build is exact for all of these on the machine's own float unit.

## 6. What failed or surprised (expected, happened)

- Expected the Markstein division to be exact; happened: 260,529 of 32,000,000 pairs different (divisors
  with an all-ones mantissa). Fixed with the nearest-of-three residual step; after it 2,000,000,000 pairs, 0 different.
- Expected the first full host gate to pass; happened (log `20261115-060213-spline-gate-host.txt`): 160
  points different in `synthetic-extreme`, all `game +0, kernel -0`: `x = -0` on a location 0 gives
  `x - x0 = -0`, the game's `-0 / b = -0`, the fused residual sequence returned `+0` (it loses the sign of
  -0). Fixed: a zero dividend returns the dividend. 0 different after.
- A constant-root family with a NaN constant could not be built: the game itself refuses it
  (`Interval.ofExact`: "Bounds cannot include NaN"). The family has finite constants and infinities only.

## 7. Needed in shared files

- `kncv.h`: a division helper (`div_f`, correctly rounded) would serve every front (the card has none);
  and a statement on `fma` for exact residuals. This front uses `__builtin_elementwise_fma` four times in
  `div_core`/`div_hermite` and does not call it a game fma. The host build of spline.c and its tests need
  `-mfma` (without it the fma lowers to libm calls: still exact, much slower).
- `mcdensity.h`/the interpreter: a kernel needs the registers `in[0 .. ncoord)` and `ncoord` is in the head of
  the params block (offset 12); the interpreter must evaluate each `coordinates[c]` of the flattener to a register
  first (for the real splines the coordinates are other density functions, for example `continents`, `erosion`,
  `ridges_folded`; they are the interpreter's own nodes).
- The worker needs 8 KiB of stack per thread for `dp_spline_eval` plus its frame (a 128-register slot file;
  the real splines use at most 20 slots, so the limit can be lowered to 32 slots, 2 KiB, if the stack is tight:
  change `DP_SPLINE_MAXSLOTS` in spline.h and `MAX_SLOTS` in the flattener).
- `src/card/mcgather.S` must be in the build of any object that contains spline.c (`mc_gather16`).

## 8. Files built

- `src/card/dp/spline.h`, `src/card/dp/spline.c`
- `mod/src/main/java/io/github/lasimeri/phioffload/dp/spline/SplineFlattener.java`
- `out/harness/spline/`: `SplineGate.java`, `splinegate.c`, `divtest.c`, `run-gate.sh`, `ref/*.javap`, build products (`classes/`, `splinegate`, `divtest`, `cases.bin`, `spline-card.s`, `run/`)
- `docs/fronts/spline.md` (this file), logs listed in section 4.

## 9. Design

```
╔══════════════════════════ host (Java, game JVM) ═══════════════════════════╗
║ SplineFunction.compileSampler -> SplineFunction$Sampler (game object)      ║
║          │ reflection: sampler, coordinateCount, val$multipoint, index     ║
║          ▼                                                                 ║
║ ┌────────────────────────────────────────────────────────────────────────┐ ║
║ │ dp/spline/SplineFlattener.flatten -> params block + coordinates[c]     │ ║
║ │ overworld offset: 66 ops, 20 slots, 3 coords (factor 67/15/4)          │ ║
║ └────────────────────────────────────────────────────────────────────────┘ ║
╚═════════════════════╤══════════════════════════════════════════════════════╝
                      │ params: head 64 B, ops 64 B each, float tables
                      │ coordinate registers in[c], one per distinct c
                      ▼
╔═════════ src/card/dp/spline.c, one source, host clang or card clang ═══════╗
║ ┌────────────────────────────────────────────────────────────────────────┐ ║
║ │ dp_spline_eval_check: offsets, indices, location rules (bits only)     │ ║
║ └──────────────────────────────────┬─────────────────────────────────────┘ ║
║                                    ▼                                       ║
║ ┌────────────────────────────────────────────────────────────────────────┐ ║
║ │ dp_spline_eval: per 16 points, ops in order, slots[128][16] on stack   │ ║
║ │ binary search: gather_f + masks, iters = floor(log2 n) + 1             │ ║
║ │ Hermite: t by fma division, 2e9 pairs 0 different                      │ ║
║ │ card asm: 0 x87, 0 scalar float, 8 calls (mc_gather16 only)            │ ║
║ └────────────────────────────────────────────────────────────────────────┘ ║
╚════════════════════════════════════╤═══════════════════════════════════════╝
                                     ▼
               out[16 x float32], bits equal to the game (16,384,000 compared)
```
