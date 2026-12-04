# Intel-Phi-Offload

A Fabric mod for Minecraft 26.3 (`phioffload`, version **0.12.0**) that offloads world generation,
full-chunk pipelines, gameplay simulation, and an optional pure 512-bit MVEX graphics renderer onto
an Intel Xeon Phi 7120A coprocessor (Knights Corner), running two zero-overlap `118+1` VPU worker
partitions built atop [Intel-Phi-AVX-512-C](https://github.com/Lasimeri/Intel-Phi-AVX-512-C), paired
with an 8-physical-core pure-VEX (`AVX2 + FMA3 + VEX-SSE3 + F16C`) host FP16 streaming engine.

This project is not affiliated with Mojang or Microsoft. The repository holds no game code.

## Version 0.12.0: Pure 512-bit MVEX offload, 8-core F16C streaming, and dual 118+1 MC + MVEX GFX renderer

This tree builds mod **0.12.0** (`mod/build/libs/phioffload-0.12.0.jar`). Every 0.12.0 number below
was measured on real hardware on 2026-12-03 and 2026-12-04 (AMD Ryzen 7 5800X + Intel Xeon Phi 7120A
Card 0, `SwapTotal: 0 kB`). Full technical breakdown: `docs/mvex-dual-architecture.md`.

```
╔═ Host: AMD Ryzen 7 5800X (16T) | Minecraft 26.3 + Fabric 0.20.1 + phioffload 0.12.0 ═════════╗
║  ┌─ OS / JVM / Display (SMT siblings cpu8..15, 100% free) ────────────────────────────────┐  ║
║  │ GameRendererMvex -> MvexRenderer (/phi gfx on|off|stats) -> NativeImage -> single blit │  ║
║  │ DpRunner (live DPW_J_DENSITY_F16=3, 2.00x cut) | CardLink | Flattener | Pvc (Arena.glb)│  ║
║  └───────────────────────────────────────┬────────────────────────────────────────────────┘  ║
║                                          ▼                                                   ║
║  ┌─ libpvc.so (34,992 B): 8 Physical Cores (cpu0..7), Pure VEX (legacy_sse=0) ────────────┐  ║
║  │ AVX2 + FMA3 + VEX-SSE3 + F16C (vcvtps2ph=34, vcvtph2ps=57, vfma=60, vmovnt=19)         │  ║
║  │ Lock-free 4-Image OOO Ring (5.35M ent/s) | 8C ACES HDR F16->RGBA8 (0.36..0.42 ms HD)   │  ║
║  └──────────────────────────┬─────────────────────────────┬───────────────────────────────┘  ║
╚═════════════════════════════╪═════════════════════════════╪══════════════════════════════════╝
          MC PCIe F16 (2.00x) │                             │ GFX PCIe F16 HDR (2.00x)          
                              ▼                             ▼                                   
┌─ Shared Window /dev/shm/phi-hostmem (Disjoint Control + Data Regions, Zero Collisions) ──────┐
│ Partition 0 (MC):  ctrl -W 0     | data [1..512) MiB   | 4x60 MiB ring [128..368) MiB        │
│ Partition 1 (GFX): ctrl -W 16384 | data [512..1024) MiB| 4x60 MiB ring [640..880) MiB        │
└─────────────────────────────┬─────────────────────────────┬──────────────────────────────────┘
                              ▼                             ▼                                   
╔═ Intel Xeon Phi 7120A Card 0 (61 Cores, 244 HW Threads, OVERLAP_CPUS=0, x87=0 fp64=0) ═══════╗
║  ┌─ Partition 0: phi-vpu-worker-mc ────────┐  ┌─ Partition 1: phi-vpu-worker-gfx ─────────┐  ║
║  │ 118 Pool (cores 0..29, CPUs 1..120)     │  │ 118 Pool (cores 30..59, CPUs 121..240)    │  ║
║  │ + 1 Orch (core 60, CPU 0) | -W 0 -d 1   │  │ + 1 Orch (core 60, CPU 241) | -W 16384    │  ║
║  │ K48..K52: Perlin, DP-F16, World (256MB),│  │ K55 (gfx_mvex.c, 1146 MVEX, 32 CV_F16):   │  ║
║  │ Full Pipeline (Carve/Surf/Feat), Sim    │  │ F16 Quads 146.4 FPS | Voxel DDA 65.2 FPS  │  ║
║  │ GDDR5 Thin Ring: 256 MiB (48x < 12 GiB) │  │ 1280x720 HD, 14.06/16 lanes, 0 GPU 3D ops │  ║
║  └─────────────────────────────────────────┘  └───────────────────────────────────────────┘  ║
║  OS Control Core 60 Spare Threads: CPUs 242, 243 | SwapTotal: 0 kB | 25-Unit ISA Audit PASS  ║
╚══════════════════════════════════════════════════════════════════════════════════════════════╝
```

### What 0.12.0 adds over 0.6.1

- **Pure 512-bit MVEX card kernels (`K48..K52`, `K55`):** all 25 card compilation units pass static
  and disassembly audits with **`x87=0`, `fp64=0`, `host=0`, `0` illegal, `0` suspect**. Includes
  full-chunk card-resident worldgen (`src/card/pipeline.c`, carvers, surface rules, features),
  gameplay simulation (`src/card/gameplay.c`, `sim_{entity,fluid,mob,path,econ,f16stream}.c`), a
  thin `256 MiB` GDDR5 ring (`48x` smaller than `12 GiB`, `src/card/worldstore.h`), and default live
  `DPW_J_DENSITY_F16 = 3` (`393,216 B -> 196,608 B` exact `2.00x` PCIe D2H reduction).
- **8-physical-core pure-VEX host F16C streamer (`src/host/f16_stream.{h,c}` in `libpvc.so`):**
  auto-discovers distinct physical cores via sysfs (`cpu0..7` on Ryzen 7 5800X), leaves all 8 SMT
  siblings (`cpu8..15`) free for OS/JVM/display, enforces `legacy_sse=0` (`742` VEX instructions:
  `AVX2 + FMA3 + VEX-SSE3 + F16C`), drives a lock-free 4-image out-of-order async PCIe ring, and
  runs 8-core ACES filmic FP16 HDR to RGBA8 tonemapping in `0.36..0.42 ms` at `1280x720`.
- **Dual zero-overlap `118+1` Card 0 partitions (`scripts/start-card-worker.sh`,
  `patches/wrapper-mvex-dual-0120.patch`):** splits the 61-core Xeon Phi 7120A cleanly in half
  (`OVERLAP_CPUS=0`):
  - Partition 0 (`phi-vpu-worker-mc`): `118` pool threads on cores `0..29` (CPUs `1..120`) + `1`
    orchestrator on core `60` CPU `0`, `-W 0`, `-d 1`, window `[1..512) MiB`.
  - Partition 1 (`phi-vpu-worker-gfx`): identical separate binary (`476,784 B`), `118` pool threads
    on cores `30..59` (CPUs `121..240`) + `1` orchestrator on core `60` CPU `241`, `-W 16384`,
    `-d 0`, window `[512..1024) MiB`.
- **Pure 512-bit MVEX F16-via-F32 graphics renderer (`K_MC_GFX = 55`, `src/card/gfx_mvex.c`,
  `mod/.../gfx/MvexRenderer.java`, `GameRendererMvex.java`):** replaces Minecraft 26.3's 3D world
  render pass when enabled (`gfx=on` or `/phi gfx on`) with 512-bit MVEX voxel/quad rendering on
  Card 0 Partition 1, returning 3-plane linear HDR FP16 (`CV_F16`) unpacked via 8-core F16C ACES
  tonemap straight into `NativeImage.getPointer()` and blitted once onto `MainRenderTarget`.

### Verified 0.12.0 Hardware Metrics (Card 0 + Ryzen 7 5800X)

| Claim (2026-12-03..2026-12-04) | Measured Ground Truth | Evidence |
| --- | --- | --- |
| 25-unit Card 0 MVEX ISA purity | `x87=0 fp64=0 host=0`; `gfx_mvex.s`: `1146` MVEX, `32` `CV_F16`, `76` `k`-masks; `phi-isa-audit`: `0` illegal, `0` suspect | `logs/gate/20261204-063200-gfx-final-card-isa-audit.txt` |
| Host `libpvc.so` pure-VEX ISA purity | `vex_total=742`, `vcvtps2ph=34`, `vcvtph2ps=57`, `vfma=60`, `vmovnt=19`, `vlddqu=45`, `vhaddps=6`, **`legacy_sse=0`** | `logs/gate/20261204-062600-gfx-v2-host-isa-audit.txt` |
| 8-core F16C live PCIe 4-image OOO ring | `cpu0..7` pack `27.2 GB/s`; `32` OOO images (`983,040` entities in `0.184 s` = `5.35M ent/s`); `2.00x` PCIe cut; `errs=0` | `logs/gate/20261204-055600-f16stream-live-pcie.txt` |
| Pure-MVEX density + full pipeline + gameplay | Phase 2 DP `2.70x` faster vs 0.6.1; Phase 3 pipeline (`K51`) & Phase 4 gameplay (`K52`) `errs=0` on Card 0 | `logs/gate/20261203-172330-phase2-live-card0-gate.txt`, `20261203-174800-phase3-pipeline-card0.txt`, `20261204-053100-phase4-card0.txt` |
| Concurrent dual `118+1` MC \|\| GFX on Card 0 | MC `132.90 Melem/s` concurrent with GFX `14.50M` shaded HD px (`194.9 FPS` raster), `OVERLAP_CPUS=0`, `errs=0` | `logs/gate/20261204-061000-dual-mc-gfx-card0.txt` |
| Pure-MVEX HD F16 HDR quad + voxel DDA + 8C ACES | `1280x720`: F16 quads **`146.4 FPS`** (`6.83 ms`, `14.06/16` lanes, `78.4 FPS` e2e); voxel DDA **`65.2 FPS`** (`15.34 ms`); 8C ACES **`0.36..0.42 ms`**; `errs=0` | `logs/gate/20261204-063300-gfx-final-card0.txt` |
| `phioffload-0.12.0.jar` audit + live dual smoke | `PHIOFFLOAD AUDIT PASS` (`6s`); live `Smoke0120` passes `K_POLY30`, 8C `unpackF16`, `K_MC_GFX=55` F16 HDR + `hdrF16ToRgba8`, and `Pvc.close()`/reopen with `0` SIGSEGV | `logs/gate/20261204-063400-jar0120-audit.txt`, `logs/gate/20261204-063500-jar0120-live-smoke.txt` |
| Live in-window MC 26.3 client gameplay with `/phi gfx on` | **Not yet visually tested** inside an interactive Minecraft 26.3 window (client hook compiled, mixin-audited, and Partition 1 F16 HDR path hardware-verified headless) | See [Limits and open problems](#limits-and-open-problems) |

### Building and Deploying 0.12.0

```
# 1. Clone wrapper and apply the 0.12.0 dual-partition + K48..K55 patch
git clone https://github.com/Lasimeri/Intel-Phi-AVX-512-C wrapper
git -C wrapper checkout e56d8a5
git -C wrapper apply ../patches/wrapper-mvex-dual-0120.patch

# 2. Build the host pure-VEX AVX2+FMA3+VEX-SSE3+F16C libpvc.so and libdp.so (bundled into the jar)
mkdir -p out/host
gcc -std=gnu11 -O3 -mavx2 -mfma -mf16c -msse3 -Wall -Wextra -Werror -fPIC -shared -pthread \
    -I wrapper/card/vpu -I src/host -o out/host/libpvc.so \
    src/host/pvc.c src/host/pvc_api.c src/host/f16_stream.c
bash out/harness/modglue/build-native.sh

# 3. Build the pure 512-bit MVEX card worker (also runs the 25-unit x87=0/fp64=0 ISA audit)
bash src/card/build-worker.sh

# 4. Deploy and launch both disjoint 118+1 workers on Card 0 (phi-vpu-worker-mc & phi-vpu-worker-gfx)
bash scripts/start-card-worker.sh

# 5. Build and audit phioffload-0.12.0.jar
cd mod && ./gradlew clean build runAudit --offline
```

## Version 0.6.1: the density program on the card (historical baseline)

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
| `gfx` | `off`, `on` | `off` | Enables the Partition 1 pure 512-bit MVEX graphics renderer (`GameRendererMvex` -> `K_MC_GFX = 55`). |

JVM properties: `-Dphioffload.lib` (or the environment variable `PHIOFFLOAD_LIB`) names `libpvc.so`
instead of the copy inside the jar; `-Dphioffload.window` names the window file (default
`/dev/shm/phi-hostmem`); `-Dphioffload.pieceFloats` (2048), `-Dphioffload.batchTickets` (64),
`-Dphioffload.batchFloats` (1048576) and `-Dphioffload.callSeconds` (10) tune the card link.

Commands: `/phi profile` (anyone) prints the head of the profile; `/phi poly` (operators) runs the
worker's polynomial self-test; `/phi gfx on|off|stats` (client) toggles the Partition 1 MVEX
graphics renderer and reports live KNC compute time, 8-core F16C ACES tonemap time, and hardware
PMU vector lane utilization.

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

### Starting the card worker

With card 0 already booted and reachable as `ssh phi`, run
`bash scripts/start-card-worker.sh` before launching the game. The card's root filesystem is in
RAM, so this copies `out/card/mc/phi-vpu-worker-mc` to the card after a reboot, reserves 768 huge
pages if needed, and starts it. It reports success if the Minecraft worker is already running and
refuses to replace a running general-purpose `phi-vpu-worker`; stop that worker first if you want to
switch. The worker log is `/opt/phi/vpu/worker-mc.log` on the card. This script does not arrange
automatic startup. With `fallback=off`, world generation waits if the worker is absent.

On 2026-11-28 the restored worker was tested on card 0 with the installed 0.6.1 jar:
`out/harness/gate6.sh card` passed with 26,132,480 density floats compared and zero different;
`out/harness/gate5.sh card` passed with 37,447,768 Perlin floats compared and zero different.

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
| `src/card/` | all 25 pure 512-bit MVEX card kernels (`mcperlin`, `dp/*`, `worldstore`, `pipeline`, `gameplay`, `sim_*`, `gfx_mvex`, `mvex_fp16.S`), worker dispatch, and `build-worker.sh` |
| `src/host/` | host worker client (`pvc`, `pvc_api`), 8-physical-core pure-VEX F16C streamer (`f16_stream`), and software worker |
| `mod/` | the Fabric mod (`phioffload 0.12.0`): `card/` (FFM `Pvc` on `Arena.global()`), `dp/` (`DPW_J_DENSITY_F16=3`), `gfx/` (`MvexRenderer`), `offload/`, `mixin/`, `trace/`, `limits/` |
| `patches/` | wrapper worker diffs against `e56d8a5` (`wrapper-kind48.patch`, `wrapper-kinds-48-49.patch`, and `wrapper-mvex-dual-0120.patch` for `K48..K55` + dual `-W/-B/-M/-D`) |
| `scripts/` | `start-card-worker.sh` deploying both zero-overlap `118+1` workers (`phi-vpu-worker-mc` & `phi-vpu-worker-gfx`) to Card 0 |
| `out/harness/`, `out/jargate/`, `out/recgate/` | sources of the hardware and software verification gates (Phases 0..4, F16C PCIe, Dual GFX) |
| `out/tools/` | `mvex_audit.c` (25-unit x87/fp64/host ISA auditor) and helper C tools |
| `out/retired/` | earlier versions of rewritten mod sources, kept for reference |
| `out/llvm/` | the compiler patch described above |
| `docs/` | `mvex-dual-architecture.md` (0.12.0 architecture), diagram generators, and early 2026-11-14 notes (`plan.md`, `perlin-volume.md`, `INDEX.md`) |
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
- In 0.12.0, the density program (`K_MC_DP`), full-chunk pipeline (`K_MC_PIPELINE`), gameplay
  simulation (`K_MC_GAMEPLAY`), 8-core F16C streaming, and pure 512-bit MVEX graphics renderer
  (`K_MC_GFX`) are all implemented and hardware-gated on Card 0 (`logs/gate/20261203-*`,
  `logs/gate/20261204-*`). Live interactive in-window rendering inside Minecraft 26.3 with
  `/phi gfx on` beside Sodium/Iris has not yet been visually tested (headless client hook compile,
  mixin audit, and Partition 1 F16 HDR -> 8-core ACES RGBA8 output are verified on real hardware).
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
| 0.6.1 | `K_MC_DP` (kind 49) whole flattened `finalDensity` program on the card |
| 0.7.0 | Phase 0-1: pure 512-bit MVEX FP32/FP16 intrinsics, 4-slot async ring, GDDR5 resident store, live KNC hardware PMU |
| 0.8.0 | Phase 2: pure-MVEX FP32 density program (`2.70x` speedup over 0.6.1), zero x87/FP64 |
| 0.9.0 | Phase 3: full-chunk card-resident pipeline (`K_MC_PIPELINE = 51`: density + blocks + carvers + surface + features) |
| 0.10.0 | Phase 4: full gameplay simulation (`K_MC_GAMEPLAY = 52`: entities, fluids, mob AI, pathfinding, economy) |
| 0.11.0 | 8-physical-core pure-VEX F16C host streamer (`cpu0..7`), thin `256 MiB` GDDR5 ring, live `DPW_J_DENSITY_F16 = 3` (`2.00x` cut), dual `118+1` Card 0 workers |
| 0.12.0 | Pure 512-bit MVEX F16-via-F32 graphics renderer (`K_MC_GFX = 55`), `MvexRenderer` + `GameRendererMvex` (`/phi gfx on|off|stats`), 8-core ACES HDR tonemap (`0.36..0.42 ms` HD), `Pvc` `Arena.global()` close-safety fix |

## Licence

MIT, see `LICENSE-MIT`. `mod/gradlew` and `mod/gradle/wrapper/` are the Gradle wrapper as shipped by
the Fabric example mod.
