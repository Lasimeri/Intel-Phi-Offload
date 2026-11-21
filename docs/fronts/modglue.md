# Front `modglue`: the density volume of a chunk from the card (mod 0.6.0)

Owner paths: `src/host/mcsoft.c`, `src/host/dp_api.c`, everything under `mod/`, `out/harness/gate6.sh`, `out/harness/gate6src/`, `out/harness/gate6/`,
`out/harness/modglue/`, this file, `logs/gate/*-modglue-*.txt`. Game 26.3 (read with `javap -p -c -cp "$HOME/.minecraft/versions/26.3/26.3.jar" '<class>'`).

## 1. What the game does at the call (from the bytecode)

`NoiseBasedChunkGenerator.doFill(NoiseChunk, ChunkAccess)` (private), in order:

1. `NoiseChunk.volume()` is the chunk volume: built by `chunkVolume(chunk, noiseSettings)` as `new DensityVolume(16, noiseSettings.height(), 16, chunkPos.getMinBlockX(),
   noiseSettings.minY(), chunkPos.getMinBlockZ())`: the six-argument constructor, so all steps are 1.
2. `NoiseChunk.cachingSamplers()` is a `DensitySamplerSet` made by `RandomState.samplersWithContext(SamplerContext)` in the `NoiseChunk` constructor.
   `DensitySamplerSet.get(DensityFunction)` (class `RandomState$2`) is `bind(RandomState.getSampler(fn), context)`: `getSampler` is a `computeIfAbsent`
   in the `DensityFunctionCompiler`'s map, so one RandomState gives ONE sampler object per density function (the same instance for every chunk), and `get` wraps
   it in a new `DensitySampler$Bound(sampler, context)` each time.
3. `settings.value().noiseRouter().finalDensity()` is the function: `Bound b = cachingSamplers().get(finalDensity)`.
4. `ScopedDensityBuffer buf = b.sampleVolume(volume)`. `Bound.sampleVolume(DensityVolume)` is `context.acquireBuffer(volume)` followed by
   `Bound.sampleVolume(DensityBuffer, DensityVolume)` which calls `sampler.sampleVolume(context, buffer, volume)`.
5. The loop over z, x, y (from the top) reads `buf.get(volume.indexUnchecked(x, y, z))` = index `y + (x + z * sizeX) * sizeY`, the card's own order.
6. `buf.close()` in a try-with-resources (the game closes it).

The class holds a second call of the same method (`Bound.sampleVolume(DensityVolume)`, in another method, the preliminary surface walk): a handler
targeting `doFill` leaves it alone.

## 2. How the call is recognised

The serving mixin (`mixin/DensityFillServe`) is a `@Redirect` of exactly that invoke inside `doFill`. So the sampler IS the generator's finalDensity and the volume IS
`NoiseChunk.volume()` by construction; `DensityCard.serve` still proves it before it uses an ask:

| Check | How | If it fails (counted, the game computes) |
| --- | --- | --- |
| the sampler is the one the ask flattened | `ask.sampler.get() == bound.sampler()` (identity; the ask took it from `randomState.getSampler(settings.noiseRouter().finalDensity())`) | "the ask named another sampler or volume" |
| the volume is the chunk volume | `ask.volume.equals(volume)`; with no ask: `sizeX == 16 && sizeZ == 16` and all steps 1 | "not a chunk volume" |
| no structure beard | `bound.context().getField(Beardifier.CONTEXT_KEY) == Beardifier.EMPTY` (identity). The `NoiseChunk` constructor always sets this key; `Beardifier.forStructuresInChunk` returns `EMPTY` when no structure start is near | "structure beard" |
| no blending | `bound.context().getField(Blender.CONTEXT_KEY) == null`. The constructor sets the key (with the alpha and offset samplers) only when `!blender.isEmpty()` | "blending" |
| the program is offloadable | the flattened program (`Flattener.flatten(sampler, true)`: context nodes folded) has 0 host nodes and passes `dp_program_check_kernels` | "not offloadable: <reason>" (the end preset: 1 host node, `EndIsland`) |

The folded program is valid only for the empty context (flatten.h: VALID FOR THE EMPTY CONTEXT), which is what the first two rows establish.

## 3. The design

```
 mixin ChunkGeneratorBiomes (end of biome stage)    mixin ChunkGeneratorTrace (buildTerrain queued)
              \                                          /
               +--> DensityCard.aheadFor(generator, randomState, originX, originZ)
                       sampler = randomState.getSampler(finalDensity); Program.of(sampler) (flatten once, native copy)
                       ticket = CardLink.submit(DpRunner, Job(program, chunk volume, float[]), urgent = false)
                       AHEAD[(generator, originX, originZ)] = ask          (cap phioffload.dpAhead = 128 chunks, oldest dropped)
 CardLink thread "phioffload-card": takes queued tickets of ONE runner, up to 64 (phioffload.dpJobs) that fit below 32 MiB,
      DpRunner.run under the window lock: block written in the window, dpw_check (libdp.so) on it, kind 49, floats copied into the jobs
 mixin DensityFillServe (doFill's finalDensity call) --> DensityCard.serve(generator, bound, volume)
      OFF: the game.  Reasons of section 2 fail: the game.  CHECK: await the ask, the game computes, compare, the game's buffer is used.
      ON fallback=host: ask answered: card floats into ctx.acquireBuffer(volume); not answered or never asked: the game (counted "not ready").
      ON fallback=off: wait for the card without limit (CardLink.Ticket.await, patient), ask on demand when none; only a stopping server lets the game run.
```

One thread sends kinds 48 and 49 (a Perlin batch stops at a density ticket and the reverse), so the window's data area has one request at a time.

## 4. Files

Added: `src/host/dp_api.c` (flat face of libdp: `dp_api_vol`, `dp_api_program_ok`, `dp_api_density`, `dp_api_layout`; `dp_density_arena_bytes`, `dpw_check`, `dp_density` come from their own sources),
`mod/.../dp/card/{DensityCard,DpRunner,DpLib,Program}.java`, `mod/.../mixin/DensityFillServe.java`, `out/harness/gate6.sh`, `out/harness/gate6src/OffloadGate6.java`,
`out/harness/modglue/build-native.sh`, `out/host/libdp.so` and `out/soft/mcsoft` (build outputs), this file.

Changed (reason):

| File | Why |
| --- | --- |
| `src/host/mcsoft.c` | answers kind 49 with `dpw_check` and `dpw_slice` (one slice), kind 48 unchanged |
| `mod/.../card/CardLink.java` | a ticket of another kind (`Runner`): batching of one runner, `exchangeOther` under the window lock, `cancel`; `persist` takes the attempt as a `Supplier`; Perlin path unchanged |
| `mod/.../card/NativeLib.java` | `dpPath()`: libdp.so from `-Dphioffload.dplib`, `PHIOFFLOAD_DPLIB`, or the jar |
| `mod/.../offload/Offload.java` | one line: `DensityCard.report()` in the profile |
| `mod/.../mixin/ChunkGeneratorBiomes.java`, `ChunkGeneratorTrace.java` | one line each: ask the density volume ahead where the Perlin lattices are asked |
| `mod/.../PhiOffload.java` | version 0.6.0 in the start-up line, with whether libdp loaded |
| `mod/.../PhiAudit.java` | handlers on `NoiseBasedChunkGenerator` 11 to 12; audit line for libdp |
| `mod/src/main/resources/phioffload.mixins.json` | `DensityFillServe` |
| `mod/build.gradle` | `libdp.so` into `natives/linux-x86_64` of the jar |
| `mod/gradle.properties` | `version=0.6.0` |

## 5. Build lines

`bash out/harness/modglue/build-native.sh` prints and runs both (clang, `-Wall -Wextra -Werror`, zero diagnostics). The source set is dpworker.c and what it calls: when dpworker.c gains a source
(cardterrain added `terrain.c`, `aquifer.c`, `blocks.c` at 07:08), the list in the script gains it.

```
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mavx2 -mfma -Isrc/card/dp -Isrc/card -Isrc/host -fPIC -shared -o out/host/libdp.so \
  src/host/dp_api.c src/card/dpworker.c src/card/dp/{flatten,link,arith,interp,noise,spline,terrain,aquifer,blocks}.c src/host/mcperlin_scalar.c -lm
clang -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -mavx2 -mfma -Isrc/card/dp -Isrc/card -Isrc/host -I wrapper/card/vpu -o out/soft/mcsoft \
  src/host/mcsoft.c src/card/mcworker.c src/card/dpworker.c src/card/dp/{flatten,link,arith,interp,noise,spline,terrain,aquifer,blocks}.c src/host/mcperlin_scalar.c -lm
cd mod && flock ../out/harness/run.lock ./gradlew build --offline          # mod/build/libs/phioffload-0.6.0.jar
cd mod && flock ../out/harness/run.lock ./gradlew runAudit --offline [-PbesideMod=$HOME/.minecraft/mods/lithium-fabric-0.26.3+mc26.3.jar]
SOFT_WINDOW=<file> out/harness/gate6.sh soft | soft-late      (it takes the flock itself: do not wrap it)
out/harness/gate6.sh card                                      (COORDINATOR ONLY: the real window; refuses while a game runs)
```

The library is built `-mavx2 -mfma` (the flags of the link gate; contraction stays off): the jar's libdp.so needs AVX2 on the host (the Ryzen 7 5800X has it). It runs only
the check and the arena in the mod; `dp_density` runs on the host only in the software worker and gates.

## 6. Results (jar `mod/build/libs/phioffload-0.6.0.jar`, 281,623 bytes, sha256 `08fec0b99a25343d26e093e0651c1bfb6d76fad6ad5acdc3318ad5f421b3cb12`)

Build: `./gradlew build --offline`: BUILD SUCCESSFUL, zero warnings (`-Xlint:all -Werror`). libdp.so sha256 `44bbb162f8388f1118684c4318178708f5e8c1d224f2e0923521ca52b4f577c7`,
mcsoft `5c08ae483c16ea01083c008215da47c7a9bca224348a7a94b72f9cc057d05b2a`.

Audit (`./gradlew runAudit`, and with `-PbesideMod=lithium-fabric-0.26.3+mc26.3.jar`, read only): `NoiseBasedChunkGenerator: handlers 12, want 12` (the redirect landed; the
injector is required, so a miss would have crashed the class load), every other target as before, `density library: libdp.so loaded; struct sizes 64/64/64`,
`reach 96: exceptions 0`, `PHIOFFLOAD AUDIT PASS` both times.

Gate 6, software worker, `SOFT_WINDOW=out/harness/modglue/run/w6.bin out/harness/gate6.sh soft`, log `logs/gate/20261115-071750-modglue-gate6-soft.txt`
(threads 0 to 2 overworld on one RandomState, 3 nether, 4 caves, 5 end; 40 chunks each; 240 chunks, 16,384,000 floats a mode; the gate flattens the four programs itself:
overworld 237 nodes, nether 17, caves 17, end 29 with 1 host node, not offloadable):

| Mode | Floats differing from the game (compared with the game's own sampler on a second NoiseChunk) | Served from the card | Computed by the game | Check compared / different | Requests |
| --- | --- | --- | --- | --- | --- |
| CHECK | 0 of 16,384,000 | 0 (the game's buffer is used) | 55 (beard 18, not offloadable 37) | 13,942,784 / 0 (equals the eligible floats, asserted) | 147 of 1.3 jobs |
| ON, fallback=host | 0 | 150 | 90 (55 above + 35 not ready) | 0 / 0 | 92 of 1.8 jobs |
| ON, fallback=off | 0 | 185 (every eligible chunk, asserted) | 55 (exactly beard and not offloadable) | 0 / 0 | 143 of 1.4 jobs |

Controls: a flipped bit is seen by the gate's comparison; a context holding a Blender key is counted as "blending" (1) and the game's result comes out. Chunks 8 and later with
k mod 10 = 7 carry a Beardifier that is not EMPTY: counted "structure beard".
`soft-late` (`logs/gate/20261115-071800-modglue-gate6-soft-late.txt`): the worker appears late; the link repeated its request 2 times over 4.75 s, then 48 of 48 chunks from the card,
0 by the game, 0 floats differing. Old gate: `SOFT_WINDOW=... flock out/harness/run.lock out/harness/gate5.sh soft -Xmx1g`, log `logs/gate/20261115-071810-modglue-gate5-soft.txt`: PASS, 11,364 fills a mode, floats differing 0
in all three modes, CHECK compared 37,447,768 different 0.

## 7. Not done, and what the gates do not prove

- The card is untouched: kind 49 through the real worker from Java, the real window and the mod's timing are UNVERIFIED. `out/harness/gate6.sh card` is the coordinator's.
- The software worker runs one slice: it proves the request layout, the check, the batching and the floats, not the pool or the card's compute. Its timings (3 ms a job) say nothing about the card.
- The gate sleeps 40 ms before each chunk (`gate.thinkMs`) to stand for the time between the biome stage and doFill; fallback=host's share served from the card depends on it (150 of 175 eligible).
- The blending path is proven with a synthetic context (a Blender key holding `Blender.empty()`), not a real blender; the real one is read from the bytecode only.
- The end preset is not offloadable (EndIsland host node): the game computes it, counted. A host-node register is not built by this front.
- Asks for chunks that turn out to have a beard are wasted card work (counted "asks unused"); the beard is known only inside doFill.
- Not run: the game itself with the jar (forbidden), so the start-up line and the profile file are checked only through the gate's `DensityCard.report()`.
- libdp.so is `-mavx2`: a host without AVX2 would fail at the first use (the jar line says "density volumes from the card: no (...)" only when the load fails, not on SIGILL).

## 8. Coordinator's card gate

```
cd "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload" && out/harness/gate6.sh card
```
