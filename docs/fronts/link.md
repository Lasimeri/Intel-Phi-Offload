# Front `link`: the whole density program on the real kernels

Owner paths: `src/card/dp/link.{c,h}`, `out/harness/link/`, `mod/src/main/java/io/github/lasimeri/phioffload/dp/link/`, `docs/fronts/link.md`, `logs/gate/*-link-*.txt`; since the second wave also
the flatten front's files (`src/card/dp/flatten.{c,h}`, `dp/flatten/{Flattener,SamplerTree}.java`, `out/harness/flatten/`). Game 26.3. Every number below names the log it came from.

## 1. Opcode against kernel

The table says which function runs an opcode, which params struct that function reads, and what the Flattener wrote before this front (the mismatch) and writes now.
"Kernel" means the entry of `dp_link_kernels` (`src/card/dp/link.c`). The params struct of a node is exactly the kernel's own struct (the kernel's header is the authority).

| Opcode (value) | Kernel (front, function) | Params struct the kernel reads | Mismatch found, and what was done |
| --- | --- | --- | --- |
| HOST (0) | none: host register `host_regs[slot]` | `dp_p_host` (reason, slot, name) | none |
| CACHE (1), BLEND_DENSITY (67), CONTEXT (68) | none: alias of input 0 (`DP_NF_ALIAS`), no copy | none (CACHE: id) | none |
| CONSTANT (2) | arith, `dp_arith_constant` | `dp_arith_constant {float value}` | none: first word, `dp_p_f1.c` |
| NOISE (3) | noise, `dp_noise_sampler` | `dp_noise_params` head (64 B) + layers (128 B each) + permutation tables (1,024 B each) = the whole `NoiseBlock` | MISMATCH: the Flattener wrote `{xzScale, yScale, noise_slot}` and kept the noise object in a slot list; the kernel needs the tables. FIXED: `Flattener.noiseSpec` writes `NoiseBlock` (through `dp/link/NoiseReader`, which reads the game's `NoiseStack`) into the node's params; equal blocks share one offset |
| NOISE_SHIFTED_XZ (4), NOISE_SHIFTED_XYZ (5) | noise, `dp_noise_shifted_xz`, `dp_noise_shifted_xyz` | same block; inputs shiftX, (shiftY), shiftZ | same mismatch, same fix |
| SHIFT_B (6) | noise, `dp_noise_shiftb` | same block (scales 0.25 and 0.25, amplitude 4.0f) | same mismatch, same fix |
| END_ISLAND (7) | none (`EndIslandFunction$Sampler`: simplex noise, float remainder, 625 way loop per column; noise front: "no kernel") | n/a | host node, reason `DP_HOST_NOKERNEL` (was an opcode with slot params; no kernel could ever run it) |
| DISTANCE_TO_POINT (8) | interp, `dp_interp_distance` | `dp_interp_distance {x, y, z, metric}` | none: same four words; the metric ordinals (EUCLIDEAN, EUCLIDEAN_SQUARED, MANHATTAN, CHEBYSHEV) equal `DP_DIST_*` |
| GRADIENT_CLAMPED (9), _REPEAT (10), _MIRRORED (11) | interp, `dp_interp_gradient` (one function, mode in params) | `dp_interp_gradient {mode, axis, from, a, b, from_value, factor, pad}` (32 B) | MISMATCH: the Flattener had no `mode` word (axis first), every field one word early; the opcode told the mode. FIXED: the Flattener writes the kernel's struct, `mode` = 0, 1, 2 for the three classes; `dp_p_grad` now equals it; `flatten.c` checks mode against the opcode |
| ADD, SUB, MUL, DIV, MIN, MAX (16 to 21) | arith, `dp_arith_add` ... `dp_arith_max` | `{uint32 reserved}`; the Flattener writes none for ADD to DIV and 16 B (the game's `rightMinValue` or `rightMaxValue`) for MIN and MAX | none: the kernels do not read params. MIN and MAX: the game's volume form is the compare `r < l ? r : l` and does not use the bound; the written float is ignored |
| CONST_ADD, CONST_SUB, CONST_MUL, CONST_DIV, CONST_MIN, CONST_MAX (22 to 27) | arith, `dp_arith_const_*` | `{float c}` | none: first word |
| ABS, SQUARE, CUBE, SQRT, NEGATE, RECIPROCAL, SQUEEZE, SIGN (32 to 38, 40) | arith, `dp_arith_*` | none | none |
| LOG (39) | none: `Math.log`, a JVM routine whose double result is not derivable from the bytecode (arith.md section 5) | n/a | host node, reason `DP_HOST_NOKERNEL` (no preset has one: 0 nodes in 953) |
| LEAKY_RELU (41) | arith, `dp_arith_leakyrelu` | `{float factor}` | none |
| CLAMP (48) | arith, `dp_arith_clamp` | `{float lo, hi}` | none: `dp_p_f2` |
| LERP (49), LERP_CONST_FIRST (50), LERP_CONST_SECOND (51) | arith, `dp_arith_lerp`, `_lerp_cfirst`, `_lerp_csecond` | none, `{first}`, `{second}` | none; input orders agree (alpha, first, second / alpha, second / alpha, first) |
| POW (52), POW_CONST_BASE (53), POW_CONST_EXP (54) | none: `Math.pow` (arith.md section 5) | n/a | host nodes, reason `DP_HOST_NOKERNEL` (0 nodes in 953) |
| RANGE_CHOICE (55), RANGE_CHOICE_CONST (56) | arith, `dp_arith_rangechoice`, `dp_arith_rangechoice_const` | `{lo, hi}`, `{lo, hi, in_range, out_of_range}` | none: `dp_p_range` has the same four floats |
| ROUND (57), ROUND_INT_MULTIPLE (58) | arith, `dp_arith_round`, `dp_arith_intmult` | `{int32 type}` | none: `RoundFunction$Type` ordinals (FLOOR, ROUND, CEIL, TRUNCATE) equal `DP_ARITH_*`. Not in any preset |
| INTERVAL_SELECT (59) | arith, `dp_arith_intervalselect` | `{nthr, nsamp, thr_off, reserved}` + float thresholds at `thr_off`; nin = 1 + nsamp | MISMATCH: the Flattener wrote `{n, pad[3], thr[8]}`. FIXED: it writes `{n, n + 1, 16, 0}` then the thresholds at byte 16; `flatten.c` checks `nthr + 1 == nsamp` and `nin == nsamp + 1` |
| INTERVAL_SINGLE (60) | arith, `dp_arith_singlethreshold` | `{float threshold}` | none |
| SPLINE (61) | spline, `dp_spline_eval` | the `dp_spline_head` block (magic, ops, tables) of `SplineFlattener` | MISMATCH: the Flattener wrote its own layout (`{ncoord, nnodes, nodes_off}` and 32 B records in preorder). FIXED: `Flattener.spline` calls `SplineFlattener.flatten` and takes its `params` and its `coordinates` (the node's inputs, in the kernel's order); a spline the kernel's table rules refuse becomes a host node (reason `DP_HOST_REFUSED`, none occurs) |
| INTERPOLATED (62) | interp, `dp_interp_cell` through the adapter `k_interpolated` in `link.c` | `dp_interp_cell {cell_xz, cell_y, inv_xz, inv_y, struct dp_vol corner}` | MISMATCH: the kernel's params carry the corner volume, a function of the request volume that no program can hold. FIXED by adapter: the program carries the first 16 bytes (already the Flattener's layout); the adapter calls `dp_interp_cell_plan(v, ...)`, builds the 80 byte struct on the stack and calls the kernel (the kernel recomputes the plan and refuses a disagreement with NaN) |
| SLICE_X, SLICE_Y, SLICE_Z, SLICE_XZ (63 to 66) | interp, `dp_interp_slice` (one function, mode in params) | `dp_interp_slice {mode, pad[3]}` | MISMATCH: the Flattener wrote `{x, y, z}` (no mode; the opcode told it). FIXED: it writes `{mode, x, y, z}`; the coordinates sit in the kernel's pad (ignored by the kernel, used by `flatten.c` to check the program's domain constants); `dp_p_slice` equals it |
| (not in the opcode set) FindTopSurface | none by order of this front: `dp_interp_top` exists but "NOT bit exact for a tree that holds an interpolation" (interp.md), and the game's `chunkSurfaceLevel` density does hold one | n/a | host node, reason `DP_HOST_POINTWISE` (6 nodes in 953); NOT overcome |
| (not in the opcode set) ContextBound, unfolded | none | n/a | host node `DP_HOST_CONTEXT`; folded (`Flattener.flatten(root, true)`) it is `DP_OP_CONTEXT`, an alias of its fallback |

Kernels that exist and no opcode reaches: `dp_interp_value` (the point form of the interpolation), `dp_interp_top`, the point kernels of noise, `dp_arith_*` have all their opcodes.

### 1.1 What `link.c` asserts

`link.c` has `_Static_assert`s for every offset above (`offsetof` of the flatten view against the kernel's struct, the opcode distances `GRADIENT_*` and `SLICE_*` against the kernel's mode numbers, the magics 0x53504E44 and
0x314C5053). A change of a kernel's struct breaks the build of `link.c`, not the results.

### 1.2 Check path

`dp_program_check_kernels(program, len, dp_link_checks)`: `flatten.c` proves the structure (offsets, inputs, domains, interval counts, slice and cell constants against the domain, the spline `ncoord`, the noise and spline
magics), then each node's own params by the kernel's `dp_check` (`dp_noise_check`, `dp_spline_eval_check`, `dp_arith_*_check`, `dp_interp_*_check`, the adapter's `k_interpolated_check`). A node with no params (`params_len == 0`: ADD,
ABS, ...) is not given to a kernel check (the arith checks demand 4 bytes).

## 2. Files built or changed

| File | What |
| --- | --- |
| `src/card/dp/link.h`, `link.c` (new) | `dp_link_kernels[DP_OP_COUNT]`, `dp_link_checks[DP_OP_COUNT]`, the adapter `k_interpolated`, `dp_density`, `dp_density_arena_bytes`; 13 `_Static_assert`s of layout. Integer code only, no libc, no global written |
| `src/card/dp/flatten.h` (changed) | params views equal to the kernels' structs (`dp_p_grad`, `dp_p_interval`, `dp_p_slice`, `dp_p_noise`, `dp_p_spline`); `DP_HOST_NOKERNEL` (5) and `DP_HOST_REFUSED` (6); `dp_p_noise.noise_slot`, `dp_p_spline` body and `dp_spl_node` removed |
| `src/card/dp/flatten.c` (changed) | `op_info` least params lengths (noise 64, interval 16, spline 64); the structural checks of noise (magic), gradient (axis, mode against the opcode), interval (nthr + 1 == nsamp, nin == nsamp + 1), spline (magic, `len`, `ncoord == nin`), slice (mode and constants); `spline_check` removed (the table rules are `dp_spline_eval_check`'s) |
| `mod/.../dp/flatten/Flattener.java` (changed) | writes the kernels' params (section 1); calls `SplineFlattener` and `NoiseReader`/`NoiseBlock`; Log, Pow, EndIsland become host nodes; equal params blocks are written once; `Result.hostSlot`; the old spline writer (110 lines) removed |
| `mod/.../dp/link/NoiseReader.java` (new) | the game's `NoiseStack` (Perlin and SmearedPerlin layers) to `NoiseBlock`, by reflection (the reading of `NoiseGate.block`) |
| `out/harness/link/` (new) | `LinkGate.java` (the gate), `LinkBench.java` (host timing), `glue.c` (`dpl_prefix`, the bisection entry, gate only), `build-so.sh`, `gate.sh`, `card.sh`, `env.sh`, `libdplink.so`, `asm/` (card assembly of 7 sources) |
| `out/harness/flatten/` (changed) | `Gate.java` params round trip for the new layouts (spline: byte equality with `SplineFlattener`'s block), `ftest.c` (test kernels and mutants for the new layouts), `gate.sh` (compiles the new Java dependencies) |
| `logs/gate/20261115-0645*-link-*.txt`, `20261115-0646*-link-*.txt`, `20261115-064213-link-card-asm.txt` | the gate logs of section 3 |

No kernel source (arith, spline, interp, noise) was edited.

## 3. THE GATE (`bash out/harness/link/gate.sh [preset ["" for all] [seed base]]`)

Shape: for each of 7 presets x 8 router functions x 2 Flattener variants (`fold` false and true) = 112 programs: `Flattener.flatten` of the game's compiled sampler (seed 20261115 + 7 k per preset), the host nodes'
registers filled by the game's own sampler of that node over its domain volume, `dp_density` of `libdplink.so` through `java.lang.foreign`, root register against the game's whole-tree `sampleVolume` on `EMPTY_UNCACHED`,
`Float.floatToRawIntBits`. 29 request volumes a program: 21 chunk volumes (`Boot.chunkVolume`: (3,-7), (0,0), (-1,-1), 17 spread over x, z in about +-600, one at 1,875,000 / -1,875,000), 3 coarse at step 4, 3 at step 8, 2 odd (7 x 40 x 9 at
step 1, 11 x 17 x 6 at steps 2, 3, 5). Controls per program (first volume): (a) one params byte of a kernel node perturbed (a float's exponent bit; for a noise node the first permutation table reversed; when
no byte of a kernel node can change the root, one float of a host register +1.0f), the root must change and the node is named; (b) the magic of the program or of a noise or spline head perturbed, `dp_density` must
refuse (-1), and run again (0) after restoring. On a difference the gate bisects (section 3.2). Build: `clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mavx2 -mfma -fPIC -shared -Isrc/card/dp -Isrc/card
-Isrc/host -o out/harness/link/libdplink.so src/card/dp/{flatten,link,arith,interp,noise,spline}.c src/host/mcperlin_scalar.c out/harness/link/glue.c` (0 diagnostics); Java `javac -Xlint:all -Werror` (0 diagnostics).

Result (`logs/gate/20261115-064531-link-gate.txt`, seed 20261115): 112 programs, 160,454,496 floats compared, 0 different, 0 control failures, PASS. Repeat with seed 777000111 (`logs/gate/20261115-064550-link-gate-seed777000111.txt`)
: same counts, 0 different, PASS. Nodes over the 112 programs: 2,165 = 1,847 kernel (85.3 %) + 283 alias (13.1 %) + 35 host (1.6 %); host nodes by class: ContextBound 25 (the unfolded variant only),
FindTopSurface 6, EndIsland 4. Kernel nodes by opcode: ABS 90, ADD 106, CLAMP 42, CONSTANT 111, CONST_ADD 138, CONST_MUL 252, CONST_SUB 4, CUBE 12, DISTANCE_TO_POINT 4, GRADIENT_CLAMPED 76, INTERPOLATED 44, INTERVAL_SELECT 18,
LEAKY_RELU 12, LERP 26, LERP_CONST_FIRST 40, MAX 28, MIN 30, MUL 24, NOISE 280, NOISE_SHIFTED_XZ 84, RANGE_CHOICE 42, SHIFT_B 48, SLICE_Y 292, SPLINE 24, SQUARE 6, SQUEEZE 14 (26 of the 46 opcodes that have a kernel;
the other 20 appear in no program: SUB, DIV, CONST_DIV, CONST_MIN, CONST_MAX, SQRT, NEGATE, RECIPROCAL, SIGN, LERP_CONST_SECOND, ROUND, ROUND_INT_MULTIPLE, INTERVAL_SINGLE, RANGE_CHOICE_CONST, GRADIENT_REPEAT,
GRADIENT_MIRRORED, NOISE_SHIFTED_XYZ, SLICE_X, SLICE_Z, SLICE_XZ. SUB, CONST_DIV and CONST_MAX are in the census (6, 6, 3 objects) but only inside the density under a FindTopSurface and in the aquifer's trees, which no program here
contains; the others are in no tree of any preset. Their kernels are proven by the arith and interp fronts' gates, not by this one.) Per preset and function (both variants summed; the
first number of a pair is the unfolded, the second the folded variant):

| Preset | Function | Nodes host / fold | Kernel nodes (host / fold) | Alias | Host nodes (host / fold) | Compared (both variants) | Different | Control (fold variant) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

The 6 `chunkSurfaceLevel` programs of the overworld, large_biomes, amplified presets (4 nodes, 3 kernels: slice, interpolated, slice) compute only the three wrapper nodes in C: the `FindTopSurface` register (the game's
own sampler of that node, with the 60 nodes below it) is a host register. The control there is the host register perturbed (92,160 of 98,304 floats changed). That function is NOT computed by the card kernels (section 6).
The 4 `end` programs with an `EndIsland` node (erosion and finalDensity, both variants) are the same case for that one node.

### 3.1 Controls (from the log)

Every one of the 112 programs reports its value control (112 of 112) and its structural control: refused with -1 and runs with 0 after the restore (112 of 112). During the value controls 92 perturbed blocks were refused by a
check instead of changing the result (counted, not hidden: a perturbation that breaks a table rule is a check success; the control then moves on to the next byte). Examples (log lines): overworld depth fold, node #27 CONST_ADD byte +3:
98,304 of 98,304 floats changed; overworld finalDensity host, node #228 RANGE_CHOICE byte +3: 1,211 of 98,304 floats changed; overworld finalDensity fold, node #234 CONSTANT: 98,304 of 98,304; overworld temperature, node #7
NOISE_SHIFTED_XZ first permutation table reversed: 98,304 of 98,304.

### 3.2 The bisection and its control

On a program that differs the gate computes, for the first differing volume, the register of every node by the game's own sampler (each node's inputs are the game's registers) and runs the C prefix of the program ending at
node k (`dpl_prefix` in `glue.c`: `dp_run` over nodes 0..k, root k) for k = 0, 1, ..., reporting the first node whose register differs, with its class, opcode, domain and inputs. Control (every run, overworld finalDensity fold):
one params byte of node #128 (CONST_MUL, the only user of its bytes) is perturbed and the bisection must name that node: `perturbed node #128 CONST_MUL, bisect says: first differing node #128 BinaryFunction$ConstMulSampler (op
CONST_MUL, domain 1, inputs #127:NOISE): 1225 of 1225 floats differ, first at 0: game b9ad4263 kernel f9ad4263`. No real program differed, so no real bisection result exists to report.

Finding while building that control (a design fact, not a defect): equal params blocks share one offset (deduplication in `Flattener.finish`), so a 16 byte block `1.0f` of a CONSTANT and of a CONST_MUL is one block; the first
version of the control perturbed node #119 and the bisection correctly named node #3 (the first node that reads those bytes). The control now picks a node that is the only user of its bytes.

## 4. Host timing (`logs/gate/20261115-064608-link-bench-host.txt`, `java -Xmx1g LinkBench libdplink.so 200 5`)

Overworld `finalDensity`, seed 20261115, fold variant (237 nodes, 0 host nodes), 200 distinct chunk volumes (x, z in +-1000 chunks) a round, 5 rounds, the game's `sampleVolume` and `dp_density` interleaved (the order alternates
by round), one warm-up round of both first, one thread each, `-Xmx1g`. Ryzen 7 5800X; the game's code after the JIT warm-up. `dp_density` includes the program check each call (261,632 byte block) and the copy of the root out.

| Quantity | Game (whole-tree `sampleVolume`, includes the allocation of the 98,304 float buffer) | `dp_density` |
| --- | --- | --- |
| ms a chunk, median of 5 rounds | 5.582 | 3.764 |
| ms a chunk, range of 5 rounds | 5.480 to 5.841 | 3.668 to 4.226 |
| rounds, ms for 200 chunks | 1096.0, 1116.5, 1168.2, 1119.0, 1115.1 | 752.8, 797.1, 845.3, 747.0, 733.7 |

Ratio of medians 1.48 (game / `dp_density`). This is the host build with `-mavx2 -mfma` of code written for 512 bit vectors (clang splits them into two 256 bit halves) and says nothing about the card.
Share that runs in kernels (`LinkBench`, register floats = sum of npad of each node's domain): fold variant: nodes 237 = kernel 210 (88.6 %) + alias 27 (11.4 %) + host 0; register floats 1,849,808 = kernel 1,742,272 (94.19 %)
+ alias 107,536 (5.81 %) + host 0. Unfolded variant (context nodes as host registers): nodes 232 = kernel 205 (88.4 %) + alias 22 (9.5 %) + host 5 (2.2 %); register floats 1,751,376 = kernel 1,643,840 (93.86 %) + alias 9,104 (0.52 %)
+ host 98,432 (5.62 %). Largest kernel shares of the fold variant by register floats: INTERPOLATED 491,520 (5 nodes, 26.6 %), ADD 212,624, ABS 202,960, CONSTANT 202,896, CONST_MUL 130,528, RANGE_CHOICE 105,696, MIN 103,232, MAX 102,000,
SQUEEZE 98,304. Arena 2,364,224 bytes (2.25 MiB, 12 live registers); program 261,632 bytes (the noise tables: 46,656 bytes of params before this front, which kept the noises as slots).

## 5. Card proof (`bash out/harness/link/card.sh`, `logs/gate/20261115-064213-link-card-asm.txt`)

The command of INDEX 1.8 (`-DKNCV_CARD -Isrc/card/dp -Isrc/card`, `-Wall -Wextra -Werror`) on every source of the shared object, the card side of the lattice fill included. Not run on the card (rule 3).

| Source | Compiler diagnostics | Assembly lines | x87 | Calls (all allowed) |
| --- | --- | --- | --- | --- |
| `src/card/dp/flatten.c` | 0 | 2,396 | 0 | its own `al_get`, `al_put`, `check_core`, `dp_vol_derive`, `op_info`, `vcopy` and two indirect calls (the kernel, the check) |
| `src/card/dp/link.c` | 0 | 553 | 0 | `dp_interp_cell_plan`, `dp_interp_cell`, `dp_program_check_kernels`, `dp_run`, `dp_vol_fill` (functions of these files); no vector instruction (integer code) |
| `src/card/dp/arith.c` | 0 | 3,105 | 0 | none |
| `src/card/dp/interp.c` | 0 | 3,687 | 0 | `mc_gather16` x 11 |
| `src/card/dp/noise.c` | 0 | 4,767 | 0 | `mc_gather16` x 16, `mc_perlin_fill` x 1, its own `lattice_tile` x 2 and `perlin_pt` x 6 |
| `src/card/dp/spline.c` | 0 | 961 | 0 | `mc_gather16` x 8 |
| `src/card/mcperlin.c` | 0 | 577 | 0 | `mc_gather16` x 12 |

Total x87 instructions 0. Stack frames read from the assembly (`subq $n, %rsp`): `dp_run` 24,232 bytes (the plan arrays: 64 volumes, 4 tables of 1,024 words), `dp_density` 120, `k_interpolated` 80, `dp_interp_cell` 1,920,
`dp_noise_sampler` and `dp_noise_shiftb` 12,032 (+ `lattice_tile` 3,328 + `mc_perlin_fill`), `dp_spline_eval` 9,408, arith at most 264. The deepest chain (`dp_density` > `dp_run` > noise > `lattice_tile` > `mc_perlin_fill`)
needs about 40 KB of stack on a worker thread.

## 6. Defects, failures, what is not done

Kernel defects found by this gate: none. 160,454,496 floats of 112 programs (and the same count under a second seed) differ in 0; no kernel source was edited, so no front gate was rerun for a kernel change. The defects found were in
the Flattener's params (section 1: spline, noise, interval, gradient, slice, interpolated: six mismatches) and are fixed. After the Flattener and `flatten.c` changes the flatten front's own gates were rerun:
Java `logs/gate/20261115-064421-flatten-java.txt`: 112 programs, 171,857,760 floats, 0 different, 0 control failures, PASS; C `logs/gate/20261115-064512-flatten-c.txt`: `dp_run` against the reference 168,059,136 floats 0 different,
28,951 corrupted blocks one field each, 28,951 rejected, 0 accepted (it was 38,867 before: the spline structure mutants are gone with the old spline layout, the table rules are `dp_spline_eval_check`'s and are proven by the spline front's gate),
13 synthetic checks 0 failed, PASS.

Expected against happened:
- Expected `chunkSurfaceLevel` to be computed in C. Happened: its `FindTopSurface` node is a host node, so 3 of 4 nodes (overworld, large_biomes, amplified) run in C and the 60 nodes under the FindTopSurface run in the game. Not overcome:
  `dp_interp_top` exists and is exact only where the density's `sampleVolume` and `sampleValue` agree, which they do not for a tree with an interpolation (interp.md), and this density holds one.
- Expected a ContextBound node to need a host register always. Happened: with `fold = true` it is an alias and a program needs no host register except FindTopSurface and EndIsland.
- `EndIslandFunction$Sampler` (end preset erosion, finalDensity) has no kernel: host node, 4 programs. Log and Pow have no kernel and no node in any preset.
- `dp_program_check` (no kernel checks) accepts a block with a malformed noise or spline body; only `dp_program_check_kernels` with `dp_link_checks`, which `dp_density` always uses, proves them. A worker must use `dp_density` (or the second function).
- Not verified: anything on the card (rule 3). The host build uses `-mavx2 -mfma`; the card bodies of `kncv.h`, `noise_knc.h`, `arith_knc.h` are the other fronts' unproven part, and the adapter in `link.c` is integer code only.
  A non-empty context (a blender, structures: the beardifier) is not covered by any gate; the programs are for the empty context.
- The program is large (261,632 bytes for overworld finalDensity, mostly 1,024 byte permutation tables, one block per distinct noise object and scales). A request that carries one program per chunk carries them again every time; the
  worker should hold the program per generator (it is the same bytes for every chunk) and ask with the volume only.
- Process slip: one command line of mine contained `python3 --version` (printed a version; no Python was run for any work). Rule 1 forbids even that. No `rm`, no git write, no card, no game, no Gradle, no memory folder was touched.

## 7. What the coordinator needs to put `dp_density` into the worker

```
int dp_density(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs,
               void *arena, uint64_t arena_len /* bytes */, float *out /* vol->n floats */);       /* 0 or a DP_E_* code of flatten.h */
int64_t dp_density_arena_bytes(const void *program, uint64_t program_len, const struct dp_vol *vol);  /* bytes, a multiple of 64, or a DP_E_* code */
```
`program` and `arena` 64-byte aligned; `host_regs[slot]` for every `DP_OP_HOST` node (head.nhost, npad(domain) floats each, 64-byte aligned; NULL when there are none; a program from `Flattener.flatten(root, true)` has none unless it holds
FindTopSurface or EndIsland); `vol` the request volume (`n`, `npad` are recomputed). Build for the card: add to `src/card/build-worker.sh`'s sources `src/card/dp/{flatten,link,arith,interp,noise,spline}.c` (with `src/card/mcperlin.c` and `mcgather.S`, already
there) and the flags `-DKNCV_CARD -Isrc/card/dp -Isrc/card`. The kernels need about 40 KB of stack on a pool thread and `arena_len` from `dp_density_arena_bytes` (2.25 MiB for overworld finalDensity per thread, one chunk volume each).
Host (gate) build: the line of section 3. `docs/INDEX.md` needs regenerating (`bash docs/mkindex.sh`) so that `link.{c,h}`, `NoiseReader.java` and `out/harness/link/` appear.

## 8. Design

```
╔═ host: game JVM, plain Java (mod/.../dp/link, dp/flatten, dp/noise, dp/spline) ════════════╗
║ game's compiled sampler tree (RandomState.getSampler): 237 nodes for overworld finalDensity║
║   │ SamplerTree (reflection)   Flattener.flatten(root, fold)                               ║
║   ▼                                                                                        ║
║ ┌────────────────────────────────────────────────────────────────────────────────────────┐ ║
║ │ params of a node = the params struct of its kernel (docs/fronts/link.md, section 1)    │ ║
║ │ noise: NoiseReader -> NoiseBlock (head, layers, perm tables); spline: SplineFlattener  │ ║
║ │ interval, gradient, slice: the layouts of arith.h and interp.h                         │ ║
║ │ host nodes: Log, Pow, EndIsland, FindTopSurface, unfolded ContextBound                 │ ║
║ │ (their registers come from the game's own samplers)                                    │ ║
║ └────────────────────────────────────────────────────────────────────────────────────────┘ ║
╚════════════════════════════════════════════════════════════════════════════════════════════╝
    │ block: 261,632 B (overworld finalDensity, 237 nodes, 7 domains) + host registers        
    ▼ java.lang.foreign: dp_density(program, len, vol, host_regs, arena, arena_len, out)      
╔═ libdplink.so (clang -O2 -mavx2 -mfma)  /  card worker (clang -march=knc -DKNCV_CARD) ═════╗
║ link.c: dp_program_check_kernels(dp_link_checks) -> dp_run(dp_link_kernels)  [integer code]║
║ flatten.c plan: 12 live registers (591,056 floats), arena 2.25 MiB, in-place reuse         ║
║   │ one kernel call per node, in program order, over the node's domain volume              ║
║   ▼                                                                                        ║
║ ┌────────────────────────────────────────────────────────────────────────────────────────┐ ║
║ │ arith.c 32 kernels | interp.c slice, gradient, distance, cell | noise.c 4 kernels      │ ║
║ │ spline.c dp_spline_eval | link.c adapter: INTERPOLATED plans the corner volume         │ ║
║ │ mc_perlin_fill: src/card/mcperlin.c (card), src/host/mcperlin_scalar.c (host)          │ ║
║ └────────────────────────────────────────────────────────────────────────────────────────┘ ║
║ root register -> out (n floats); host: 3.764 ms a chunk, the game's own code 5.582 ms      ║
╚════════════════════════════════════════════════════════════════════════════════════════════╝
```
