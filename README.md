# Intel-Phi-Offload

A Fabric mod for Minecraft 26.3 (`phioffload`, version 0.5.2) that computes the Perlin noise volume
fills of world generation on an Intel Xeon Phi 7120A coprocessor (Knights Corner), on the
120-thread pool of the VPU worker of
[Intel-Phi-AVX-512-C](https://github.com/Lasimeri/Intel-Phi-AVX-512-C), bit for bit equal to the
game's own result. It also measures where world generation and ticking spend their time, and it can
raise the view distance the integrated server accepts.

Everything stated here was measured on one machine on 2026-11-14: a Ryzen 7 5800X host (16 logical
cores) with one Xeon Phi 7120A (card 0). Each number names the file under `logs/` it comes from.
What was not measured is listed under [Limits and open problems](#limits-and-open-problems).

This project is not affiliated with Mojang or Microsoft. The repository holds no game code.

## Version 0.6.1: the density program on the card

This tree builds mod 0.6.1 (`mod/build/libs/phioffload-0.6.1.jar`). Everything below this section
describes 0.5.2 and stays true for the Perlin fills. Beyond them, 0.6.1 moves the whole density
program of a chunk (the game's `finalDensity`, a tree of compiled samplers, 237 nodes in the
overworld once folded) to the card as worker request kind 49 (`K_MC_DP`, `src/card/dpworker.c`):

- `src/card/dp/`: the kernels, one source for the host (clang) and the card (`-DKNCV_CARD`), on the
  vector layer `kncv.h`: arithmetic with correctly rounded division and square root built from
  `vrcp23ps`/`vrsqrt23ps` and fused residuals, splines, interpolation, noise, the flattener and its
  interpreter (`flatten.c`, `link.c`), aquifers, block storage with heightmaps, the terrain job
  (`terrain.c`) and a surface-rule evaluator (`surface.c`, not yet used by the mod).
- `mod/`: the mixin `DensityFillServe` serves `doFill`'s one `finalDensity` volume from the card;
  `dp/card/` flattens the program once per world, asks for chunks ahead, cuts each chunk into pieces
  on the program's cell boundaries so that one chunk spreads over several card threads, and predicts
  which chunks carry structure beards (those the game still computes itself).
- `src/card/patch-wrapper-kind49.sh` adds kind 49 to the wrapper's worker;
  `patches/wrapper-kinds-48-49.patch` is the resulting change to Intel-Phi-AVX-512-C `e56d8a5`.

| Claim (2026-11-15 unless stated) | State | Evidence |
| --- | --- | --- |
| Every kernel equals the game's classes on the host | spline 16,384,000, blocks 173,953,024, aquifer 114,032,640, arith 355,166,288, flatten 171,857,760, link 160,454,496, terrain 614,727,680 values compared, 0 different | rerun 2026-11-21: `restore/gate-logs/`, `logs/gate/20261121-*` |
| Whole density programs on one card thread | 51 programs, 357 volumes, 10,568,142 floats, 0 different | session record; log not in the repository |
| Kind 49 on the card's 120 threads through the worker protocol | 120 chunks, 0 of 11,796,480 floats wrong | session record; log not in the repository |
| Mod 0.6.1 against the game, real card, check mode | 26,132,480 floats compared, 0 different | session record; log not in the repository |
| One live session of 0.6.1 (view distance 96) | 2,232 chunks; 2,133 densities from the card, 99 by the game (structure beards); 0 errors | session record; profile not in the repository |
| Faster than 0.5.2 | **No.** The fill stage took 21.481 ms a chunk (0.5.2: 11.267 ms): the host waited 15.5 ms a chunk for answers, while the card's pool was busy about 3 % of the time | session record (the 3 % is arithmetic from the profile) |
| The card worker built from this tree | **Not verified.** Built with today's compiler it differs from the worker run on 2026-11-15 (380,144 B against 376,048 B) | `restore/REPORT.md` |

The working tree of 0.6.x was lost before it was committed, and was rebuilt on 2026-11-21 from the
recorded sessions that wrote it. The mod built from it is byte-identical to the 0.6.1 jar used on
2026-11-15 (293,764 B, sha256 `a5720daa...4ba1a1`, 79 of 79 entries); most logs of 2026-11-15 could
not be recovered. Method, proofs and every gap: `restore/REPORT.md`.

## Status

| Claim | State | Evidence |
| --- | --- | --- |
| The card kernel equals the game's `PerlinNoise.addToVolume` | 318,740 of 318,740 points, 0 wrong, on the card | `logs/gate/20261114-184626-stage5a-perlin-kernel-builtins-card.txt` |
| The same kernel serves `SmearedPerlinNoise.addToVolume` | gated on the card | `logs/gate/20261114-192642-smeared-noise-card.txt` |
| The whole offload path (mod 0.5.2, real card, 15 threads) | 37,890 fills in each of 3 modes, 0 floats differing; check mode compared 125,917,946 floats, 0 different | `logs/gate/20261114-221814-phioffload-0.5.2-gate5-card.txt` |
| A live world generated with card noise only | 10,690 chunks, 1,610,104,014 points from the card, 0 noise fills by the host's code, 0 errors | `logs/live/20261114-233213-052-moving/profile-close.txt` |
| Generation is faster than without the card | indicated, not proven: see [Measurements](#measurements) | same folder |
| The host waits for a silent card (`fallback=off`) | proven against the software worker only, never against a silent card | `logs/gate/20261114-221735-mod052-gate5-soft-late.txt` |
| View distance above 32 | proven headless at 96; not verified in a live world | `logs/gate/20261114-221735-mod052-runAudit.txt` |

## What runs where

| Work | Where | Note |
| --- | --- | --- |
| `PerlinNoise.addToVolume`, `SmearedPerlinNoise.addToVolume` (noise over a grid) | card | the only work the mod moves |
| Per-axis preparation of a fill (wrap, floor, fractions, smoothstep, in double and float) | host | small tables, sent with the request |
| The density program around the noise (splines, operators), interpolation, aquifers | host | 11.7 %, 8.0 %, 7.6 % of generation CPU |
| Single-point noise (`NoiseStack` point form) | host | 3.6 % of generation CPU |
| Surface material rules, block storage and heightmaps, features, structures, carvers | host | not moved |
| Light, chunk ticks, entities, loading and saving chunks | host | not moved |
| Chunk meshing and rendering (client) | host and GPU | not moved |

The percentages are shares of the host CPU samples that touch world generation classes (9,168 of
38,996 samples), from `logs/live/20261114-233213-052-moving/generation-breakdown.txt`.

A chunk that already exists on disk is loaded, not generated: no noise is computed and the card
receives no request for it.

## Design

```
╔═ host: Minecraft 26.3 JVM, Fabric Loader 0.20.1, phioffload 0.5.2 (Ryzen 7 5800X) ═══════════╗
║ Worker-Main threads: biome task ─▶ terrain task (noise chunk, fill, surface, carvers)        ║
║   Offload: a lattice per noise family, learned per generator and stage; a fill inside its    ║
║   family's lattice is served from the card's floats (125,917,946 compared, 0 different)      ║
║   asked ahead: at the end of biomes, when terrain is queued ─▶ back of the queue             ║
║   asked now: stage start, a fill no lattice covers, a column query ─▶ front of the queue     ║
║ thread phioffload-card (CardLink): all waiting tickets ─▶ ONE request (5.06 measured)        ║
║   fallback=off: a late or unreachable card is asked again every second, stages wait          ║
╚═════════════════════════════════════════════════════════════════════════════════════════╧════╝
                                   stage 0.069 ms; round trip 1.422 ms; copy out 0.180 ms │     
                                                                                          ▼     
┌─ window /dev/shm/phi-hostmem, matrix data [1, 32) MiB, shared with the card ────────────┬────┐
│ lock word at 15360 = owner pid, held from staging to copy-out; request at 64, reply at 256   │
│ PHMC block: head │ records (pieces of <= 2048 floats, largest first) │ tables │ floats out   │
└─────────────────────────────────────────────────────────────────────────────────────────┴────┘
                                               300.7 records and 385,835 floats a request │     
                                                                                          ▼     
╔═ Xeon Phi 7120A, card 0: /opt/phi/vpu/phi-vpu-worker-mc, matrix service, kind 48 ═══════╤════╗
║ pull 0.221 ms ─▶ record i on pool thread i mod 120: compute 0.475 ms ─▶ push 0.658 ms        ║
║ 120 pool threads, 512-bit kernel of src/card/mcperlin.c: float32, 16 lanes, no x87           ║
║ not on the card: density program, aquifers, surface rules, carvers, features, light, ticks   ║
╚══════════════════════════════════════════════════════════════════════════════════════════════╝
```

The numbers in the diagram are those of the 0.5.2 card gate (15 threads, 40 chunks a thread). The
diagram is generated: `awk -f docs/diagram-050.awk docs/diagram-052.dsl`.

### Why a request must carry many fills

One noise layer of one chunk costs the game 11.2 to 23.8 us on one host thread
(`logs/gate/20261114-175411-host-perlin-baseline.txt`). The smallest request to the card costs
0.237 ms (`logs/gate/20261114-175451-card-request-floor.txt`). One fill a request is therefore 10 to
21 times slower than the host. The card's arithmetic is not the cost, the link is: on a
16,777,216-element test the units computed in 1.426 to 1.482 ms while moving the data took 22 to 25
ms each way (`logs/gate/20261114-174047-stage1-poly120.txt`).

The game asks for fills one at a time, synchronously, inside the terrain task. The mod therefore
predicts them:

1. **Families and lattices.** A fill is described by its noise (permutation table and offsets), its
   axis frame, its steps, its phases relative to the chunk, its scales, its amplitude and, for the
   smeared noise, its vertical smear. Fills that agree in all of these form a family. Per generator
   and per stage (biomes, terrain, 16 kinds of column query) the mod learns each family's bounding
   box relative to the chunk.
2. **Asking ahead.** When a chunk's biome stage ends and when its terrain task is queued, the mod
   asks the card for every learned family over its whole box.
3. **Serving by containment.** A noise value at a point does not depend on the bounds of the fill
   that contains it, so a fill inside a box already computed is copied out of it, bit for bit.
4. **Fills that were not predicted.** With `fallback=host` the game's own code computes them. With
   `fallback=off` they go to the front of the card's queue and the calling thread waits.

One of the game's noises is sampled with its axes exchanged (at z, x, 0). Seen in the chunk's frame
it never repeats, so the mod recognises it in a second frame (since 0.5.2).

### The card link

One thread (`phioffload-card`, `card/CardLink.java`) owns the card. It merges every waiting ticket
into one request by relocating their records: at most 64 tickets and 1,048,576 output floats by
default. Each fill is cut into pieces of at most 2,048 floats (`card/FillBlock.java`), the pieces are
sorted largest first and interleaved across tickets, and the worker runs piece i on pool thread
i mod 120. The window's lock word holds the owner's process id from staging to copy-out; a lock
whose owner no longer exists is taken over (`src/host/pvc.c`).

### The request (kind 48, `K_MC_PERLIN`)

`src/card/mcperlin.h` defines the block: a 64-byte head (magic `PHMC`, version 1), 64-byte fill
records, then the tables. The host does the double precision work of each axis; the card does the
permutation lookups (a 16-lane gather, `src/card/mcgather.S`) and the float32 arithmetic
(`src/card/mcperlin.c`). The worker checks every offset of a block before any thread follows it
(`src/card/mcworker.c`). Java float arithmetic is strict, so the kernel is compiled with
`-ffp-contract=off` and uses separate multiply and add; the build refuses any x87 instruction in
the mod's objects.

## Measurements

### Terrain stages, wall time a chunk

Measured by the mod's own counters around the game's methods. The wall time of a call includes
waiting for a CPU core and, with the offload on, waiting for the card.

| Build | Mode | Chunks | `doFill` | `buildSurface` | Source under `logs/live/` |
| --- | --- | --- | --- | --- | --- |
| 0.2.0 | no offload, measuring only | 3,087 | 14.864 ms | 14.462 ms | `20261114-182849-final/profile.txt` |
| 0.4.1 | one synchronous request a chunk | 4,343 | 18.181 ms | 14.661 ms | `20261114-195015-041-first-scale/profile.txt` |
| 0.5.1 | asynchronous, lattices, `fallback=off` | 4,958 | 15.057 ms | 18.896 ms | `20261114-221223-051-load-only/profile-close.txt` |
| 0.5.2 | the same with the second frame | 10,690 | 11.267 ms | 14.074 ms | `20261114-233213-052-moving/profile-close.txt` |

These sessions are not a controlled comparison: the terrain, the view distance and the number of
generation threads differ between them, and they were not interleaved. They indicate that 0.5.2 is
the first build whose `doFill` is below the build without offload; they do not prove a speedup.

The ceiling of this approach is known: without offload the two noise fills took 14,738.160 ms of
94,117.980 ms of terrain thread time, 15.7 % (32.1 % of `doFill`), in the 0.2.0 session.

### Fills in a live world (0.5.2, 10,690 terrain stages)

| Quantity | Value |
| --- | --- |
| Fills served from a lattice computed ahead | 2,686,122 |
| Fills sent to the card on demand, inside a stage | 7,356 (0.688 a chunk; 0.5.1 had 26.1) |
| Fills sent to the card on demand, outside a stage | 3,816 |
| Fills computed by the host's code | 0 |
| Points computed by the card | 1,610,104,014 |
| A stage waited for its floats | 4.888 ms on average |
| Errors, internal faults | 0, 0 |

### Host CPU while moving through new terrain (0.5.2)

Kernel counters of the game's threads over 20 s, in percent of one core
(`logs/live/20261114-233213-052-moving/threads-second-sample.txt`): 503.0 % in all, of which the
game's worker pool 221.2 (73 % of its CPU samples are world generation), chunk meshing 73.7, render
thread 56.2, garbage collector 64.6, the mod's card thread 22.0, culling 19.0, server thread 17.6,
JIT compiler 16.4, disk I/O 8.7.

CPU-time samples of the Java threads by kind of work
(`logs/live/20261114-233213-052-moving/cpu-by-work.txt`, 38,996 samples): frame rendering 30.1 %,
world generation 23.3 %, chunk meshing 21.8 %, loading and saving 5.5 %, server tick 4.4 %, light
2.7 %. The classifier files part of the meshing threads' samples under rendering.

The mod removes the volume noise from the host. It does not make a moving player's host load low:
most of that load is rendering, meshing, garbage collection and the parts of generation that are
not noise.

### The card request (0.5.2 card gate)

5.06 tickets, 300.7 records and 385,835 floats a request; host side 0.069 ms staging, 1.422 ms round
trip, 0.180 ms copy-out; on the card 1.387 ms = 0.221 pull + 0.475 compute + 0.658 push + 0.033
rest.

## Configuration

`config/phioffload.properties` in the game folder, written with its defaults on first start:

| Key | Values | Default | Meaning |
| --- | --- | --- | --- |
| `offload` | `check`, `on`, `off` | `check` | `check`: the card computes, the game's own result goes into the world and every card float is compared with it. `on`: the card's floats go into the world. `off`: nothing is sent. |
| `fallback` | `host`, `off` | `host` | For `offload=on`, what happens to a fill that was not asked ahead. `host`: the game's code computes it. `off`: it is sent to the card and the host waits as long as the card takes; a card that is late or unreachable makes generation stand still until it answers. |
| `maxViewDistance` | 32 to 124 | 32 | The view distance the server accepts (32 is the game's limit). |

JVM properties: `-Dphioffload.lib` (or the environment variable `PHIOFFLOAD_LIB`) names `libpvc.so`
instead of the copy inside the jar; `-Dphioffload.window` names the window file (default
`/dev/shm/phi-hostmem`); `-Dphioffload.pieceFloats` (2048), `-Dphioffload.batchTickets` (64),
`-Dphioffload.batchFloats` (1048576) and `-Dphioffload.callSeconds` (10) tune the card link.

Commands: `/phi profile` (anyone) prints the head of the profile; `/phi poly` (operators) runs the
worker's polynomial self-test.

Files the mod writes into the game folder: `phioffload-profile.txt` every 30 s of wall clock and
when a world closes, and `phioffload-trace.jfr` when a world closes. **Do not publish the `.jfr`
file:** a flight recording stores the JVM's command line and environment, which for a launched game
can include the session token. That is why this repository carries the text derived from the
recordings and not the recordings.

### View distance

`maxViewDistance` replaces the game's limit of 32 in `ChunkMap` and `DistanceManager` and folds task
priorities beyond the chunk task queue's 46 lanes into the last lane. Build 0.4.0 lacked the fold and
crashed the game at a view distance of 96 (`ArrayIndexOutOfBoundsException: Index 53 out of bounds
for length 46`); `./gradlew runAuditControl` reproduces that crash on purpose and `./gradlew
runAudit` shows it gone: 37,249 of 37,249 chunks in reach filed, 0 exceptions. A live world above 32
has not been verified. The distance within which chunks tick is not extended.

## Building

Requirements: Linux on x86-64, GCC, JDK 25, and for the card side the KNC toolchain of
[Intel-Phi-LLVM](https://github.com/Lasimeri/Intel-Phi-LLVM) with a 7120A sysroot (the script reads
`VCC` and `PHI_SYSROOT_7120A`). Running the mod needs the card, its worker and the shared window of
Intel-Phi-AVX-512-C set up as that repository describes.

```
# 1. The wrapper, at the commit this project was built against, with the worker's new kind
git clone https://github.com/Lasimeri/Intel-Phi-AVX-512-C wrapper
git -C wrapper checkout e56d8a5
git -C wrapper apply ../patches/wrapper-kind48.patch
bash src/card/patch-wrapper-kind49.sh

# 2. The host libraries (both ride inside the mod's jar) and the software worker out/soft/mcsoft
mkdir -p out/host
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -fPIC -shared \
    -I wrapper/card/vpu -o out/host/libpvc.so src/host/pvc.c src/host/pvc_api.c
bash out/harness/modglue/build-native.sh

# 3. The card worker with kinds 48 and 49: out/card/mc/phi-vpu-worker-mc
bash src/card/build-worker.sh

# 4. The mod: mod/build/libs/phioffload-0.6.1.jar
cd mod && ./gradlew build
```

The worker binary gated here was placed on the card as `/opt/phi/vpu/phi-vpu-worker-mc`, beside the
wrapper's original worker, and started with `-v -e 0 -O -S 1 -C 59 -T 2 -R 128 -s 1000 121` and 768
huge pages. The jar goes into the game's `mods` folder with Fabric Loader 0.20.1 and Fabric API
0.166.2+26.3; replace it only while the game is closed.

`build-worker.sh` compiles the Perlin kernel with the KNC builtins by default; `MC_GENERIC=1`
compiles it with plain vector operators instead. The density kernels of `src/card/dp/` are always
written with plain vector operators, and need the compiler change that landed in Intel-Phi-LLVM as
`patches/0018-x86-knc-generic-vector-operations.patch` (commit `81471a8`): generic float32, float64
and int32 vector operations selected as KNC vector instructions. The file
`out/llvm/0018-x86-knc-generic-float32-vector-arithmetic.patch` is an earlier, float32-only draft of
it.

## Gates

| Gate | Command | What it proves |
| --- | --- | --- |
| Mixins land | `cd mod && ./gradlew runAudit` | every handler is merged into its game class (counts per class), the recorder writes, the chunk system holds at a view distance limit of 96; ends before a world loads |
| The crash control | `cd mod && ./gradlew runAuditControl` | the same with the lane fold off: the 0.4.0 crash must appear |
| Beside another mod | `./gradlew runAudit -PbesideMod=/path/to/mod.jar` | the handlers still land (run here beside Lithium 0.26.3) |
| Host side without the card | `SOFT_WINDOW=/path/to/file out/harness/gate5.sh soft` | batching, relocation, shattering and containment against a software worker; proves nothing about the card |
| Waiting | `SOFT_WINDOW=/path/to/file out/harness/gate5.sh soft-late` | with `fallback=off` the host waits for a worker that appears 6 s late |
| The card | `out/harness/gate5.sh card` | the whole path on the real worker, three modes; refuses while a game runs |

The software worker is built with:

```
mkdir -p out/soft
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -ffp-contract=off -I wrapper/card/vpu -I src/card \
    -I src/host -o out/soft/mcsoft src/host/mcsoft.c src/host/mcperlin_scalar.c src/card/mcworker.c
```

`gate5.sh` compiles `out/harness/gate5src/OffloadGate5.java` against the installed game. It needs
the game's jar at `~/.minecraft/versions/26.3/26.3.jar` and a file `out/harness/classpath.txt` that
lists, one path a line, the library jars the game's version file names. That file is local and not
tracked.

Do not run the card gate beside a game that carries a build before 0.5.0: those builds staged their
data without the window's lock.

## Repository layout

| Path | Content |
| --- | --- |
| `src/card/` | the card kernel, the gather, the worker's request check and slice function, the worker build script, compiler test operators |
| `src/host/` | the host client of the worker (`pvc`), its flat API for Java, test clients, the software worker |
| `mod/` | the Fabric mod (Gradle project): `card/` the link to the card, `offload/` the prediction engine, `mixin/` the hooks, `trace/` counters and recorder, `limits/` the view distance |
| `patches/wrapper-kind48.patch` | the three-file change that adds kind 48 to the wrapper's worker (against commit `e56d8a5`) |
| `out/harness/`, `out/jargate/`, `out/recgate/` | sources of the gates |
| `out/tools/` | helper scripts and small C tools used during development |
| `out/retired/` | earlier versions of rewritten mod sources, kept for reference |
| `out/llvm/` | the compiler patch described above |
| `docs/` | the diagram generator and its inputs, and two working notes written early on 2026-11-14 (`plan.md`, `perlin-volume.md`); where they differ from this file, this file is current |
| `logs/gate/` | the output of every gate run |
| `logs/live/` | profiles of live sessions and the text derived from their recordings |

Not tracked: build outputs, the wrapper clone, game logs, crash reports, flight recordings, and the
disassembly dumps of game classes used while decoding the noise. In the tracked logs, paths under
the home directory and a temporary directory were replaced by `$HOME` and `$SCRATCH`.

## Limits and open problems

- Measured on one machine, one card, one day. The window path, card number and worker location are
  those of that machine.
- A speedup of generation is indicated by one session and not proven by a controlled, interleaved
  comparison.
- With `fallback=off` the wait for a silent card is proven only against the software worker. While
  the server is closing and the card does not answer, the game's own code finishes the chunks in
  flight so that the world can be saved.
- Fills still not predicted in a live world: 2 x 2 x 2 terrain fills outside their learned lattice,
  and fills of stages whose ahead-of-time request was absent
  (`logs/live/20261114-233213-052-moving/profile-at-second-sample.txt` lists them with reasons).
- The live sessions ran beside Sodium, Iris, Lithium, Essential and a minimap mod. In the 0.5.1 and
  0.5.2 sessions the mod's counters report 0 errors and 0 internal faults; only Lithium was audited
  for hook conflicts.
- The density program with its interpolation, aquifers, point noise and the terrain blending under
  structures are the remaining vector-shaped work of generation (34.2 % of generation CPU). Moving
  them needs a new worker operation that has not been written.
- The wrapper's slot check `phi-vpu-fexec` returns an all-zero register file on this card since
  2026-11-14, on the original worker and on this one; the cause is not known. The mod does not use
  that path. Logs: `logs/gate/20261114-1851*`, `-185234-*`, `-185338-*`.
- `phi-vpu-resident` from the wrapper's driver checks kills the worker's slot process on this
  worker generation; do not run it.

## History

| Version | Change |
| --- | --- |
| 0.1.0 | the card library inside the jar, `/phi poly` |
| 0.2.0, 0.2.1 | measuring only: counters by mixin, the flight recorder, the profile file |
| 0.3.0 | first offload: `PerlinNoise` fills, one request a chunk, check mode |
| 0.4.0 | `SmearedPerlinNoise` fills, `maxViewDistance`; crashed at a view distance of 96 |
| 0.4.1 | the queue lane fold that removes that crash |
| 0.5.0 | the card thread, batched requests, lattices and containment, `fallback=off` |
| 0.5.1 | with `fallback=off` the host waits for the card without limit |
| 0.5.2 | the second axis frame; reasons for every fill no lattice covered in the profile |

## Licence

MIT, see `LICENSE-MIT`. `mod/gradlew` and `mod/gradle/wrapper/` are the Gradle wrapper as shipped by
the Fabric example mod.
