# Front `noise`: the noise samplers of Minecraft 26.3 on the card

Owner: front `noise`. Written 2026-11-15 from the bytecode of the installed game
(`javap -p -c -constants -cp ~/.minecraft/versions/26.3/26.3.jar <class>`, dumps kept under
`out/harness/noise/ref/<SimpleName>.txt`). Everything below is read from those dumps; where a
statement is inferred and not read, it says so.

## 1. Decode notes

### 1.1 Class map (what implements what)

| Class | Kind | Role |
| --- | --- | --- |
| `synth.Noise` (interface) | interface | `range()`, `get(x, z)`, `get(x, y, z)` (all float result), default `addToVolume(buf, vol, sXZ, sY, amp)` |
| `synth.GradientNoise` | abstract base | `perms` (byte[256]), `offsetX/Y/Z` (double), `GRADIENT[16]`, `permute`, `permuteToGrad`, `gradDot`, `wrap` |
| `synth.PerlinNoise` | `Noise` | the only Perlin lattice noise; `get(3)`, `get(2)`, `addToVolume` (its own, not the default) |
| `synth.SmearedPerlinNoise` | extends Perlin | adds `fudgeYScale` (double); own `get(3)` and `addToVolume` |
| `synth.SimplexNoise` | extends GradientNoise | only `get(x, z)` and `get(x, y, z)`; used by `EndIslandFunction` only (see 1.9) |
| `synth.NoiseStack` | `Noise` | `Layer[] layers`, each `Layer(Noise noise, double frequency, float amplitude)`; sums layers |
| `NoiseStack$Perlin`, `NoiseStack$SmearedPerlin` | subclasses | same loops as the base, only specialised for the JIT (chosen by `Builder.build` when every layer's class is exactly `PerlinNoise` or exactly `SmearedPerlinNoise`) |
| `synth.NormalNoise` | NOT a `Noise` | a parameter holder (`Parameters`: firstOctave, amplitudes, normalisation); `create(RandomSource)` returns a `NoiseStack` |
| `NormalNoise$Builder`, `$Parameters`, `$Normalization`, `$OctaveInfo` | construction only | no sampling code |
| `synth.LegacyFbmInitializer` | construction only | builds the nether biome `NoiseStack`s (flattened by `NoiseStack$Builder.addStack`) |
| `synth.BlendedNoise` | `DensityFunction` record | at compile time becomes three `NoiseFunction$Sampler` over smeared stacks plus clamp, const-add and lerp samplers (1.8) |
| `synth.NoiseUtils` | static helpers | `biasTowardsExtreme` and debug strings; no sampling path used by the density program |
| `generator.NoiseFunction$Sampler` | `DensitySampler` record | `(Noise noise, double xzScale, double yScale)` |
| `generator.NoiseFunction$ShiftedXzSampler`, `$ShiftedXyzSampler` | `DensitySampler` records | the same noise sampled at positions displaced by other density samplers |
| `generator.ShiftNoiseFunction$Shift`, `$ShiftA`, `$ShiftB` | `DensityFunction` records | compile to a `NoiseFunction$Sampler` wrapped by `BinaryFunction$ConstMulSampler(.., 4.0f)` (Shift, ShiftA) or to the anonymous `ShiftNoiseFunction$ShiftB$1` sampler |
| `generator.EndIslandFunction$Sampler` | `DensitySampler` record | wraps a `SimplexNoise` (1.9) |

There is no `NoiseStack.addToVolume` on a bare `Noise`: `NoiseStack` overrides the interface default.
No class other than `NoiseStack`, `PerlinNoise`, `SmearedPerlinNoise` and `SimplexNoise` implements `Noise`
in the game jar (checked in `out/ref/mc-26.3-classes.txt` and the dumps).

### 1.2 What `NormalNoise.create(random)` builds (the two stacks and their factor)

`NormalNoise` is one object that yields ONE `NoiseStack`; the two "stacks" of the older game are
interleaved layers of a single stack.

```
posA = random.forkPositional();   posB = random.forkPositional()          (two forks, in this order)
builder = NoiseStack.builder()
for each OctaveInfo o of this.octaves (octave index i, only octaves whose amplitude modifier != 0):
    seed = "octave_" + o.octaveIndex                                        (OctaveInfo.seed(), a string concat)
    first  = new PerlinNoise( posA.fromHashOf(seed) )
    second = new PerlinNoise( posB.fromHashOf(seed) )
    amp    = (float)( this.normalizationFactor * o.amplitude )              (double product, then d2f)
    builder.add(first,  o.frequency,                      amp)
    builder.add(second, o.frequency * 1.0181268882175227, amp)             (INPUT_FACTOR, double product)
return builder.build()
```

Layer order is first(oct 0), second(oct 0), first(oct 1), second(oct 1), ... The two Perlin
noises of one octave have different permutation tables and offsets (their own random streams) and
the SAME float amplitude. `o.frequency = 2^baseOctave * 2^i` and `o.amplitude = baseAmplitude * modifier * 0.5^i`
in double (`buildOctaves`); `normalizationFactor = 0.3333333333333333 * baseAmplitude / (sqrt(2) * deviation)`
unless disabled; all of this runs on the host once, at noise creation. The card only ever sees the
resulting `(perm table, offsets, double frequency, float amplitude)` per layer.

`PerlinNoise(RandomSource)` (via `GradientNoise(random, 256.0)`): offsetX, offsetY, offsetZ =
`random.nextDouble() * 256.0` in that order, then `perms[i] = i`, then for i in 0..255
`j = random.nextInt(256 - i); swap(perms[i], perms[i + j])`.

`NoiseStack$Builder.build` picks `NoiseStack$Perlin` when all layers are exactly `PerlinNoise.class`,
`NoiseStack$SmearedPerlin` when all are exactly `SmearedPerlinNoise.class`, else the base class.
`Builder.addStack(stack, f, a)` copies the layers with `Layer(noise, layer.frequency * f, layer.amplitude * a)`
(double product, float product); `NormalNoise.createForLegacyNetherBiome` uses it with
`f = 1.0` and `f = 1.0181268882175227`, `a = (float)(normalizationFactor * baseAmplitude)`.

### 1.3 The volume chain, `NoiseFunction$Sampler.sampleVolume` down to the Perlin lattice

```
Sampler.sampleVolume(ctx, buf, vol):
    buf.fill(0.0f)
    noise.addToVolume(buf, vol, xzScale, yScale, 1.0f)                     (interface call)

NoiseStack.addToVolume(buf, vol, sXZ, sY, amp):                            (all three stack classes: same loop)
    for layer in layers, in array order:
        f = layer.frequency
        layer.noise.addToVolume(buf, vol, sXZ * f, sY * f, amp * layer.amplitude)
                                       double   double      float product

PerlinNoise.addToVolume(buf, vol, sXZ', sY', amp'):                        (docs/perlin-volume.md has the pseudocode)
    for z in 0..sizeZ, x in 0..sizeX, y in 0..sizeY:    index = y + (x + z*sizeX)*sizeY (an incrementing counter)
        value = noise at (blockX*sXZ', blockY*sY', blockZ*sXZ')   with the double work below
        buf.values[idx] = buf.values[idx] + (amp' * value)                  (DensityBuffer.addTo: faload, fadd, fastore)
```

Facts that matter for a bit-exact reproduction:

- **The scale product is double and happens before the block coordinate multiply.** The coordinate
  of a lattice point is `(double)blockX * (xzScale * frequency)`, with `blockX = minBlockX + i * stepBlockX` (int).
  It is NOT `((double)blockX * xzScale) * frequency` (that is the point form, 1.4). The two differ in the last
  double bit for some inputs, so a point kernel and a lattice kernel must not share the multiplication order.
- **Layers are summed into the buffer one pass at a time, in layer order, in float.** The buffer starts
  at `+0.0f`; after layer k it holds `fl(fl(... fl(0 + a0*v0) ...) + a_k*v_k)` where each term is the float
  product `amp' * value` (a separate rounded float multiply, no fused multiply-add) and the add is a separate rounded float add.
  `0.0f + t` is `t` except `-0.0f + 0.0f = +0.0f`; the point form (1.4) starts from `0.0f` too, so the sign of a zero agrees.
- **Wrap** (`GradientNoise.wrap`, applied to the product before the offset is added):
  `if (SharedConstants.DEBUG_ENABLE_FARLANDS) return d; if (d >= -H && d < H) return d; return d - Math.floor(d / 33554432.0 + 0.5) * 33554432.0;`
  with `H = Math.nextDown(16777216.0)` (a double, 16777215.999999998). A NaN fails both compares and falls
  to the formula. `d / 33554432.0` is a division by a power of two, so it equals `d * 2^-25` exactly (no subnormals here).
  The farlands flag is a debug constant, false in the shipped game; the kernels do not implement it.
- **Per axis, in double:** `v = wrap(coord) + offset; k = Mth.floor(v) = (int)Math.floor(v); frac = (float)(v - (double)k)`.
  `(double)k` is exact; `v - (double)k` is a double subtract; `(float)` rounds to nearest even.
- **smoothstep is float:** `Mth.smoothstep(t) = ((t*t)*t) * ((t*((t*6.0f)-15.0f))+10.0f)`, every operation rounded to float, separately.
- **Permutation:** `permute(i) = perms[i & 255] & 255`. Corner hash: `permute(permute(permute(kx) + ky) + kz)`-style, exactly as in
  `docs/perlin-volume.md` (p0 = permute(kx), p1 = permute(kx+1); a = permute(p0+ky), b = permute(p0+ky+1), c = permute(p1+ky), d = permute(p1+ky+1);
  corner gradient = `GRADIENT[permute(a + kz) & 15]` and so on).
- **Gradient arithmetic is float, lattice order:** `GRADIENT` entries are `(x, y, z)` ints in `{-1,0,1}` with exactly two non-zero
  components (entries 12..15 repeat 0, 9, 14, 11... see the table in `src/card/mcperlin.c`).
  The lattice form computes `Gradient.dotXz(fx, fz) = (x*fx) + (z*fz)` and adds `(float)y * fy` afterwards: corner = `((x*fx) + (z*fz)) + (y*fy)`.
- **Blend:** `Mth.lerp(a, b, c) = b + a*(c - b)`; `lerp2(a1, a2, x00, x10, x01, x11) = lerp(a2, lerp(a1, x00, x10), lerp(a1, x01, x11))`;
  `lerp3(a1, a2, a3, x000, x100, x010, x110, x001, x101, x011, x111) = lerp(a3, lerp2(a1, a2, x000, x100, x010, x110), lerp2(a1, a2, x001, x101, x011, x111))`;
  weights are `smoothstep(fx), smoothstep(fy), smoothstep(fz)`; the corner order is x fastest, then y, then z, as in `docs/perlin-volume.md`.
- **SmearedPerlinNoise.addToVolume** is the same loops with the y fraction replaced (read from `SmearedPerlinNoise.txt`, confirmed by `FillBlock.fill` which is gated):
  with `in = (double)blockY * sY'` (before the wrap) and `fraction = v - (double)k` (double): `t = (in >= 0.0 && in < fraction) ? in : fraction`;
  `fudge = (double)Mth.floor(t / fudgeYScale + 1.0000000116860974E-7) * fudgeYScale` (the constant is `(double)1.0E-7f`);
  the gradient dot products use `fy = (float)(fraction - fudge)`, while the y blend weight stays `smoothstep((float)fraction)`.
  So a smeared noise needs one double DIVISION per y per column of a lattice (per y only when the y table is shared by all columns, which it is).

### 1.4 The single-point chain (`sampleValue` and the point methods)

```
NoiseFunction$Sampler.sampleValue(ctx, ix, iy, iz):
    return noise.get( (double)ix * xzScale,  (double)iy * yScale,  (double)iz * xzScale )         (note the order of arguments: x, y, z)

NoiseStack.get(x, y, z):                                  (base, $Perlin and $SmearedPerlin: same loop)
    acc = 0.0f
    for layer in layers (array order):
        f = layer.frequency
        acc = acc + ( layer.amplitude * layer.noise.get(x * f, y * f, z * f) )                   (fmul then fadd, float)
    return acc

PerlinNoise.get(x, y, z):
    X = wrap(x) + offsetX;  Y = wrap(y) + offsetY;  Z = wrap(z) + offsetZ
    kx = floor(X), ky = floor(Y), kz = floor(Z)
    fx = (float)(X - kx);  fy = (float)(Y - ky);  fz = (float)(Z - kz)
    return sampleAndLerp(kx, ky, kz, fx, fy, fz, fy)
```

- **The coordinates are multiplied by the frequency AFTER the sampler's scale:** `((double)ix * xzScale) * frequency`, two separate double multiplies.
  The lattice form multiplies the two scales first (1.3). Hence point and volume results of the same noise at the same position can differ in the last bit; each form has to be reproduced by its own arithmetic.
- **`sampleAndLerp(ix, iy, iz, fx, fy, fz, fyBlend)`:** same permutation chain as the lattice; the eight corners are
  `gradDot(permute(c + kz [+1]), fx [-1], fy [-1], fz [-1])` and `GRADIENT[h & 15].dot(float, float, float) = ((x*a) + (y*b)) + (z*c)` with the ints converted by `i2f`.
  **This is a different association from the lattice's `((x*fx)+(z*fz)) + (y*fy)`.** Each gradient has exactly two non-zero components, so both forms add two non-zero products to a zero product; the sums are equal
  except possibly for the sign of a zero. The point kernel nevertheless uses the point order, so it cannot differ.
  The blend weights are `smoothstep(fx)`, `smoothstep(fyBlend)`, `smoothstep(fz)`, fed to the same `lerp3` with the corners in the order 000, 100, 010, 110, 001, 101, 011, 111.
- **`SmearedPerlinNoise.get(x, y, z)`:** as `PerlinNoise.get` but with `fyD = Y - ky` kept in double, `fudge = computeFudgeY(y, fyD)` where the FIRST argument is the raw (unwrapped, frequency-scaled) y input,
  `fy = (float)(fyD - fudge)` goes to the gradients and `(float)fyD` is `fyBlend`. (`computeFudgeY` is the `t`/`fudge` formula of 1.3.)
- `PerlinNoise.get(x, z)` is `get(wrap(x), 0.0, wrap(z))` (a second `wrap` inside the 3-D get); `NoiseStack.get(x, z)` is the same layer loop with the 2-D get. No density sampler of the game calls the 2-D forms.
- `Noise.addToVolume` default (used by nothing in the density program, since the stacks and Perlin override it) is the naive triple loop `buf.addTo(i++, amp * get(blockX*sXZ, blockY*sY, blockZ*sXZ))` (z, x, y order).

### 1.5 Which arithmetic is double and which is float

| Step | Type | Where |
| --- | --- | --- |
| block coordinate to double, times scale(s) | double | host or card, per form (1.3, 1.4) |
| wrap, plus offset, floor, subtract floor | double | before any float |
| `(float)` of the fraction | double to float, round to nearest even | one conversion per axis |
| smeared y: division, floor, multiply, subtract | double | per y |
| smoothstep, gradient dots, lerp3 | float | after the conversion |
| amplitude products (`amp * layer.amp`, `amp' * value`) and the layer sum | float | separate rounded operations |
| shift values entering a shifted sampler | float widened to double (`f2d`) then added to a double | 1.6 |
| `ConstMulSampler(.., 4.0f)`, ShiftB `* 4.0f` | float multiply | 1.7 |

### 1.6 `ShiftedXzSampler` and `ShiftedXyzSampler`

Created by `NoiseFunction.compileSampler` when the function's shift inputs are not all the zero function: `ShiftedXz` when shiftY equals `DensityFunctions.zero()`
(then shiftX and shiftZ are compiled samplers), else `ShiftedXyz`; all-zero gives the plain `NoiseFunction$Sampler`.

```
ShiftedXz.sampleVolume(ctx, buf, vol):                     (same field names: shiftX, shiftZ, noise, xzScale, yScale)
    shiftX.sampleVolume(ctx, buf, vol)                      the shift X values are written INTO the output buffer
    tmp = ctx.acquireBuffer(vol);  shiftZ.sampleVolume(ctx, tmp, vol)
    idx = 0
    for z, x, y (index order y + (x + z*sizeX)*sizeY):
        X = ((double)blockX * xzScale) + (double)buf[idx]            f2d of the float shift, double add
        Y =  (double)blockY * yScale                                  (no shift on Y)
        Z = ((double)blockZ * xzScale) + (double)tmp[idx]
        buf[idx] = noise.get(X, Y, Z)                                 the POINT form of the noise (1.4), whole stack.get
ShiftedXyz: the same with shiftY in a second scoped buffer: Y = ((double)blockY * yScale) + (double)shiftYbuf[idx].
sampleValue(ctx, ix, iy, iz) (both): X = ((double)ix * xzScale) + (double)shiftX.sampleValue(ctx, ix, iy, iz), likewise Z (and Y for Xyz); return noise.get(X, Y, Z).
```

Consequences: the sample positions are `block * scale + shift` with a float shift that is different at every lattice point.
**Not a lattice in x or z; for ShiftedXz the y axis is a lattice only in the sense that `Y = blockY * yScale` is the same for every column** (the wrapped
fraction and floor of `Y * frequency` repeat per column, but X and Z do not, and the permutation lookups mix all three). For ShiftedXyz no axis is a lattice.
The existing request kind 48 (`mc_perlin_fill`) cannot serve either class: it needs per-axis tables shared by a regular grid. They need the point form (`NoiseStack.get`) at 16 independent positions, i.e. the point kernel.
Order of evaluation of the three child samplers does not change values (they write distinct buffers).

### 1.7 `ShiftNoiseFunction`

`COORDINATE_FACTOR = 0.25`, `VALUE_FACTOR = 4.0f`. All three records hold a `Holder<NormalNoise>` and compile via `CompileContext.createNoiseSampler(holder)` (a `Noise`, here a `NoiseStack`):

| Record | Compiled sampler | Volume | Point |
| --- | --- | --- | --- |
| `Shift` (`shift`) | `ConstMulSampler(NoiseFunction$Sampler(noise, 0.25, 0.25), 4.0f)` | Sampler volume (1.3) with scales 0.25, 0.25, then `* 4.0f` per cell by the const-mul op | `noise.get(ix*0.25, iy*0.25, iz*0.25) * 4.0f` |
| `ShiftA` (`shift_a`) | `ConstMulSampler(NoiseFunction$Sampler(noise, 0.25, 0.0), 4.0f)` | same with yScale 0.0 (so Y is `blockY * 0.0 * freq`, a signed zero, then wrap and offset) | same with `iy*0.0` |
| `ShiftB` (`shift_b`) | anonymous `ShiftNoiseFunction$ShiftB$1` | see below | `noise.get((double)iz*0.25, (double)ix*0.25, 0.0) * 4.0f` |

`ShiftB$1.sampleVolume(ctx, buf, vol)`: builds a 2-D volume `v2 = DensityVolume(sizeX' = vol.sizeZ, sizeY' = vol.sizeX, sizeZ' = 1, minX' = vol.minBlockZ, minY' = vol.minBlockX, minZ' = 0, stepX' = vol.stepBlockZ, stepY' = vol.stepBlockX, stepZ' = 1)`,
takes a scoped buffer for it, `fill(0.0f)`, `noise.addToVolume(tmp, v2, 0.25, 0.25, 4.0f)` (so the stack's layer amplitude is `4.0f * layer.amplitude`, the Perlin gets sXZ' = 0.25 * f for BOTH
its x (which is block Z) and y (which is block X) axes and z is the constant block 0), then for z in 0..vol.sizeZ, x in 0..vol.sizeX copies `tmp[indexUnchecked(z, x, 0)]` (= `x + z*sizeX`) with `buf.setRange(vol.indexUnchecked(x, 0, z), vol.sizeY, value)`:
the value is constant over y. The shift noise therefore is evaluated over a 2-D lattice (per column, not per cell), and ShiftB's volume cost is `sizeX * sizeZ` evaluations.

Both A/Shift and B are lattices, so request kind 48 serves them unchanged (what the mod does today through the `PerlinNoise.addToVolume` mixin), provided the host prepares the tables of the 2-D volume for B.
`ShiftB$1.sampleValue` multiplies by `4.0f` after the stack sum; `ConstMulSampler` multiplies each cell by `4.0f`; scaling by a power of two commutes with float rounding, so `4*(sum)` and `sum of (4*amp)*v` agree except for subnormals and overflow (not reachable here).

### 1.8 `BlendedNoise`

`BlendedNoise(xzScale, yScale, xzFactor, yFactor, smearScaleMultiplier)` (a `DensityFunction`, no `Noise`). `createFbmSet(random)`:
`ym = yMultiplier() * smearScaleMultiplier` with `yMultiplier = 684.412 * yScale`;
three `NoiseStack`s from `createFbm(random, firstOctave, smearScale, factor)`: min-limit (`-15`, `ym`, 0.9999847412109375), max-limit (`-15`, `ym`, same), main (`-7`, `ym / yFactor`, 12.75), in that order
(the same `RandomSource` object is consumed by all three). `createFbm(random, firstOctave, smearScale, factor)`:
for `o` from `(-firstOctave + 1) - 1` down to 0 (lacunarity `l` starts 1.0, halves each step; amplitude `a` starts `factor / (2^n - 1)`, doubles each step):
`builder.add(new SmearedPerlinNoise(random, smearScale * l), l, (float)a)` (note: `fudgeYScale = smearScale * l` as double, frequency `l`).
So every layer is a `SmearedPerlinNoise` and the stack class is `NoiseStack$SmearedPerlin`.

`compileSampler(random)`: with `xm = 684.412 * xzScale`, `ym = 684.412 * yScale`:
`min = NoiseFunction$Sampler(minLimitStack, xm, ym)`, `max = NoiseFunction$Sampler(maxLimitStack, xm, ym)`,
`main = NoiseFunction$Sampler(mainStack, xm / xzFactor, ym / yFactor)`, result
`LerpFunction$Sampler(ClampFunction$Sampler(ConstAddSampler(main, 0.5f), 0.0f, 1.0f), min, max)`.
The three noise parts are plain Sampler volumes over smeared stacks: served by kind 48 unchanged (and by `dp_noise_sampler` here); the clamp, const-add and lerp belong to the op fronts.

### 1.9 `EndIslandFunction$Sampler`

Holds a `SimplexNoise` made as `new SimplexNoise(random, true)` after `random.consumeCount(17292)` (offsets forced to 0 by `GradientNoise(random, 0.0)`, permutation from the random stream).
`sampleVolume`: for z, x (not y): `v = sampleValue(ctx, blockX, 0, blockZ)`; `buf.setRange(indexUnchecked(x, 0, z), sizeY, v)`: constant over y.
`sampleValue(ctx, x, y, z) = (getHeightValue(simplex, x/8, z/8) - 8.0f) / 128.0f` with Java `int` division (truncation toward zero).
`getHeightValue(noise, x, z)`: `ax = x/2, az = z/2, rx = x%2, rz = z%2` (int `/` and `%`), `best = -100.0f`; for dx in -12..12, dy in -12..12:
`cx = (long)(ax+dx), cz = (long)(az+dy)`; `if (cx*cx + cz*cz > 4096L && noise.get((double)cx, (double)cz) < -0.9f)`:
`h = (Mth.abs((float)cx) * 3439.0f + Mth.abs((float)cz) * 147.0f) % 13.0f + 9.0f` (float remainder, `frem`), `ox = (float)(rx - dx*2)`, `oz = (float)(rz - dy*2)`,
`v = 100.0f - Mth.sqrt(ox*ox + oz*oz) * h`, `v = Mth.clamp(v, -100.0f, 80.0f)`, `best = Math.max(best, v)`.
625 candidate cells per column, each needing a 2-D simplex sample in double (`SimplexNoise.get(x, z)`: skew by `F2 = 0.5*(sqrt(3)-1)`, `G2 = (3-sqrt(3))/6`, three corner contributions `t = 0.5 - x*x - y*y; t<0 ? 0 : t^4 * gradient.dot(x, y, 0)` in double, `perm % 12` hash, `70.0 * sum`, then `d2f`).
Not a lattice (the simplex cell structure is skewed) and not served by kind 48. **Not built in this front** (see section 3, "not done"): it needs `fmod`-style float remainder, float sqrt, double compares and a 625-way loop per column; the noise itself
is a different function from Perlin, and the whole function is one column per (x, z) at an 8-block grid, so its cost on the host is small next to the Perlin work.

### 1.10 Can the existing lattice kernel (kind 48, `mc_perlin_fill`) serve each sampler unchanged?

| Sampler | Lattice kernel unchanged? | Why |
| --- | --- | --- |
| `NoiseFunction$Sampler.sampleVolume` | yes (this is what runs today) | regular grid; the host builds the per-axis tables with the scale product `xzScale * freq`; `buf.fill(0)` and the layer-order float adds are done by whoever accumulates the pieces (1.3) |
| `NoiseFunction$Sampler.sampleValue` | no | single point, wrong multiplication order, no lattice |
| `ShiftNoiseFunction$Shift`, `$ShiftA` volume | yes | Sampler with scales 0.25 / 0.25 or 0.25 / 0.0 (then a const-mul op) |
| `ShiftNoiseFunction$ShiftB` volume | yes, if the host prepares the 2-D swapped volume tables | 2-D lattice; the y-broadcast is a copy |
| their `sampleValue` | no | point form |
| `BlendedNoise` (three samplers) | yes | smeared lattices; the y tables carry the fudge (`FillBlock` does this) |
| `ShiftedXzSampler`, `ShiftedXyzSampler` volume and value | no | per-cell float shifts break the grid: needs the point kernel |
| `EndIslandFunction$Sampler` | no | Simplex noise, not Perlin |
| any form where the host does the double-precision axis work | yes, but the host stays in the loop | for a program resident on the card the axis tables (wrap, floor, fraction, smoothstep, smeared division) must be made on the card: the deliverables below do that |

## 2. What was built

| File | Content |
| --- | --- |
| `src/card/dp/noise_knc.h` | card helpers with host twins: float64 compare/select/broadcast, floor to int32, int32 and float32 to float64, float64 to float32, join/split of halves, 16-entry table pick, fma |
| `src/card/dp/noise.h`, `noise.c` | params block, `dp_noise_check`, volume kernels `dp_noise_sampler`, `dp_noise_shiftb`, `dp_noise_shifted_xz`, `dp_noise_shifted_xyz`; point kernels `dp_noise_points` (PerlinNoise.get / SmearedPerlinNoise.get of one layer, per-point double coordinates), `dp_noise_stack_points`, `dp_noise_sampler_points`, `dp_noise_shiftb_points`, `dp_noise_shifted_points` |
| `mod/.../dp/noise/NoiseBlock.java` | host-side builder of the params block (plain Java, no game class) |
| `out/harness/noise/NoiseGate.java`, `gateshim.c`, `libnoisegate.so`, `Census.java` | the gate (java.lang.foreign into the host build), the census tool |

Design: the double precision coordinate path IS built from vector instructions (no step stays on the host): wrap by compare/select and a floor through
`vcvtfxpntpd2dq` (rounding 1, down), `vcvtdq2pd`, the fraction by a double subtract, `vcvtpd2ps` for the float. The one double division (smeared y) uses the host-computed
reciprocal plus two fma (Markstein). The lattice kernels build the per-axis tables on the card and call the proven `mc_perlin_fill` per tile (acc = acc + amp'*value per layer, as the game's buffer).
The point kernels use the point order of the gradient dot and of the scale products (1.3, 1.4).

## 3. Final report

Gate (host build, clang, against the game, seed 20261115, all seven presets, log `logs/gate/20261115-061537-noise-gate-host.txt`, command in its header): total compared 35,049,008, different 0, PASS.

| Form | compared | different | control (reversed first permutation table) |
| --- | --- | --- | --- |
| NoiseFunction$Sampler sampleVolume (chunk, far chunk at 30e6 blocks, coarse 4, coarse 8, odd 7x37x5) | 22,329,231 | 0 | 10,926,230 of 10,928,128 differ |
| NoiseFunction$Sampler sampleValue | 357,000 | 0 | 356,912 of 357,000 |
| ShiftedXzSampler volume / value (real shift noises) | 3,011,535 / 45,000 | 0 / 0 | all differ |
| ShiftedXyzSampler volume / value (built from real parts; no preset reaches it) | 3,011,535 / 45,000 | 0 / 0 | all differ |
| ShiftB$1 volume / value | 602,307 / 9,000 | 0 / 0 | all differ |
| PerlinNoise.get, SmearedPerlinNoise.get (raw doubles incl. wrap region) | 851,968 / 573,440 | 0 / 0 | all differ |
| NoiseStack.get | 212,992 | 0 | 212,926 of 212,992 |
| division t / fudge by fma (host twin) | 4,000,000 | 0 | 1 of 1 |
| stray writes past n (595+75+75+15 volumes) | 0 | 0 | - |

Noises reached: 131 NoiseStack$Perlin and 21 NoiseStack$SmearedPerlin stacks, 614 Perlin and 280 Smeared layers. The earlier run of the same gate (control = swap of two entries) showed no control difference for ShiftB volume (only 256 points); the control was strengthened, the gate itself unchanged.

Card assembly (`logs/gate/20261115-061449-noise-card-asm.txt`): compiles with zero diagnostics; x87 count 0; external calls only `mc_gather16` and `mc_perlin_fill` (the lattice fill, intended composition); no libc call; vector instructions: vmovaps, vpxord, vmulpd, vmulps, vpermd, vcvtdq2pd, vbroadcastsd, vaddpd, vsubpd, vaddps, vcvtfxpntpd2dq, vpandd, vpaddd, vcvtpd2ps, vblendmpd, vpbroadcastd, vcmpltpd, vcmplepd, vbroadcastss, vsubps, vcvtps2pd, vfmadd213pd, vpmulld. Stack: dp_noise_sampler frame 12,032 B plus lattice_tile 3,328 B plus mc_perlin_fill: about 16 KB a thread.

NOT verified, needs the coordinator on the card (rule 3): every card body in `noise_knc.h`. Assumed and unchecked: `vcvtfxpntpd2dq` immediate 1 floors and fills lanes 0..7 under mask 0x00FF; `vcvtpd2ps` fills lanes 0..7 and rounds to nearest even under the default MXCSR; `vcvtps2pd` and `vcvtdq2pd` read lanes 0..7; `vcmppd` predicates 1 and 2 are false on NaN; `vblendmpd` operand order as for `vblendmps`; `vpermd` with a register source and a mask. Nothing here has run on the card; the host results prove the algorithm, not the instructions.

Not done: EndIslandFunction$Sampler (simplex noise, float remainder, 625-way loop per column; decoded in 1.9, no kernel); no kernel for the NormalNoise construction (host, once per noise); farlands debug flag unsupported; inputs with |coordinate| above 2^55 or NaN differ from Java (documented in the helpers); the volume kernels take no scratch from the caller and need about 16 KB of stack.

Shared files: nothing changed. Wishes: the worker needs a request kind that carries a noise params block (`dp_noise_check` is its check), and a stack budget of at least 16 KB per thread for the noise kernels.
