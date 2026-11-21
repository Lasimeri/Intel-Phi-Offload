# Front `replay`: the five proven kernels as packages the card can run

Owner: the `replay` worker of wave two. Paths: `out/harness/replay/`, this file, `logs/gate/*-replay-*`. No kernel and no other front's file
was edited. Everything below was measured on the host on 2026-11-15 (06:36 to 07:00); nothing here has run on the card.

## 1. What the package is

The gates of the arith, noise, interp, aquifer and blocks fronts call their kernels from Java (`java.lang.foreign`). The card has no JVM. For
each kernel there is now a data file (`cases.bin`: the inputs the front's gate generated and the game's own answer to each) and a small C
program (`replay_<k>.c`) that reads the file, runs the front's check on every params block, calls the kernel, and compares the kernel's output
with the game's answer as bit patterns.

```
╔════════════════════════ HOST: JVM 27.0.1, game 26.3, java.lang.foreign ════════════════════════╗
║  ┌─────────────────────────────┐   gates reused, generators unchanged (mod classes, Boot):     ║
║  │ dump.sh K : Dump<K>.java    │◀── ArithGate NoiseGate InterpGate Gate GateBlocks             ║
║  └──────────────┬──────────────┘    the game's own answer to every case, kept as bits          ║
║                 ▼  out/harness/replay/K/cases.bin: head 64 B, cases of 192 B head + 64 B parts ║
║  arith 30.3 MB 2264 cases   noise 19.9 MB 299   interp 12.8 MB 1704                            ║
║  aquifer 32.1 MB 38 cases   blocks 30.4 MB 129  (limit 64 MB a file)                           ║
║                 │                                                                              ║
║  ┌──────────────┴──────────────┐   ┌─────────────────────────────────────────┐                 ║
║  │ proof.sh K : clang -Werror  │──▶│ replay_K + kernel .c: PASS, 0 differ.   │                 ║
║  └─────────────────────────────┘   └─────────────────────────────────────────┘                 ║
║  logs/gate/20261115-0652*-replay-K-host.txt, float-free main logs, sensitivity log             ║
╚═════════════════╤══════════════════════════════════════════════════════════════════════════════╝
                  ▼  coordinator: build-card.sh K, the printed knc-cc line, copy, run
╔═══════════════════════ CARD: Xeon Phi 7120A, not touched by this front ════════════════════════╗
║  replay_K_card = replay_K.c (scalar knc-cc, 0 x87) + K.o (vector clang, KNCV_CARD) + mcgather.o║
║  ./replay_K_card cases.bin : per kernel compared, different, NaN-only; control; PASS or FAIL   ║
╚════════════════════════════════════════════════════════════════════════════════════════════════╝
```

Files (all under `out/harness/replay/`):

| File | What |
| --- | --- |
| `ReplayFile.java` | the writer of the case file (shared by the five dumpers) |
| `replay.h` | the shared engine of the five programs: reader, working copies, compare, control, report (integer code only) |
| `<k>/Dump<K>.java` | reuses the gate's generators (calls the gate's own static helpers) and writes `<k>/cases.bin` |
| `<k>/replay_<k>.c` | the program; the same source builds for the host with `clang` and for the card with `knc-cc` |
| `blocks/replay_blocks_glue.c` | forwarding layer built WITH the blocks kernel (blocks.h includes kncv.h, whose vector types the scalar compiler must not see) |
| `dump.sh K [args]` | compiles and runs the dumper through `flock out/harness/run.lock`, `-Xmx1g`, from `out/harness/replay/run/` |
| `proof.sh K` | the host proof and the float-free proof, logs under `logs/gate/` |
| `build-card.sh K` | compiles the kernel objects for the card (vector compiler), prints the link line; runs nothing on the card |
| `sensitivity.sh K COPY` | flips one bit of the game's expected output of case 0 in a scratch copy: the program must FAIL with 1 different |

## 2. File format (little-endian; the authority is the comment at the top of `replay.h`)

```
head (64 bytes): u32 magic 0x594C5052 "RPLY", u32 version 1, u32 family (1 arith, 2 noise, 3 interp, 4 aquifer, 5 blocks),
                 u32 ncases, u64 total file bytes, u32 head_len 64, u32 case_head_len 192, 32 bytes zero
case: 192-byte head, then parts, each padded to 64 bytes, in this order:
      volume (struct dp_vol, 64 B, or none), params (params_len), input 0..nin-1 (inlen[i]), expected output 0..nout-1 (outlen[i])
case head, byte offset: 0 case_len | 4 kernel | 8 mode | 12 flags | 16 nin | 20 nout | 24 vol_len | 28 params_len | 32 arg[8]
                        64 inlen[12] | 112 outlen[4] | 128 outalloc[4] | 144 outcmp[4] | 160 status (i32) | 164 zero to 192
```

Lengths come first, so a reader can skip a case by `case_len`. `outlen` is the number of valid (compared) bytes of an output, `outalloc` what the
kernel's output buffer is allocated with (its padding lanes included; 64 guard bytes behind it are checked for stray writes). `outcmp`: 0 words
equal, 1 words equal or both NaN (counted apart), 2 bytes equal, 3 family comparator (blocks). `flags` bit 0: output 0 is the same array as input 0
(aliasing); bit 1: the padding lanes of output 0 must have been written by the kernel (the rule of `mcdensity.h`). `status`: the value the kernel
call must return. `kernel` and `arg[]` are the family's (sections 4 to 8).

The program works on private 64-byte aligned copies of every part (padded with zero), so a flipped bit of the control never reaches the file image.
It prints per kernel: cases, compared (unit named), different, NaN-payload-only lanes, stray writes, check refused, wrong status; then the control;
then `PASS` (exit 0) or `FAIL` (exit 1; exit 2 for a malformed file). PASS needs: 0 different, 0 stray writes, 0 refusals by the check, 0 wrong
status, every case run, and the control seen.

THE CONTROL. In the first case that shows it (case 0 in every file) one bit of one input is flipped (bits 0, 7, 22, 30, 31 of 256 words spread
over the input; then, if no input bit shows, the first 1024 bytes of params that the family's check still accepts), the kernel is rerun, and its
output must differ from the game's answer. The line names the case, the input, the byte and the bit. Then the same search is repeated for the first three
cases of each kernel: `control per kernel: seen for N of M`. Only the three interp plan kernels (a plan reads a volume, has no input register and
no params) cannot be flipped; they are listed, not failed.

## 3. The method of every kernel section below

Proof on the host: `bash out/harness/replay/proof.sh <k>` builds
`clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off [-DREPLAY_HOST for arith] -Isrc/card/dp -Isrc/card -Isrc/host -o out/harness/replay/replay_<k> replay_<k>.c <kernel sources> -lm`
(zero diagnostics), runs it on `cases.bin`, and logs. Float-free proof: the same script compiles `replay_<k>.c` ALONE for the card with the vector compiler
(`--target=x86_64-unknown-linux-musl -march=knc --sysroot=... -O2 -std=gnu11 -Wall -Wextra -Werror -ffp-contract=off -fno-jump-tables -falign-loops=1 -fPIE
-fno-stack-protector -Isrc/card/dp -Isrc/card -S`, that is INDEX 1.8 without `-ffreestanding -fno-builtin` and without `-DKNCV_CARD`), and counts x87
instructions (`^\tf(ld|st|add|sub|mul|div|ild|ist|xch|chs|abs|com|ucom|sqrt|rndint|prem|scale|xam|tst|init|wait|nop)`), scalar SSE float instructions,
and vector instructions. The word `float` or `double` appears in the five programs only inside pointer types forced by the kernels' prototypes
(`const float *const *`, `const double *`); no variable of that type exists, and the proof is the instruction count. `gcc -Wall -Wextra -Werror
-pedantic -Wconversion -fsyntax-only` is also clean on all five (a guard against a stricter scalar compiler than clang; `knc-cc` is not on this
machine's PATH, so it was not run).

The comparison counts include the aliased repeats (arith) and the padding lanes of PADCHK outputs (interp), so they exceed the lane counts of the dump.

## 4. arith (`arith/cases.bin`, family 1)

Kernels (`kernel` field = number): 1 add, 2 sub, 3 mul, 4 div, 5 min, 6 max, 7 abs, 8 square, 9 cube, 10 negate, 11 reciprocal, 12 sign, 13 sqrt, 14 squeeze,
15 lerp, 16 const_add, 17 const_sub, 18 const_mul, 19 const_div, 20 const_min, 21 const_max, 22 leakyrelu, 23 clamp, 24 lerp_cfirst, 25 lerp_csecond,
26 rangechoice, 27 rangechoice_const, 28 singlethreshold, 29 constant, 30 round (4 types), 31 intmult (4 types), 32 intervalselect (2 forms). Each case: the
volume, the params block exactly as `ArithGate.Op.put` writes it (4 to 48 bytes), the input registers (npad floats each, the padding lanes filled with
the gate's random draws), the game's answer (n valid lanes, `outcmp` 1: two NaNs of different payload are equal, counted apart, as in `ArithGate`),
`mode` = the estimate mode 0 to 6 (the nine operations that use the estimate instructions: div, const_div, reciprocal, sqrt, squeeze, round x4).
`flags` bit 0 on every fourth case (a second copy of the case with the output aliased onto input 0, as the gate does).

- File: `out/harness/replay/arith/cases.bin`, 30,304,128 bytes, 2264 cases, sha256 226d2dd86008581066094eefda320426bbfe8d71da830475600bb371be41fe1d
  (`bash out/harness/replay/dump.sh arith 2`, lane multiplier 2).
- Covers: all 32 kernels, every variant of the gate's `ops()` (4 round types, 4 integer-multiple types, 2 interval-select forms), the gate's value
  mixture and special values, 7 estimate modes for the 9 estimate operations, aliasing, volumes of 1 to 3000 lanes including 16 x h x 16 shapes.
- Leaves out against the Java gate: the lane count (about 40,000 lanes per operation and mode 0 and 10,000 in modes 1 to 6 against the gate's 4,000,000 and
  10,000,000), the volumes above 3000 lanes (the gate goes to 90 x 90 x 90), the gate's own per-operation control (replaced by the generic one),
  the operations that stay on the host (Log, Pow). The estimate mode is a host emulation (`arith_est_mode`, set only when built with `-DREPLAY_HOST`);
  on the card the real `vrcp23ps` and `vrsqrt23ps` answer and the kernel's refinement must give the game's bits for them: this is the first test of that.
- Host proof: `logs/gate/20261115-065235-replay-arith-host.txt`: 2264 cases, 2,775,531 lanes compared, 0 different, 555 NaN-payload-only lanes, 0 stray
  writes, 0 check refusals, control SEEN in case 0 (kernel add, input 0 byte 0 bit 0), per kernel 32 of 32, PASS.
- Float-free proof of the main: `logs/gate/20261115-065235-replay-arith-main-float-free.txt`: x87 0, scalar SSE 0, vector 0, calls only libc.
- Sensitivity: `logs/gate/20261115-065303-replay-sensitivity.txt`: one expected bit flipped, 1 different, FAIL, exit 1.

## 5. noise (`noise/cases.bin`, family 2)

Kernels: 1 dp_noise_sampler, 2 dp_noise_shiftb, 3 dp_noise_shifted_xz, 4 dp_noise_shifted_xyz (volume kernels: input registers = the shift volumes of the real
shift samplers, 0, 0, 2, 3 of them); 5 dp_noise_points (arg0 layer, arg1 n; inputs x, y, z as float64 arrays), 6 dp_noise_stack_points (arg1 n; x, y, z),
7 dp_noise_sampler_points (arg1 n; int32 x, y, z), 8 dp_noise_shiftb_points (arg1 n; int32 x, z), 9 dp_noise_shifted_points (arg1 n, arg2 mode 0 Xz / 1 Xyz; inputs
int32 x, y, z then float32 shift x, y, z). Params = the NoiseBlock bytes (`dp_noise_check` accepts all). Output: n float32, compared as raw bits (`outcmp` 0, no NaN
leniency, as `NoiseGate`).

- File: `out/harness/replay/noise/cases.bin`, 19,879,232 bytes, 299 cases (by kernel 89, 12, 39, 39, 58, 10, 25, 3, 24), sha256
  0e4665f7372510e19c7a08a7bec2b9a020e4c06054bacb88c5e6e4333c1d5f0d (`bash out/harness/replay/dump.sh noise 4 512`).
- Covers: the real compiled samplers of all seven presets found in their routers (overworld, large_biomes, amplified: Sampler, ShiftedXz with the Xyz form built from real
  parts as the gate does, ShiftB; nether, end, caves, floating_islands: Sampler), the gate's volumes (chunk volume, far chunk volume at x = 30,000,000 blocks, coarse
  step 4 and 8, an odd 7 x 37 x 5 volume with steps 3, 2, 5), the gate's point generators (half of the points at +-30,000,000 blocks) and the raw Perlin points
  (every layer and the stack of the first Sampler noise and of the first ShiftedXz noise of each preset).
- Leaves out: samplers beyond the first four of a class in a preset, the full chunk volume of the second to fourth sampler of a class and the far-coordinate volume of
  every class but Sampler (the gate runs both on every sampler), 512 points where the gate uses 3000 (raw points: 512 of 2048), the host-twin division self test (a host
  only function), the gate's perturbed-permutation control (replaced by the generic one), and the gate's check that nothing is written between n and npad + 16
  (the replay allows writes into the padding lanes, as `mcdensity.h` does, and checks the 64 bytes behind the allocation).
- Link: the card program takes `mc_perlin_fill` from `src/card/mcperlin.c` (vector, built the way `build-worker.sh` builds it, `-DMC_BUILTINS`); the host proof links
  `src/host/mcperlin_scalar.c`. So the card run is the first test of `noise.c` together with the card's own Perlin fill.
- Host proof: `logs/gate/20261115-065237-replay-noise-host.txt`: 299 cases, 2,092,524 lanes compared, 0 different, 0 stray writes, 0 refusals, control SEEN
  in case 0 (kernel shifted_xz, input 0, bit 22), per kernel 9 of 9, PASS.
- Float-free proof: `logs/gate/20261115-065238-replay-noise-main-float-free.txt`: x87 0, scalar SSE 0, vector 0.
- Sensitivity: in `logs/gate/20261115-065303-replay-sensitivity.txt`, 1 different, FAIL.

## 6. interp (`interp/cases.bin`, family 3)

Kernels: 1 cell (params 80 B: cells, the sampler's own `1.0f / (float)cell`, the corner volume; in0 = the input over the corner volume the game asked for), 2 value (params
with the `(float)m / (float)cell` fraction tables, 8 corner registers), 3 slice (mode in params, in0 = the slice register), 4 gradient (clamped, repeat, mirrored; no input),
5 distance (4 metrics; no input), 6 top (in0 = upperBound, in1 = the density over the levels volume the plan gives; the second pass of each case is a register that is too
short: expected NaN where a level is missing, `outcmp` 1), 7 sqrt (`dp_interp_sqrt_test`, arg0 = lanes, no volume), 8 cell plan (`dp_interp_cell_plan`: arg0, arg1 = cell sizes; the answer
is the volume the GAME's sampler asked its child for; return 0 or 1 both accepted, as the gate does), 9 slice volume (`dp_interp_slice_vol`: arg0 mode, arg1, arg2 the slice
coordinates; the answer is the game's asked volume), 10 top plan (`dp_interp_top_plan`: arg0 lower bound, arg1 cell height, arg2 y top). Kernels 1, 3, 4 use flags bit 1 (padding lanes must
be written).

- File: `out/harness/replay/interp/cases.bin`, 12,801,984 bytes, 1704 cases (by kernel 264, 155, 160, 240, 160, 200, 1, 264, 160, 100), sha256
  b33761b9203d9d3caa8322bd90003f28a7e0ab5bc877fd3010dc1eadbec9736b (`bash out/harness/replay/dump.sh interp 20`).
- Covers: all seven volume kernels against the game's own InterpolatedFunction, Slice (X, Y, Z, XZ, passthrough and not), Gradient (3 modes, 3 axes), DistanceToPoint (4
  metrics), FindTopSurface samplers; 8 cell-size pairs plus the real cell sizes of the overworld, nether and end routers; the real chunk volumes; the gate's volume generator
  (steps, huge and negative minimums, aligned and unaligned); the three plans; 131,072 lanes of the four square-root pattern families (`Mth.sqrt`: NaN payload lenient, 128 NaN-only lanes).
- Kernel 10 has NO game answer (the gate compares the plan only through the kernel's result): its expected value is the HOST build's plan, labelled "host golden". It proves that the
  card's plan code equals the host's, nothing about the game.
- Leaves out: volumes above 12,000 lanes except the real chunk volumes (two per preset), 20 volumes per cell pair where the gate uses 250, 160 slice cases (gate 800), 240 gradient (1500),
  160 distance (800), 100 top-surface cases with two passes (400), 131,072 square-root lanes (4,194,304; the exhaustive 2^31 sweep of `logs/gate/20261115-061541-interp-sqrt-exhaustive.txt` cannot
  fit a 64 MB file), the gate's PROBE facts (bounds, caches), and per-case controls of the three plan kernels (no input to flip).
- Host proof: `logs/gate/20261115-065239-replay-interp-host.txt`: 1704 cases, 1,838,566 units compared, 0 different, 128 NaN-payload-only lanes (sqrt), 0 stray writes, 0 refusals,
  control SEEN in case 0 (kernel sqrt, input 0), per kernel 7 of 10 (the three plan kernels cannot be flipped), PASS.
- Float-free proof: `logs/gate/20261115-065239-replay-interp-main-float-free.txt`: x87 0, scalar SSE 0, vector 0.
- Sensitivity: 1 different, FAIL (`logs/gate/20261115-065303-replay-sensitivity.txt`).

## 7. aquifer (`aquifer/cases.bin`, family 4)

Kernel 1: `dp_aquifer_chunk(params, density, out)`. Params = the PREPARED block (AquiferTables.build, then `dp_aquifer_prepare` run on the host: prepare is host only, in `aquifer_host.c`, so the card
never computes the cell arrays; it receives them in the block). Input 0: the density register (n floats, as the game's `finalDensity` left it, padded to 16). Output 0: one byte a block, the class (bits 0 to 1), 0x40 unresolved,
0x80 the game's `shouldScheduleFluidUpdate()`, from the game's own `Aquifer.computeSubstance` walked in doFill's order on its NoiseChunk; compared as bytes (`outcmp` 2).

- File: `out/harness/replay/aquifer/cases.bin`, 32,125,888 bytes, 38 cases, sha256 72db6fbc83edd41ac87cf7770addcb5811389e3cec1a165d5eb6c80d4e38460a
  (`bash out/harness/replay/dump.sh aquifer 80 10`: 80 chunks examined a preset from the gate's own `chunkList`, the 10 with the most fluid-update flags and non-default liquid blocks kept for
  the three presets with aquifers, 2 for each of the four with `createDisabled`).
- Covers: 7 presets, near, far (+-1.8 million chunks) and negative chunk coordinates, 98,304 blocks per aquifer chunk. Before a chunk is written the dumper runs the HOST kernel on the same block and aborts
  if it differs from the game (it never did).
- Leaves out: the host-only functions (`dp_aquifer_chunk_ref`, `dp_aquifer_prepare`, `dp_aquifer_center`), the hash gate (800,000 positions), the centre and barrier-table checks, the
  order-independence second pass, 240 chunks a preset (38 kept of 560 examined here), and the gate's two-trial control (replaced by the generic one).
- Host proof: `logs/gate/20261115-065240-replay-aquifer-host.txt`: 38 cases, 3,309,568 bytes compared, 0 different, 0 stray writes, 0 refusals, control SEEN in case 0 (input 0, bit 31), PASS.
- Float-free proof: `logs/gate/20261115-065241-replay-aquifer-main-float-free.txt`: x87 0, scalar SSE 0, vector 0.
- Sensitivity: 1 different, FAIL.

## 8. blocks (`blocks/cases.bin`, family 5)

Kernels: 1 `dp_blocks_chunk` (vector), 2 `dp_blocks_chunk_ref` (the scalar reference, every fifth random case, some post_bit cases and every other real one repeated), 3 `dp_blocks_check` on a corrupted params block (status -1 expected;
the intact block expects 0). Input 0 of 1 and 2: the class byte of every block (`y + (x + z * 16) * height`). Params: the 320-byte block from `BulkSections.ClassTable.params`. Expected output (`outcmp` 3):
the output block of `blocks.h` built from the game's own chunk after `GateBlocks.gameFill` (a ProtoChunk filled by doFill's loop, with the vanilla block tags bound by `out/harness/terrain/Tags.java`, so the
OCEAN_FLOOR_WG heightmap is not all zero): per section the palette kind (the game's class name), bits, palette entries (as class numbers, 255 for the initial state when it is no class), the packed longs
(`SimpleBitStorage.getRaw`), the four counters, the post-processing positions, and both heightmaps' raw longs, and in the header the magic, nsec, `Mth.ceillog2(height + 1)` and the heightmap long count.
Only the bytes that carry data are compared (the same regions as `GateBlocks.sameOutput`; the unused part of each stride is not). One case per mode of the error path (status -2) in the classic and in
the post_bit mode.

- File: `out/harness/replay/blocks/cases.bin`, 30,433,920 bytes, 129 cases (kernel 1: 80, kernel 2: 24, kernel 3: 25), sha256 f5d29cfa6e302b1b24a8d2e3352fc525cb28a20a0e2b347222f4aa6300812f06
  (`bash out/harness/replay/dump.sh blocks 44 5`).
- Covers: the gate's random builder (class counts 1 to 4, 5 to 16, 17 to 40 and 41 to 254; heights 16 to 1024 blocks; 12 + 2 + 30 chosen indices of its sequence), 5 real chunks each of overworld,
  nether and end from the game's aquifer, the post_bit mode (bit 7 of a class byte is the block's own fluid-update flag) for a third of the random cases and every second real chunk, the 20 + 3 + 1 + 1
  mutated params blocks of the gate's check test (the list was copied from `GateBlocks` as of its 06:46:18 mtime: `{32, 2}` and `{36, 1}` replaced `{32, 1}` for the post_bit field),
  and the class-byte error path.
- Leaves out: the 2400 random and 36 real chunks per dimension of the gate, the BulkSections install comparisons (host Java), the per-position decode of the longs (the replay compares the raw
  longs, palettes and counters, which imply it), the AddressSanitizer test, the timing.
- Note on drift: `GateBlocks.java`, `blocks.h`, `BulkSections.java` changed while this front worked (the post_bit mode and the tag binding, 06:36 to 06:46). The dump follows them as of 06:48; a later change
  of the gate's case list means `bash out/harness/replay/dump.sh blocks` and `bash out/harness/replay/proof.sh blocks` again.
- Host proof: `logs/gate/20261115-065242-replay-blocks-host.txt`: 129 cases, 3,505,875 units compared, 0 different, 0 stray writes, 0 refusals, 0 wrong status, control SEEN in case 0 (input 0 byte 0 bit 0),
  per kernel 3 of 3, PASS.
- Float-free proof: `logs/gate/20261115-065242-replay-blocks-main-float-free.txt`: x87 0, scalar SSE 0, vector 0 (the main never includes `blocks.h`; `replay_blocks_glue.c` is built with the kernel).
- Sensitivity: 1 different, FAIL.

## 9. Commands for the coordinator

Nothing below was run by this front except the compile steps of `build-card.sh` (they write files only). From the project root:

```
cd "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
bash out/harness/replay/build-card.sh arith      # compiles obj/*.o with the vector compiler (0 diagnostics, 0 x87 checked), prints the link line
```

The five link lines it prints (run each as printed; they use `knc-cc` from `env.sh`):

```
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/replay/arith/replay_arith_card out/harness/replay/arith/replay_arith.c out/harness/replay/arith/obj/arith.o out/harness/replay/arith/obj/mcgather.o'
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/replay/noise/replay_noise_card out/harness/replay/noise/replay_noise.c out/harness/replay/noise/obj/noise.o out/harness/replay/noise/obj/mcperlin.o out/harness/replay/noise/obj/mcgather.o'
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/replay/interp/replay_interp_card out/harness/replay/interp/replay_interp.c out/harness/replay/interp/obj/interp.o out/harness/replay/interp/obj/mcgather.o'
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/replay/aquifer/replay_aquifer_card out/harness/replay/aquifer/replay_aquifer.c out/harness/replay/aquifer/obj/aquifer.o out/harness/replay/aquifer/obj/mcgather.o'
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/replay/blocks/replay_blocks_card out/harness/replay/blocks/replay_blocks.c out/harness/replay/blocks/obj/blocks.o out/harness/replay/blocks/obj/replay_blocks_glue.o out/harness/replay/blocks/obj/mcgather.o'
```

On the card (the coordinator's own way of copying and running; one program at a time): `./replay_<k>_card cases.bin; echo $?`. Expected: the same table as the host log (the NaN-payload-only counts may differ: the card's NaN payloads
are its own), `control: SEEN ...`, last line `PASS`, exit 0. A `FAIL` prints the per-kernel counts; the first differing case is not printed (add a case number to the print if needed: `rp_exec_case` has it). Memory:
the file (up to 32 MB) plus about 1.5 MB of working copies. The runtime on the card was not measured. On the host each whole run takes 0.02 to 0.55 s (arith 0.05, noise 0.55, interp 0.02, aquifer 0.13, blocks 0.03 s wall, `/usr/bin/time`; max RSS 15 to 34 MB); the comparison loops are scalar and the card's scalar core is slow, so expect it to be much slower. (The heaviest are the aquifer
and noise volumes, each case a few ms on the host).

## 10. What is and is not verified

Verified on the host, with the numbers above: that each replay program builds with zero diagnostics, accepts every params block, reproduces the game's bits for every case on the host build of the kernel, sees a
flipped input, sees one flipped bit of the game's own answer, and that each main holds no x87, no scalar SSE float and no vector instruction in its assembly for the card.

NOT verified: anything that runs on the card (the build of the five mains by `knc-cc`, the link, the run, the card's answers, the runtime); that `knc-cc` accepts `replay.h` (gcc and clang with `-Wall -Wextra -Werror -pedantic -Wconversion`
do); that the objects of `build-card.sh` link and run (they compile with zero diagnostics and no x87 only). The estimate-mode emulation of arith exists on the host only.

Defects found in a kernel: none. Observations for the coordinator: (1) `dp_aquifer_prepare` is host only, so a card aquifer needs the prepared block shipped with the request; (2) the interp top plan has no game answer;
(3) the blocks gate and header moved during this wave (section 8).
