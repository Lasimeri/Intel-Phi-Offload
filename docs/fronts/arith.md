# Front arith: the elementwise operations of the density program

Scope: the sampler classes of `net.minecraft.world.level.levelgen.densityfunction` named in the brief
(`op.BinaryFunction$*`, `op.UnaryFunction$*`, `op.ClampFunction$Sampler`, `op.LerpFunction$*`,
`op.RangeChoiceFunction$*`, `op.IntervalSelectFunction$*`, `op.RoundFunction$*`, `op.PowFunction$*`,
`generator.ConstantFunction$Sampler`). Everything below was read with
`javap -p -c -constants -cp ~/.minecraft/versions/26.3/26.3.jar '<class>'` (dumps and the scripts that
made them: `out/harness/arith/dump/`, `out/harness/arith/dump.sh`, `show.sh`). Game 26.3.

## 1. How a volume form works (decoded from `DensityBuffer`, `ScopedDensityBuffer`, `SamplerContext`)

- `DensityBuffer` holds `float[] values` and `size`. `set(i, f)` stores. `addTo(i, f)` is
  `values[i] = values[i] + f` (the stored value is the LEFT operand of the add). `fill(f)` is `Arrays.fill`.
- A sampler's `sampleVolume(ctx, out, vol)` makes every child write into a buffer (a child OVERWRITES
  the buffer it is given) and then combines buffers lane by lane in a loop `i = 0 .. out.size() - 1`.
  The first child writes straight into `out`; every further child writes into a buffer from
  `ctx.acquireBuffer(vol)` (a `ScopedDensityBuffer`, closed after the loop). So every volume form is a
  pure lane-wise function of its children's buffers: lane i of the result depends on lane i of the
  inputs and nothing else. That is what makes a 16-lane kernel exact.
- Index of lattice point (x, y, z): `y + (x + z * sizeX) * sizeY` (`DensityVolume.indexUnchecked`).
- The `sampleValue` form (one point) is a different method and in several classes differs from the
  volume form (section 3). The kernels here are the VOLUME forms (a chunk fill calls `sampleVolume`);
  the gate compares `sampleVolume` only.
- Kernel inputs, in the order the children are declared in the class and the kernel header
  `src/card/dp/arith.h` lists. Where the volume form evaluates a child into `out` first and combines
  later, the kernel gets the same child as `in[0]`; `out` may alias `in[0]` (gate: alias runs).

## 2. Decode, per sampler (volume form, value form, and how they differ)

Notation: `l`, `r` are the left and right child values of a lane, `x` an input, floats (binary32, Java
strict IEEE, no fused multiply-add anywhere in these classes). "Java compare" means the bytecode
`fcmpl`/`fcmpg` plus a branch: every compare involving NaN is false for `<`, `<=`, `>`, `>=`, `==`.

### BinaryFunction (record fields `left`, `right`)

| class | volume form | value form | shared / differs |
| --- | --- | --- | --- |
| `AddSampler` | `out[i] = out[i] + right[i]` (`addTo`) | `left + right` (`fadd`) | same operation, operand order l + r |
| `SubSampler` | `out[i] = out[i] + (-right[i])` (`fneg` then `addTo`) | `left - right` (`fsub`) | l + (-r) equals l - r in IEEE (also for zeros); NaN sign may differ |
| `MulSampler` | `out[i] = out[i] * right[i]` (`fmul`) | if `left == 0` return `0.0f` (`fcmpl`), else `left * right` | DIFFERS: value form returns +0 for a zero left even when right is NaN or infinite; volume form multiplies |
| `DivSampler` | `out[i] = out[i] / right[i]` (`fdiv`) | if `left == 0` return `0.0f`, else `left / right` | DIFFERS: same short cut as Mul (0 / 0 is +0 in the value form, NaN in the volume form) |
| `MinSampler` (+ `rightMinValue`) | `r = right[i]; if (r < out[i]) out[i] = r` (`fcmpg`, `ifge` skips) | `l = left; if (l <= rightMinValue) return l; else Math.min(l, right)` | DIFFERS. Volume: NOT Math.min. `r < l ? r : l`: NaN r keeps l, NaN l keeps l (compare false); -0 vs +0: r = -0, l = +0 keeps +0 (Math.min would give -0). |
| `MaxSampler` (+ `rightMaxValue`) | `r = right[i]; if (r > out[i]) out[i] = r` (`fcmpl`, `ifle` skips) | `l >= rightMaxValue ? l : Math.max(l, right)` | DIFFERS, same remarks as Min (volume is `r > l ? r : l`) |
| `ConstAddSampler(left, c)` | `out[i] = out[i] + c` (`addTo`) | `left + c` | same |
| `ConstSubSampler(c, right)` | `out[i] = c - out[i]` (`fsub`; the constant is the LEFT operand) | `c - right` | same |
| `ConstMulSampler(left, c)` | `out[i] = out[i] * c` | `left * c` | same |
| `ConstDivSampler(c, right)` | `out[i] = c / out[i]` (constant is the dividend) | `c / right` | same |
| `ConstMinSampler(left, c)` | `if (c < out[i]) out[i] = c` (`fcmpg`) | `Math.min(left, c)` | DIFFERS (compare form vs Math.min), same as MinSampler |
| `ConstMaxSampler(left, c)` | `if (c > out[i]) out[i] = c` (`fcmpl`) | `Math.max(left, c)` | DIFFERS |

The record fields of `ConstSub` and `ConstDiv` are `(float left, DensitySampler right)`; of the other
four `(DensitySampler left, float right)`.

### UnaryFunction (record field `input`; volume and value forms are the SAME operation)

| class | operation per lane | NaN, zero, infinity |
| --- | --- | --- |
| `AbsSampler` | `Math.abs(float)`: clears the sign bit | NaN keeps its payload with sign 0; -0 -> +0; -inf -> +inf |
| `SquareSampler` | `Mth.square(x) = x * x` | sign lost; inf*inf = inf; NaN stays |
| `CubeSampler` | `Mth.cube(x) = (x * x) * x`, in that order | rounding after the square, then after the product; sign of x kept |
| `NegateSampler` | `fneg`: flips the sign bit | NaN sign flipped, -0 <-> +0 |
| `ReciprocalSampler` | `1.0f / x` (`fdiv`) | 1/+0 = +inf, 1/-0 = -inf, 1/inf = 0 with sign, NaN stays; denormal input can overflow to inf |
| `SignSampler` | `Math.signum(float)` | +-0 and NaN returned unchanged; every other value copysign(1, x) (so +-inf give +-1) |
| `SqrtSampler` | `Mth.sqrt(x) = (float) Math.sqrt((double) x)` | negative (including -inf) gives NaN, -0 gives -0, +inf gives +inf; correctly rounded (double rounding from 53 to 24 bits is innocuous for sqrt) |
| `LogSampler` | `(float) Math.log((double) x)` | not reproduced, section 5 |
| `LeakyReLUSampler(input, negativeFactor)` | `apply(f, v) = v > 0 ? v : v * f` (`fcmpl`, `ifle`) | NaN: `v > 0` false, so v * f = NaN; -0: v * f (f times -0) |
| `SqueezeSampler` | `c = Mth.clamp(v, -1.0f, 1.0f); c / 2.0f - Mth.cube(c) / 24.0f` | `Mth.clamp(v, lo, hi) = v < lo ? lo : Math.min(v, hi)`; NaN passes through (v < lo false, Math.min NaN); the two divisions are real `fdiv` (24 is not a power of two) and the subtraction is `fsub` of the two rounded quotients |

### Other classes

| class | volume form (decoded) | value form | note |
| --- | --- | --- | --- |
| `ClampFunction$Sampler(input, min, max)` | `out[i] = Mth.clamp(out[i], min, max)` = `v < min ? min : Math.min(v, max)` | the same call | same. NaN min or max handled by the same compare and `Math.min`. |
| `LerpFunction$Sampler(alpha, first, second)` | children evaluated into out (alpha), buf1 (first), buf2 (second); `t == 0 ? a : t == 1 ? b : Mth.lerp(t, a, b)`; `Mth.lerp(t, a, b) = a + t * (b - a)` | same selection, same `lerp` | same. NaN t falls through to `lerp` (NaN). `t == 0` is true for -0. |
| `LerpFunction$ConstFirstSampler(alpha, first (float), second)` | same with `a = first` | same | in the value form `second` is only sampled when alpha is not 0 |
| `LerpFunction$ConstSecondSampler(alpha, first, second (float))` | same with `b = second` | same | |
| `RangeChoiceFunction$Sampler(input, minInclusive, maxExclusive, whenInRange, whenOutOfRange)` | out = whenInRange; buf4 = input; buf5 = whenOutOfRange; per lane `v = input; if (v >= min && v < max) keep out else out[i] = buf5[i]` | same test, one branch sampled | NaN v (and NaN bound) is out of range (`fcmpl` gives -1 on NaN, the first branch jumps out) |
| `RangeChoiceFunction$ConstSampler(input, min, max, whenInRange (float), whenOutOfRange (float))` | `out[i] = choose(out[i])`, `choose(v) = v >= min && v < max ? whenInRange : whenOutOfRange` | same | |
| `IntervalSelectFunction$Sampler(input, thresholds[], samplers[])` | input into out; every sampler into its own buffer; `out[i] = buf[selectSamplerIndex(out[i])][i]` | same index, one sampler sampled | `selectSamplerIndex(v)`: first `j` with `v < thresholds[j]`, else `samplers.length - 1`. NaN v: every compare false, so the last sampler. |
| `IntervalSelectFunction$SingleThresholdSampler(input, threshold, ifBelow, ifAbove)` | `out[i] = v < threshold ? ifBelow[i] : ifAbove[i]` | same | NaN v gives ifAbove |
| `RoundFunction$Sampler(type, input, multiple)` | `apply(v, m) = m == 0 ? v : roundToInteger(v / m, type) * m` (m == 0 is a `fcmpl` compare: NaN m is NOT zero) | same | |
| `RoundFunction$IntegerMultipleSampler(type, input)` | `roundToInteger(v, type)` | same | |
| `RoundFunction.roundToInteger(f, type)` | FLOOR: `(float) Math.floor((double) f)`. ROUND: `(float) Math.round(f)` (the `int` result converted back). CEIL: `(float) Math.ceil((double) f)`. TRUNCATE: `f > 0 ? floor : ceil` (both through double) | | ROUND has int semantics: NaN gives 0, results saturate at the int range (so +inf and values >= 2^31 give 2147483648.0f, values <= -2^31 give -2147483648.0f), and zero is always +0 (an int has no -0). FLOOR, CEIL, TRUNCATE are exact and keep the sign of a zero result (`Math.ceil(-0.3)` is -0.0, `Math.floor(-0.0)` is -0.0). Type ordinals: FLOOR 0, ROUND 1, CEIL 2, TRUNCATE 3. |
| `PowFunction$Sampler(base, exponent)` | `(float) Math.pow((double) b, (double) e)` | same | section 5 |
| `PowFunction$ConstBaseSampler(double base, exponent)` | `(float) Math.pow(base, (double) e)` | same | the base is a `double` field |
| `PowFunction$ConstExponentSampler(base, double exponent)` | `(float) Math.pow((double) b, exponent)` | same | the exponent is a `double` field |
| `ConstantFunction$Sampler(float value)` | `out.fill(value)` (`Arrays.fill`) | `value` | same |

## 3. Where the volume form is not the value form (summary)

`Mul`, `Div` (zero left short cut), `Min`, `Max`, `ConstMin`, `ConstMax` (compare form versus `Math.min`
and `Math.max`, and the `rightMinValue` / `rightMaxValue` short cut). Every other class computes the same
function in both forms. The kernels follow the volume form. A caller that evaluates a program point by
point (`sampleValue`) must not use them for those six classes.

## 4. The kernels (`src/card/dp/arith.c`, `arith.h`, `arith_knc.h`)

Thirty-two kernels `dp_arith_<operation>` of type `dp_kernel`, each with `dp_arith_<operation>_check`.
Built on `kncv.h` plus two estimate builtins (below); one source for host (clang) and card.

- Bit exactness choices: `abs` and `negate` are integer AND / XOR on the sign bit (not float
  operations), `min`, `max` and the constant forms are compare-and-select (they never touch a value),
  `sub` is `l + (-r)` as the bytecode has it, `lerp` is `a + t * (b - a)` with separate multiply and add.
- Division and square root (no instruction on the card): `arith_knc.h` header comment has the whole
  scheme. Summary: split both operands into mantissa in [1, 2) and exponent (denormals scaled by 2^24
  first), the mantissa quotient from the `vrcp23ps` estimate by one Newton step and one fused residual
  step, then ONE correction by sign tests of the exact fused residual against half an ulp (no tie rule
  is needed: a quotient of two 24-bit numbers is never exactly half way), the exponent assembled in the
  integer domain; results below the normal range are rounded once at 2^-149 from the exact residual
  (ties to even); zeros, infinities and NaN by bit tests. Square root: x = m' 2^(2h), m' in [1, 4),
  `vrsqrt23ps` estimate, coupled Newton step, fused residual, the same sign-test correction, the
  exponent h added in the integer domain (a float square root never overflows or goes denormal).
- Host twin of the estimates: the correctly rounded value moved by up to 2 ulp (`arith_est_mode`, 7
  modes). The proof runs every mode.
- Rounding functions: floor, ceil, truncate and round use only float-to-int and int-to-float convert,
  compares and selects; the convert is fed only lanes with |x| < 2^23 (others enter as 0), so it is always
  in range. A zero result takes the sign of the input (floor, ceil, truncate), round returns +0.
- No scalar float anywhere in `arith.c` and `arith_knc.h` (constants are `static const` one-element
  objects read by broadcast).

## 5. Math.log and Math.pow: what is called, and whether a bit-exact card form is possible

Bytecode: `LogSampler` does `f2d`, `invokestatic java/lang/Math.log:(D)D`, `d2f` (volume and value
forms alike). The three Pow samplers do `invokestatic java/lang/Math.pow:(DD)D` then `d2f`. In the class
file `java.lang.Math.log` and `Math.pow` are one `invokestatic java/lang/StrictMath.log` /
`StrictMath.pow` (fdlibm port in Java), but HotSpot treats both as intrinsics and the language only
bounds their result (within 1 ulp, semi-monotonic), so the JVM may answer with a stub, not with fdlibm.

Measured on this machine (JDK 27.0.1, `LogPowProbe.java`, log `logs/gate/20261115-061110-arith-logpow-probe.txt`):

| | inputs | `Math` differs from `StrictMath` as double | differs after `(float)` |
| --- | --- | --- | --- |
| log | every positive finite float (2,139,095,039) | 13,278,564 (0.62 %) | 0 |
| pow | 200,000,000 seeded float pairs | 12,232,974 (6.1 %) | 0 |

So the double results are NOT reproducible bit for bit between the JVM's routine and fdlibm (the double
form would not be a stable target), but the float results the game stores were identical for every float
input of log and for the whole sample of pow. A bit-exact card form of log therefore is possible in
principle: any double-precision log accurate to well below the 1 ulp of double that separates the two
routines would reproduce the float, and the claim is testable exhaustively on the host (2^31 inputs
against `Math.log`). It was NOT built, for these reasons: it needs a double-precision (float64) log in
the 8-lane vectors, with float to double and double to float converts that `kncv.h` does not list as
proven (and 64-bit integer work is forbidden there), and for pow there is no exhaustive test (two
arguments; the 2e8-pair sample shows 0 float differences, which proves nothing for the other 1e19 pairs).
Decision, stated plainly: `LogSampler`, `PowFunction$Sampler`, `ConstBaseSampler`,
`ConstExponentSampler` STAY ON THE HOST. No kernel exists for them. Cheap partial cases if the census
asks: pow with exponent 1 or 2 (`x * x` in double rounds to the same float as `x * x` in float, a
float multiply), not built.

## 6. Gates (all run on the host; nothing ran on the card)

Every number below is a measurement; the command and the log path are beside it. "Control" is one input
lane (or the constant) perturbed so the comparison must report a difference.

| gate | what | compared | different | control | log |
| --- | --- | --- | --- | --- | --- |
| `ArithGate` (the game) | 32 kernels, 93 rows (division family under 7 estimate modes), game sampler classes via reflection with stub children, `sampleVolume` bit for bit; plus an in-place run (out = in[0]) | 355,166,288 | 0 | seen in all 93 rows (>= 1) | `logs/gate/20261115-061457-arith-gate-game-final.txt` |
| `arith_proof` classes | division, reciprocal, sqrt kernels vs host IEEE binary32, 25 operand classes x 7 estimate modes at 10,485,760 each, plus exhaustive sqrt over [1, 4) and over [0, 2^-125), per mode | 2,069,889,024 | 0 | 1 of 1 | `logs/gate/20261115-060607-arith-proof-div-sqrt.txt` |
| `arith_proof all` | reciprocal and sqrt over EVERY one of the 2^32 float bit patterns, estimate modes 0 to 4 | 5 x 2 x 4,294,967,296 = 42,949,672,960 | 0 | 1 of 1 | `logs/gate/20261115-060721-arith-proof-all-2e32.txt` |
| `arith_checks` | the dp_check functions | 33 | 0 wrong | n/a | `logs/gate/20261115-061537-arith-checks.txt` |
| `LogPowProbe` | how reproducible Math.log / Math.pow are | 2,139,095,039 + 200,000,000 | see section 5 | n/a | `logs/gate/20261115-061110-arith-logpow-probe.txt` |

The earlier full run of `ArithGate` (`20261115-060753-arith-gate-game.txt`) has the same counts.

How the gate sees a bug (mutations, done in a scratch copy, not in the tree): removing the division
correction (`iq = sel_i(up, ...)`) gave different results in the mantissa-edge, special and mixed classes
(315, 565, 168 of 65,536 in mode 3); flipping the tie parity of the denormal path gave 841 and 154 different
in the special and mixed classes. Removing the SQUARE ROOT correction gave 0 different in every mode on
the exhaustive range: the Newton step with the fused residual is already correctly rounded for every
mantissa under every emulated estimate error of 2 ulp, and the sign-test correction is a guard that did
not fire in any measurement (kept: it costs about 12 vector operations and protects against an estimate
worse than the 2 ulp emulated; the hardware's own is below 1 ulp).

The NaN lanes: a NaN produced by the kernel and a NaN produced by the game count as equal (the game stores
floats; no code reads the payload). The count of lanes where both are NaN with different bits is printed
(`NaN payload only`); it is not zero for sub, add (inputs with two NaNs of different payload), the
rounding family (the game's double-to-float canonicalises) and clamp.

Denormals: the host test includes denormal inputs and results throughout (bits, denormal and
underflow classes: 111,515,503 denormal results in the division classes alone). On the card the
generic vector operations were proven to keep denormals (`logs/gate/20261115-053530-knc-generic-vector-final-clang-card.txt`:
f_add, f_sub, f_mul, f_fma, "denormal involved ... differing 0"); the two estimate instructions and the
compare, convert and select forms on denormal operands were NOT run on the card by this front.

## 7. Card proof (assembly only)

`logs/gate/20261115-061450-arith-card-asm.txt`, the command of
INDEX section 1.8, compiler exit status 0 with `-Wall -Wextra -Werror`, zero diagnostics.

| measure | value |
| --- | --- |
| assembly lines | 3,105 |
| x87 instructions (the grep of 1.8) | 0 |
| calls | 0 (not even `mc_gather16`; no kernel gathers) |
| functions | 64 = 32 kernels + 32 checks |
| vector instruction lines | 1,081, 33 distinct mnemonics |
| estimate instructions | 5 `vrcp23ps` (div, const_div, reciprocal, squeeze, round), 1 `vrsqrt23ps` (sqrt) |
| fused multiply-add | `vfmadd213ps` (36) |
| other | vaddps, vsubps, vmulps, vcmp{eq,lt,le,unord}ps, vblendmps, vpblendmd, vpcmp{eq,lt}d, vpaddd, vpsubd, vpandd, vpord, vpxord, vpsllvd, vpsravd, vpminsd, vpmaxsd, vcvtfxpntps2dq, vcvtfxpntdq2ps, vgminps, vbroadcastss, vpbroadcastd, vmovaps |
| spills | `vpackstore` / `vloadunpack` pairs (23 each) only inside the large division, reciprocal, round, squeeze and sqrt kernels (register pressure of the 32 zmm registers) |

`vgminps` appears twice (the clamp and squeeze `Math.min`), through `jmin_f` of `kncv.h`.

## 8. Not done, failed, unverified

- Not on the card: nothing of this front ran on the card (rule 3). The card-side form of every kernel is
  proven only to compile for the card with no x87 and no call, and the host twin proves the algorithm.
  UNVERIFIED on the card: that the real `vrcp23ps` and `vrsqrt23ps` fall inside the 2 ulp the host
  emulation covers (the manual says below 1 ulp; measured 0.899 and 0.704 ulp on the card in a memory
  note of an earlier project); that `vcvtfxpntps2dq` truncation (kncv.h says it does) and the compare and
  select helpers behave on denormal lanes; the speed of the division (148 vector instruction lines in `dp_arith_div`, 71 in `dp_arith_sqrt`, static counts from the assembly, of which the below-normal path of the division is a branch taken under `k_any`;
  no speed was measured).
- Not built: `LogSampler`, `PowFunction$Sampler`, `ConstBaseSampler`, `ConstExponentSampler` (section 5).
- Not done: the `sampleValue` forms (section 3). A kernel for the point form of Mul, Div, Min, Max,
  ConstMin, ConstMax would differ from these.
- The sqrt sign-test correction never fired (section 6); its card-side behaviour is untested but cannot
  change a result the Newton step already has right when it does not fire.
- `IntervalSelectFunction$Sampler` with `samplers.length` not equal to `thresholds.length + 1`: the check
  accepts `nthr <= nsamp - 1` (the game throws an exception for `nthr > nsamp - 1` when a lane picks a
  missing sampler); the gate runs `nsamp = nthr + 1` and `nsamp = nthr + 2`.
- Expected versus happened: the first division attempt passed every gate on the first run (an unusual
  result, so the three mutations of section 6 were run to prove the gate can see a wrong division).

## 9. What this front needs changed in shared files

- `docs/mkindex.sh` must be re-run so INDEX part 3 and 4 list the new files (`arith.c`, `arith.h`,
  `arith_knc.h`, this note).
- The coordinator's worker needs a table from sampler class to kernel and params builder (the doc comments
  of `arith.h` carry the class, `nin` and the order of inputs) and must call `dp_arith_<op>_check` on every
  params block before any thread follows it (`mc_check` rule). `dp_arith_intervalselect` has a table at
  `thr_off` inside the block; every other params is a fixed struct.
- The build for the card must compile `arith.c` with the flags of INDEX 1.8 (`-DKNCV_CARD`) and link it with
  `mcgather.S` only if another front needs it (arith needs nothing from it). The host build (gates) needs
  `-lm` (the estimate twin uses `sqrt`) and defines the two host-only globals `arith_est_mode` and
  `arith_est_seed` (they exist only without `-DKNCV_CARD`; the card has no such symbol).
- `kncv.h` header text says division and square root must be left out of kernels: after this front
  `arith_knc.h` provides `arith_div(v16f, v16f)` and `arith_sqrt(v16f)` (correctly rounded, proven) for other
  fronts to include. Note for the coordinator: the correctly rounded `arith_div` and `arith_sqrt` take 148 and 71 vector instruction lines (static, from the assembly)
  so a program should replace a division by a constant only where bit exactness
  against the game's `fdiv` is needed (a multiplication by a reciprocal is NOT bit-equal to a division).
- `mcdensity.h` says a kernel "calls nothing outside its own file except the helpers of kncv.h": `arith.c`
  also includes `arith_knc.h` (its own front's header), which only uses kncv.h and two compiler builtins.

## 10. Files

| path | what |
| --- | --- |
| `src/card/dp/arith.c`, `arith.h`, `arith_knc.h` | kernels, params, correctly rounded division and sqrt |
| `out/harness/arith/ArithGate.java`, `run-gate.sh` | the game gate |
| `out/harness/arith/arith_proof.c`, `arith_checks.c` | the division / sqrt proofs and the check tests |
| `out/harness/arith/LogPowProbe.java` | Math.log / Math.pow reproducibility |
| `out/harness/arith/dump/`, `dump.sh`, `show.sh`, `cond.sh` | javap dumps and the scripts that made them |
| `out/harness/arith/arith-card.s` | the card assembly |
| `out/harness/arith/libarith.so`, `arith_proof`, `arith_checks`, `classes/` | build outputs |

## 11. Final report (2026-11-15)

Built: `src/card/dp/arith.c`, `arith.h`, `arith_knc.h` (32 kernels with checks; correctly rounded float32
division and square root from the card's `vrcp23ps` / `vrsqrt23ps` estimates and fma, with a host twin);
gates `ArithGate.java` (+ `run-gate.sh`), `arith_proof.c`, `arith_checks.c`, `LogPowProbe.java`; the decode
(sections 1 to 3) and the javap dumps.

Gates (all on the host; count compared, count different, control, log):

| gate | compared | different | control | log |
| --- | --- | --- | --- | --- |
| ArithGate, game samplers, 32 kernels, 93 rows | 355,166,288 | 0 | seen in 93 of 93 rows | `logs/gate/20261115-061457-arith-gate-game-final.txt` |
| arith_proof classes, estimate modes 0 to 6, plus exhaustive sqrt | 2,069,889,024 | 0 | 1 of 1 | `logs/gate/20261115-060607-arith-proof-div-sqrt.txt` |
| arith_proof all: 1/x and sqrt over all 2^32 patterns, modes 0 to 4 | 42,949,672,960 | 0 | 1 of 1 | `logs/gate/20261115-060721-arith-proof-all-2e32.txt` |
| arith_checks | 33 | 0 | n/a | `logs/gate/20261115-061537-arith-checks.txt` |
| LogPowProbe | 2,139,095,039 (log), 200,000,000 (pow) | 0 float differences Math vs StrictMath; 13,278,564 and 12,232,974 as double | n/a | `logs/gate/20261115-061110-arith-logpow-probe.txt` |

Card assembly (`logs/gate/20261115-061450-arith-card-asm.txt`): zero diagnostics, x87 count 0, calls 0,
1,081 vector instruction lines of 33 distinct mnemonics (vfmadd213ps 36, vrcp23ps 5, vrsqrt23ps 1).

Division and square root: both are built correctly rounded and proven; neither stays on the host.
Log and pow stay on the host (section 5): the JVM's double results differ from fdlibm in 0.62 % (log) and
6.1 % (pow, sample) of cases, yet the float results never differed; a bit-exact card log is possible in
principle and was not built.

Not done, expected versus happened: nothing ran on the card; no card speed measured; the `sampleValue`
forms are not kernels; log and pow have no kernel (section 8). Needed in shared files: section 9.
