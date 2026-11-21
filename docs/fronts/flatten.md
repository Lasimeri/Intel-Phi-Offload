# Front `flatten`: the sampler tree as a program

Owner paths: `src/card/dp/flatten.{c,h}`, `out/harness/flatten/`, `mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/`,
`docs/fronts/flatten.md`, `docs/fronts/flatten-census.txt`, `logs/gate/*-flatten-*.txt`. Game facts below were read from the 26.3 bytecode
(`javap -p -c` on `~/.minecraft/versions/26.3/26.3.jar`) and measured by the census and the gates; every number names the file it came from.

## 1. What the compiler produces (decode notes)

`RandomState.getSampler(DensityFunction)` goes to `DensityFunctionCompiler.getSampler`. The compiler keeps a map `samplers`
(DensityFunction to DensitySampler) behind `compileLock`: a density function that is equal (records compare by value) to one compiled
before gives the same sampler object. That is the whole sharing mechanism: the eight router functions of one `RandomState` share sampler
objects with each other, and a function reached twice inside one tree is one object reached twice.

Measured sharing (`docs/fronts/flatten-census.txt`, seed 20261115): overworld `finalDensity` is 221 nodes deep 43 with 10 nodes reached by
two or more parents; `chunkSurfaceLevel` 64 nodes with 7; `depth` 33 with 2; the five climate functions 9 to 11 nodes with none. Over all
seven presets the union of every function and the aquifer is 953 sampler objects of 34 classes (table at the top of the census);
`NoiseFunction$Sampler` 131, `BinaryFunction$ConstMulSampler` 113, `SliceFunction$YSampler` 96 lead.

The aquifer holds six samplers (`barrierNoise`, `fluidLevelFloodednessNoise`, `fluidLevelSpreadNoise`, `lavaNoise`, `exclusion`,
`surfaceLevel`) in `DensitySampler$Bound` fields of `Aquifer$NoiseBasedAquifer`; the census walks them as roots `aquifer.*`.
`exclusion` (38 nodes) and `surfaceLevel` (63 nodes, same shape as `chunkSurfaceLevel`) are real trees, the other four are one noise node.

Reflection facts the walker (`SamplerTree`) relies on: nearly every sampler is a record whose components are its children and constants;
`SplineFunction$Sampler` and `ShiftNoiseFunction$ShiftB$1` are not records. The spline keeps its tree in `sampler`
(an anonymous `CubicSpline$1` holding `val$multipoint`, a `CubicSpline$Multipoint` tree); its children live in
`SplineFunction$SamplerCoordinate(sampler, index, range)` objects inside it, and `index` is the slot the spline reads
(`coordinateCount` of them). `ShiftB$1` is a leaf with `val$noise`, a hard coded scale 0.25 and amplitude 4.0 (bytecode).

## 2. `CachingDensitySampler` and the cache ids

`CachingDensitySampler(id, input)` calls `SamplerContext.sampleVolumeCached(id, input, buffer, volume)`.
With `SamplerContext.EMPTY_UNCACHED` (no cache cells, `Boot.sample`) it is a pass through to `input`. With a context that has caches
enabled (`NoiseChunk` calls `enableCaches()`), cell `id` keeps the last volume asked and its buffer: the same `id` asked again for an equal
volume copies the buffer, a different volume replaces the cell. The ids are handed out by the compiler (`nextCacheId`, `preparedCaches`):
one id per distinct `CacheFunction`, overworld ids 0 to 9. Consequences for evaluation order:

- A cache never changes a value, only whether it is recomputed. In a flat program every (object, domain) pair is evaluated once, so a
  `CACHE` node is an alias of its input (`DP_NF_ALIAS`, no kernel, no copy, `id` kept in the params).
- A cell holds one volume. A sampler reached in two domains (for example once on the 16 x 384 x 16 chunk volume and once on a slice of it)
  is two nodes, as it is two evaluations in the game, and the cache of that id is replaced between them in the game (not a value issue).
- `sampleValueCached` keys on `BlockPos.asLong` of a single point; the point form is not used by the program.

## 3. What reads the context, and the fallbacks

`NoiseChunk` builds the context of the terrain stage: key `Beardifier.CONTEXT_KEY` always (the structure beard; `Beardifier.EMPTY` when
no structure is near), `Blender.CONTEXT_KEY`, `Blender.ALPHA_KEY` and `Blender.OFFSET_KEY` only when the blender is not empty, caches on.

| Reader | Where | Reads | Empty context gives |
| --- | --- | --- | --- |
| `ContextBoundSampler(key, fallbackSampler)` | overworld finalDensity 5 of 221 nodes; 19 in the 7 presets' union | `getFieldOrDefault(key, fallback)`: the sampler stored under the key, else its fallback | its fallback: `ConstantFunction` 1.0 for `minecraft:blender/alpha`, 0.0 for `minecraft:blender/offset` and for `minecraft:beardifier` (census lines `CONTEXT key=`) |
| `BlendDensityFunction$Sampler(input)` | overworld finalDensity (1) | `Blender.CONTEXT_KEY`; when present and not empty applies `Blender.blendDensity(x, y, z, d)` per point | identity (`input` unchanged) |
| `Beardifier` (a `DensitySampler`) | not in any router tree; reached only through the `minecraft:beardifier` key | pieces, junctions (structures of the chunk) | `Beardifier.EMPTY`: never reached when the key is absent |
| `Blender$OutputBuffer$1`, `$2` | stored under the blender keys by `NoiseChunk` | blend alpha and offset arrays of the chunk | n/a |

The program is valid for the empty context. `Flattener.flatten(root)` emits every `ContextBoundSampler` as `DP_OP_HOST` (no inputs, the host
fills the register: a chunk with structures sends the beard, a chunk with a blender sends alpha and offset). `Flattener.flatten(root, true)`
folds it to `DP_OP_CONTEXT`, an alias of its fallback (flags `DP_NF_ALIAS | DP_NF_CONTEXT`), valid when no blender is active and the beardifier is
empty (the common case): that program needs no host register but `FindTopSurface`. The `BlendDensity` node is always `DP_OP_BLEND_DENSITY`
(alias, flag `DP_NF_CONTEXT`); with an active blender the host must treat it and the `ContextBound` blender nodes as host nodes.

## 4. Not a pure function of the lattice point

These are the facts that make a naive "one register per node over one volume" wrong; the program format carries them as domains.

1. `InterpolatedFunction$Sampler(input, cellSizeXz, cellSizeY, ...)` does not evaluate `input` on the request volume. For a block step volume
   it evaluates `input` on the lattice of cell corners (overworld 4 x 8 x 4 cells: a chunk is 16 x 384 x 16 points but the input volume is 5 x 49 x 5)
   and interpolates (`fillCell`, `Mth.lerp`); for a volume whose steps are not 1 it builds the block volume that spans it
   (`size * step`, step 1), interpolates there and subsamples. When the volume already sits on the cell lattice (steps equal the cells or sizes 1, origin
   a multiple of the cells) it passes `input` through unchanged. So the value at a lattice point depends on the volume it is asked in
   (through the cell alignment), and the whole subtree below runs on a volume of its own. Formula: `dp_vol_derive` kind `DP_DOM_INTERP`, copied from the
   bytecode (`maxBlock = min + size * step - 1`, corners +1 when `floorMod(maxBlock, cell) != 0`).
2. `SliceFunction$X/Y/Z/XzSampler` evaluate `input` on a volume with one point along the sliced axes (`DP_DOM_SLICE_*`: y slice of the chunk is
   16 x 1 x 16) and broadcast the result (`DensityBuffer.setRange`). If the volume already is that slice, `input` is evaluated on it directly.
   96 of the 953 nodes are y slices: most of the overworld tree (shifted noises, climate splines) runs on 256 points, not 98,304.
3. `FindTopSurfaceFunction$Sampler(density, upperBound, lowerBound, cellHeight)` requires `sizeY == 1`, evaluates `upperBound` over the volume and then
   walks down each column calling `density.sampleValue` point by point at data dependent heights (`findSurfaceFrom`). Not a lattice function: `DP_OP_HOST`
   (reason `DP_HOST_POINTWISE`), no inputs. It appears in `chunkSurfaceLevel` and `aquifer.surfaceLevel`.
4. `ShiftNoiseFunction$ShiftB$1` builds its own `(sizeX, 1, sizeZ)` volume, fills a noise there and broadcasts along y: a leaf, value independent of y.
5. `BlendDensityFunction$Sampler` and `ContextBoundSampler` read the context (section 3).
6. `BinaryFunction$MinSampler/MaxSampler` carry `rightMinValue/rightMaxValue`, a bound for skipping the right input; the program keeps it as a
   param, the gate (compared floats, 0 different) shows the volume path does not use it to change results.
7. Noise nodes (`NoiseFunction`, shifted, end island) hold noise objects (`synth.Noise`, `SimplexNoise`); the flattener does not serialize them:
   each distinct object gets a slot (`Result.noises`, `dp_head.nnoise`), params name the slot, and the noise front writes the tables.

All of them are pure functions of (sampler objects, volume): the gates prove it by running the program with the game's own sampler objects.

## 5. The program format, in short (flatten.h is the authority)

`head 64 B | nodes 64 B each | domains 64 B each | params area`. Every offset a multiple of 64; checked by `dp_program_check`.

- Node: `op, dom, in_dom, nin, params_off, params_len, flags, in[8]`. Inputs are earlier nodes of domain `in_dom`; `dom == in_dom` except for
  slice and interpolated nodes (output in the parent domain, inputs in the derived one). The last node is the root and lives in domain 0.
- Domain: `parent (earlier), kind, a, b, c`. Kinds: root, slice x / y / z / xz (`a`=x, `b`=y, `c`=z), interp (`a`=cell xz, `b`=cell y).
- Ops: 0 HOST, 1 CACHE, 2 CONSTANT, 3 NOISE, 4 NOISE_SHIFTED_XZ, 5 NOISE_SHIFTED_XYZ, 6 SHIFT_B, 7 END_ISLAND, 8 DISTANCE_TO_POINT, 9 to 11 GRADIENT
  (clamped, repeat, mirrored), 16 to 21 ADD SUB MUL DIV MIN MAX, 22 to 27 CONST_ADD/SUB/MUL/DIV/MIN/MAX (SUB is `c - x`, DIV is `c / x`),
  32 to 41 ABS SQUARE CUBE SQRT NEGATE RECIPROCAL SQUEEZE LOG SIGN LEAKY_RELU, 48 CLAMP, 49 to 51 LERP (+ const first, const second), 52 to 54 POW,
  55 to 56 RANGE_CHOICE, 57 to 58 ROUND, 59 to 60 INTERVAL_SELECT, 61 SPLINE, 62 INTERPOLATED, 63 to 66 SLICE_X/Y/Z/XZ, 67 BLEND_DENSITY, 68 CONTEXT.
  Opcodes exist for every sampler class of the game (not only the 34 of the census). Input order per op is in the comment of `enum dp_op`.
- Params layouts: `dp_p_*` structs in `flatten.h`. Layouts of classes owned by other fronts (noise, gradient, spline, round, distance, pow, interval) are the
  fields in declaration order of the game's record: `dp_p_noise {double xzScale, yScale; u32 noise_slot}`, `dp_p_grad {i32 axis, fromCoordinate, a, b;
  f32 fromValue, factor}` (clamped: a = min, b = max; repeat and mirrored: a = coordinateRange), `dp_p_interval {u32 n; f32 thresholds[8]}`,
  `dp_p_spline` (header, then `dp_spl_node` records in preorder, then the arrays). `RoundFunction$Type` and `DistanceMetric` are written as enum ordinals.
  The coordinator reconciles these with the kernels' own structs at integration; `dp_check` of each kernel can be passed to `dp_program_check_kernels`.
- Interpreter contract (`dp_run`): kernels get the volume of the node's own domain; a deriving kernel (slice, interpolated) finds its input volume with
  `dp_vol_derive(kind, a, b, c, v, &in)` (the params carry the same constants). A register is `npad` floats of its domain. A kernel of a lane by lane op
  (opcodes 16 to 60) may find `out == in[k]` when it is the last user (in place); slice, interpolated, spline, noise never do. `CACHE`, `BLEND_DENSITY`,
  `CONTEXT` have no kernel.

## 6. How to run

```
bash out/harness/flatten/census.sh      # docs/fronts/flatten-census.txt (needs no other front)
bash out/harness/flatten/gate.sh        # Java gate (every preset x router function) then the C gate; logs in logs/gate/
```

## 7. Final report

### 7.1 Files built

| File | What |
| --- | --- |
| `docs/fronts/flatten-census.txt` | the census (1,986 lines, 176,809 B): table of 34 sampler classes over the seven presets (953 objects), per preset and function nodes, depth, classes, nodes reached twice, every constant, every context node with key and fallback, aquifer samplers, indented overworld `finalDensity` tree |
| `docs/fronts/flatten.md` | these notes and the report |
| `src/card/dp/flatten.h` | program format, 69 opcodes, params layouts, `dp_program_check`, `dp_vol_derive`, `dp_run` |
| `src/card/dp/flatten.c` | the checker, the volume derivation, the interpreter (integer code only, no libc, one source for host and card) |
| `mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/SamplerTree.java` | reflection walker (children, constants) |
| `mod/src/main/java/io/github/lasimeri/phioffload/dp/flatten/Flattener.java` | `Flattener.flatten(root)` and `flatten(root, fold)`: tree to block, `deriveVolume` |
| `out/harness/flatten/` | `Census.java`, `Gate.java`, `Stub.java`, `ftest.c`, `gate.sh`, `census.sh`, `env.sh`, `diagram.awk`, `Probe.java` (a reflection probe used while reading the spline object), `flatten-card.s`, `run/blocks/` (112 `.dpb` blocks, `index.txt`, `volumes.txt`) |
| `logs/gate/20261115-061627-flatten-java.txt`, `20261115-061627-flatten-c.txt`, `20261115-061647-flatten-card-asm.txt` | the final gate logs |

### 7.2 Gates (final run, `bash out/harness/flatten/gate.sh`, logs `20261115-061627-flatten-{java,c}.txt`)

| Gate | Compared | Different | Control |
| --- | --- | --- | --- |
| Java: program run node by node with the game's own sampler objects (children stubbed), root against the game's whole-tree `sampleVolume`, bit for bit (`Float.floatToRawIntBits`); 7 presets x 8 router functions x 2 modes (host, fold) = 112 programs; 29 volumes each: 21 chunk volumes (`Boot.chunkVolume`, 20 spread over x, z in about +-600 plus one at x = 1,875,000), 3 at step 4, 3 at step 8, 2 odd (7 x 40 x 9 at origin 5; 11 x 17 x 6 at steps 2, 3, 5); 3248 of 3248 volumes | 171,857,760 floats (includes the real-context line below) | 0 | root register perturbed by 1.0f: exactly 1 float reported, 112 of 112 programs; a root input perturbed: 1 float of the root changed in the finalDensity programs |
| Java: stub volume check, the volume the game asks of a stub against the program's domain | 68,303 stub calls | 0 | none needed to fail (a mismatch is counted and printed) |
| Java: nodes the game's object could not be rebuilt for ("opaque") | 0 of every node | 0 | n/a |
| Java: params round trip, every constant of every node decoded from the block against the game's fields (spline: structure signature with bit sums of locations and derivatives) | 1,813 node params | 0 | n/a |
| Java: real `NoiseChunk` context (beardifier empty, caches on, no blender, `chunk.cachingSamplers()`), fold programs, 3 chunks per program | 11,403,264 floats | 0 | root perturbed (as above) |
| C: `dp_program_check` accepts every block | 112 blocks | 0 rejected | see mutants |
| C: `dp_program_check` rejects blocks with one field corrupted (head, domains, every node: op, dom, flags, pad, nin, inputs, params offset and length, unused slots, interval, host, noise slot, gradient axis, slice and interpolated constants, spline header, nodes, child, coordinate, counts and offsets) | 38,867 mutants | 0 accepted | the 112 unmutated blocks are accepted |
| C: `dp_vol_derive` against the volumes the game asked | 8,468 domain volumes | 0 | n/a |
| C: `dp_run` with the real allocator (liveness, aliases, in place) against a reference run that gives every node its own register, test kernels that mix every input, host registers filled | 168,059,136 floats of root registers over every request volume of every program | 0 | one register short of the arena is refused (`DP_E_ARENA`) in every program |
| C: Java liveness simulation against `dp_run` stats (peak live registers, peak floats, in place, aliases, hosts, nodes) | 784 numbers | 0 | n/a |
| C: synthetic programs (constant 2, constant 3, add, cache, add, copy; host register on a slice domain with a broadcast kernel) with hand computed results | 13 checks | 0 | missing kernel, small arena, bad volume, missing host register each refused with its code |

Peak live registers for the overworld `finalDensity` (`overworld-finalDensity` and `-fold`, 232 and 237 nodes, request volume the 16 x 384 x 16 chunk, command `ftest`):
12 registers, 591,056 floats (2.25 MiB), arena 591,056 floats; 205 (fold: 210) kernels, 22 (27) aliases, 113 reuses in place, 5 (0) host registers.
Nether, end, caves, floating islands: 5 or 6 registers, 65,536 to 131,072 floats. The numbers are the C `dp_run` plan and equal the independent Java simulation.

Card proof (`logs/gate/20261115-061647-flatten-card-asm.txt`, command of INDEX 1.8): zero diagnostics, 2,496 lines of assembly, x87 instructions 0, no vector instruction
(the file is integer code), calls: the file's own `al_get`, `al_put`, `check_core`, `dp_vol_derive`, `op_info`, `spline_check`, `vcopy` and two indirect calls (the kernel and the kernel's
check); no libc and no `mc_gather16` call. Not run on the card (rule 3).

### 7.3 What failed or surprised (expected, happened)

- Expected the C gate to pass on the first run; happened (`20261115-060728-flatten-c.txt`): `plan differs from run`, 39 reports. Cause: the gate compared the dry run's kernel count (0, kernels were
  counted only in the run) with the run's. Fixed in `flatten.c` (the plan counts the kernels the program makes) and the dry run reports them; later runs pass.
- Expected a program on one volume; happened: the game evaluates slice inputs and interpolated inputs on volumes of their own (section 4), found by reading the bytecode before writing the format, then
  proved by the stubs (0 mismatches over 68,303 stub requests).
- The first control of a leaf node (`finalDensity` node 0 perturbed) changed 0 root floats (masked by the structure above it); replaced by perturbing the root's first input, which changes 1 float.
- Expected `ContextBound` nodes to be only host nodes; the real `NoiseChunk` context holds the beardifier key always (value 0.0 when no structure), so `fold = true` exists and is gated against the
  real `NoiseChunk` sampling (11,403,264 floats, 0 different).
- Process slips (no effect on the tree): a typed `rm -f /dev/null` (removed nothing: `/dev/null` is intact, `ls -la` after) and a `python3 --version` probe in one command line (printed nothing that was used; no Python was run for any work).

### 7.4 Not done, not proven

- Not run on the card (rule 3); only the assembly proof exists. Kernels of other fronts are not called by any gate here: the C gate runs test kernels. A gate that runs the real kernels through `dp_run`
  against the game is the coordinator's integration step (the harness already has the blocks and the reference).
- The params of classes owned by other fronts are the layouts of section 5, written but not yet read by their kernels. The spline front (`dp/spline/SplineFlattener`) writes its own params block (head with
  `ncoord` at offset 12) and the same input convention (`coordinates[c]` = the sampler of `SamplerCoordinate.index == c`): the integration is to put its block in place of `Flattener.spline()`'s params.
  Noise objects are slots only (`Result.noises`, `dp_head.nnoise`); the noise front's table writer has to serialize them.
- A non-empty context (blender active, structures near) is only a flag and a host node: no gate runs a program against a real blender or a real beard. `FindTopSurface` is always a host node (6 of the 112
  programs, `chunkSurfaceLevel` and the aquifer surface level), so `chunkSurfaceLevel` is flattened but not computed by the card.
- `DP_MAX_NODES` is 1024 and `DP_MAX_DOMS` 64 (the largest program has 237 nodes and 7 domains); a node with more than 8 inputs becomes a host node (none occurs).
- `Flattener` is not wired into `Offload` or any mixin; it is a library.

### 7.5 Needed in shared files

- `docs/INDEX.md` regenerated by `docs/mkindex.sh` so that the files above are listed.
- `src/card/dp/mcdensity.h`: a kernel of a deriving op (slice, interpolated) needs `dp_vol_derive` and its domain kinds from `flatten.h`; if the kernels of other fronts include only `mcdensity.h`,
  move `dp_vol_derive`, `dp_vol_fill` and the `DP_DOM_*` constants there (the interpreter does not change).
- `src/card/dp/mcdensity.h` has no arity in the kernel type: a kernel serves one opcode and knows its own input count (`enum dp_op` documents the input order). If one kernel serves several opcodes
  it needs the opcode in its params; none of the ops here needs it.
- The request path (kind 49) must carry the host registers (`nhost` of the head) next to the block; their length is `npad` of the host node's domain (a program with `fold = true` has none except `FindTopSurface`).

### 7.6 Design

```
╔══════ host: game JVM, plain Java (mod/.../dp/flatten; gate: out/harness/flatten/Gate) ═══════╗
║ RandomState.getSampler(finalDensity): 221 sampler objects, depth 43, 10 reached twice        ║
║    │ reflection over record components and spline coordinates (SamplerTree)                  ║
║    ▼                                                                                         ║
║ ┌──────────────────────────────────────────────────────────────────────────────────────────┐ ║
║ │ Flattener.flatten(root, fold): a node is (sampler object, domain), inputs first          │ ║
║ │ 232 nodes, 7 domains (16x384x16, 5x49x5 corners, y slices), 5 host registers (fold: 0)   │ ║
║ └────────────────────────────────────┬─────────────────────────────────────────────────────┘ ║
╚══════════════════════════════════════╤═══════════════════════════════════════════════════════╝
                                       │ block: head, 232 nodes, 7 domains, params: 46,656 B    
                                       ▼                                                        
╔════════════ card side: src/card/dp/flatten.c (integer code, 0 x87, 0 libc calls) ════════════╗
║ dp_program_check(blk, len): every offset, index, domain, params proven first;                ║
║    38,867 corrupted blocks, one field each: 38,867 rejected                                  ║
║    ▼                                                                                         ║
║ dp_run(blk, vol, kernels[69], arena, host_regs)                                              ║
║    plan: free after last use, aliases (CACHE, BLEND, CONTEXT), in-place reuse                ║
║    overworld finalDensity: peak 12 live registers, 591,056 floats, 113 of 205 in place       ║
║    run: one kernel per node, in program order, over the node's domain volume                 ║
║ ┌──────────────────────────────────────────────────────────────────────────────────────────┐ ║
║ │ kernels (other fronts): noise, arith, spline, ...   dp_kernel(vol, params, in, out)      │ ║
║ └──────────────────────────────────────────────────────────────────────────────────────────┘ ║
╚══════════════════════════════════════════════════════════════════════════════════════════════╝
```
