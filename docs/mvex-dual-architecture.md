# Intel-Phi-Offload 0.12.0: Pure 512-Bit MVEX Architecture, 8-Core F16C Streaming, and Dual 118+1 MC + MVEX GFX Renderer

Measured on real silicon (2026-12-03 through 2026-12-04): AMD Ryzen 7 5800X host (8 physical cores `cpu0..7`, 8 SMT siblings `cpu8..15`) paired with one Intel Xeon Phi 7120A coprocessor (Knights Corner, Card 0, 61 physical cores, 244 hardware threads, `SwapTotal: 0 kB`).

## 1. System Topology and Zero-Overlap Partitioning

Card 0 is split into two byte-identical (`476,784 B`), strictly isolated VPU worker processes launched by `scripts/start-card-worker.sh` (`OVERLAP_CPUS=0`):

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

### Hardware Pinning & Memory Map

| Partition | Binary on Card 0 | Orchestrator | Worker Pool | Control Page | Shared Window Data | 4x60 MiB Async Ring |
| --- | --- | --- | --- | --- | --- | --- |
| Partition 0 (MC Offload) | `/opt/phi/vpu/phi-vpu-worker-mc` | Core 60, CPU `0` | `118` threads, Cores `0..29` (CPUs `1..120`) | `-W 0` (`[0..16 KiB)`) | `[1..512) MiB` | `[128..368) MiB` |
| Partition 1 (MVEX GFX) | `/opt/phi/vpu/phi-vpu-worker-gfx` | Core 60, CPU `241` | `118` threads, Cores `30..59` (CPUs `121..240`) | `-W 16384` (`[16..32 KiB)`) | `[512..1024) MiB` | `[640..880) MiB` |
| Card 0 OS Spare | MPSS kernel & SSH | Core 60, CPUs `242, 243` | None | None | None | None |

Flags added to `wrapper/card/vpu/worker.S` (exported in `patches/wrapper-mvex-dual-0120.patch`):
- `-W <ctrl_off>`: maps `CTRL_BYTES + ctrl_off` at `pgoff=0` and advances the worker's control base pointer by `ctrl_off` bytes (zero overlap between Partition 0 at `0` and Partition 1 at `16384`).
- `-B <core_base>` and `-M <core_count>`: pins worker pool threads across `[core_base, core_base + core_count)`.
- `-D <disp_cpu>`: pins the single orchestrator/dispatcher thread to an explicit logical CPU (`0` for MC, `241` for GFX).
- `-d 1` (MC) / `-d 0` (GFX): only Partition 0 drives the hardware DMA channel (`DCHERR 0`); Partition 1 uses coherent PCIe BAR transfers across its disjoint `[512..1024) MiB` window.

## 2. Host 8-Physical-Core Pure-VEX F16C Streamer (`src/host/f16_stream.{h,c}`)

Compiled into `out/host/libpvc.so` (`34,992 B`, bundled in `phioffload-0.12.0.jar`) with `-mavx2 -mfma -mf16c -msse3 -O3`:
- **Physical-Core Discovery:** parses `/sys/devices/system/cpu/cpu*/topology/thread_siblings_list` at pool creation, pinning 8 persistent lock-free worker pthreads 1:1 onto distinct physical cores (`cpu0..7` on Ryzen 7 5800X), leaving all 8 SMT siblings (`cpu8..15`) completely uncontested for Linux, JVM, Minecraft tick threads, and display composition.
- **Pure VEX ISA Audit (`logs/gate/20261204-062600-gfx-v2-host-isa-audit.txt`):** `vex_total=742`, `vcvtps2ph=34`, `vcvtph2ps=57`, `vfma=60`, `vmovnt=19`, VEX-SSE3 (`vlddqu=45`, `vhaddps=6`), **`legacy_sse=0`**.
- **Lock-Free 4-Image Out-of-Order Async Ring:** atomic CAS state machine (`FREE -> PACKING -> READY -> IN_FLIGHT -> UNPACKING -> FREE`) sustains out-of-order PCIe DMA overlap without lock-step barriers or async collisions (`5,347,747 ent/s` across 32 OOO images, `bad=0`, `33.8 MiB` PCIe saved `2.00x`).
- **8-Core ACES Filmic HDR Unpack (`f16s_hdr_f16_to_rgba8_parallel`):** converts 3-plane KNC linear HDR FP16 (`R, G, B`) directly into packed RGBA8888 (`NativeImage.getPointer()`) using `vcvtph2ps`, `vfmadd213ps` ACES tonemapping, and `vmovntdq` non-temporal stores in **`0.36..0.42 ms`** for `1280x720` HD (`921,600` pixels).
- **JVM Lifetime Invariant (`Pvc.java`):** `SymbolLookup.libraryLookup(library, Arena.global())` anchors `libpvc.so` to `Arena.global()` so closing individual `Pvc` instances never `dlclose()`s the shared library underneath the 8 persistent `sharedF16Pool` worker pthreads.

## 3. Card 0 Pure 512-Bit MVEX Kernel Suite & Thin `256 MiB` GDDR5 Working Set

Every card compilation unit is compiled strictly with `phiclang` (`-march=knc -mno-x87`) and gated by both `out/tools/mvex_audit` (25 units: `x87=0`, `fp64=0`, `host=0`) and `phi-isa-audit` (`0` illegal, `0` suspect; log `logs/gate/20261204-063200-gfx-final-card-isa-audit.txt`).

| Request Kind | Symbol | Source | Function |
| --- | --- | --- | --- |
| `48` | `K_MC_PERLIN` | `src/card/mcperlin.c`, `mcgather.S` | 16-lane FP32 Perlin and SmearedPerlin volume fills (bit-exact) |
| `49` | `K_MC_DP` | `src/card/dpworker.c`, `src/card/dp/*.c` | Flattened `finalDensity` program (`DPW_J_DENSITY_F16 = 3` default live `2.00x` FP16 D2H cut: `393,216 B -> 196,608 B`) |
| `50` | `K_MC_WORLD` | `src/card/worldstore.c` | Thin `256 MiB` GDDR5 ring (`WS_DEFAULT_THIN_CACHE_MB = 256`, `48x` smaller than `12 GiB`) + resident program cache |
| `51` | `K_MC_PIPELINE` | `src/card/pipeline.c`, `dp/{carve,surface,dp_features}.c` | Full-chunk card-resident pipeline: density + blocks + carvers + surface rules + features |
| `52` | `K_MC_GAMEPLAY` | `src/card/gameplay.c`, `sim_{entity,fluid,mob,path,econ,f16stream}.c` | Entity physics, fluids, mob AI, pathfinding, economy, and `GP_OP_F16_STREAM = 8` CV_F16 streaming |
| `55` | `K_MC_GFX` | `src/card/gfx_mvex.c`, `mvex_fp16.S` | Pure 512-bit MVEX F16-via-F32 graphics renderer (`1,146` MVEX ops, `32` `CV_F16` ops, `76` `k`-mask ops, `0` x87, `0` FP64) |

### Pure 512-Bit MVEX Graphics Renderer (`K_MC_GFX = 55`)

Five MVEX hardware ops inside `src/card/gfx_mvex.c`:
1. `GFX_OP_XFORM_CULL = 1`: FP16 SoA vertex upcast (`CV_F16`), ZMM 4x4 MVP transform, perspective divide, backface cull, FP16 downcast (`max_px_err = 0.000`).
2. `GFX_OP_RASTER_MESH = 2`: 16-wide ZMM tiled screen-space edge-function triangle rasterizer + early-Z (`1280x720`, `2,048` tris at **`194.9 FPS`** compute / `122.8 FPS` e2e, `14.03/16` lanes).
3. `GFX_OP_VOXEL_DDA = 3`: 16-ray ZMM Amanatides-Woo voxel DDA with directional sun shading, sky gradient, sun disc, distance fog, and FP16 HDR 3-plane output (`1280x720`, `128x64x128` world at **`65.2 FPS`** compute / **`15.34 ms`**).
4. `GFX_OP_QUAD_PIPELINE = 4`: FP16 SoA Minecraft block quads -> ZMM MVP transform & frustum/backface cull -> 16x16 L1-tiled raster + `vpgatherdd` block-atlas sampling + Lambert sun/AO lighting -> FP16 HDR 3-plane output (`1280x720`, `1,024` quads at **`146.4 FPS`** compute / **`6.83 ms`**, **`78.4 FPS`** e2e PCIe, **`14.06/16`** lanes).
5. `GFX_OP_WORLD_VOXEL_F16 = 5`: hierarchical `4x4x4` macro-grid DDA. Empirical A/B measurement on Card 0 (`logs/gate/20261204-063300-gfx-final-card0.txt`) proved double-gather macro DDA (`18.36 ms`, `54.5 FPS`) is `0.84x` slower than single-level DDA (`15.34 ms`, `65.2 FPS`) on KNC gather latency, so `MvexRenderer.java` defaults to single-level `GFX_OP_VOXEL_DDA`.

### Minecraft 26.3 Client Hook (`MvexRenderer.java` + `GameRendererMvex.java`)

- Client-only mixin `GameRendererMvex` intercepts `GameRenderer.renderLevel()` at `HEAD`.
- Disabled by default (`gfx=off` in `config/phioffload.properties`); toggled live in-game via `/phi gfx on`, `/phi gfx off`, `/phi gfx stats`.
- Streams a `96x64x96` `ClientLevel` voxel volume around `GameRenderer.mainCamera()` + camera basis to Partition 1 (`K_MC_GFX = 55`), unpacks 3-plane FP16 HDR straight into `NativeImage.getPointer()` via `Pvc.hdrF16ToRgba8(...)` on `cpu0..7`, and uploads via a single `RenderSystem.getDevice().createCommandEncoder().writeToTexture(target.getColorTexture(), fbImage, 0, 0, w, h)` call with zero 3D GPU shader passes.

## 4. Hardware Verification Ledger

| Gate / Benchmark | Measured Ground Truth (Card 0 + Ryzen 7 5800X) | Raw Log |
| --- | --- | --- |
| Phase 0 MVEX FP32/FP16 Foundation | `vexp223ps` / `vlog2ps` / `vrcp23ps` / `vrsqrt23ps` / `CV_F16` bit-verified, `x87=0` | `logs/gate/20261203-163030-phase0-card0-steady.txt` |
| Phase 1 4-Slot Ring + Resident Store + PMU | `0` errors, live hardware `VPU_INSTRUCTIONS_EXECUTED` / `VPU_ELEMENTS_ACTIVE` | `logs/gate/20261203-164700-phase1-card0.txt` |
| Phase 2 Pure-MVEX Density Program (`K_MC_DP`) | `2.70x` speedup over 0.6.1 scalar-FP64 baseline, `0` diffs across full chunks | `logs/gate/20261203-172330-phase2-live-card0-gate.txt` |
| Phase 3 Full-Chunk Pipeline (`K_MC_PIPELINE`) | Density + blocks + carvers + surface + features card-resident, `x87=0 fp64=0` | `logs/gate/20261203-174800-phase3-pipeline-card0.txt` |
| Phase 4 Full Gameplay Simulation (`K_MC_GAMEPLAY`) | Entity, fluid, mob, pathfinding, economy kernels on Card 0, `errs=0` | `logs/gate/20261204-053100-phase4-card0.txt` |
| Host 8-Core Pure-VEX F16C Live PCIe Gate | `8C` `cpu0..7` pack `27.2 GB/s`, `32` OOO images (`5.35M ent/s`), `2.00x` PCIe saved, `errs=0` | `logs/gate/20261204-055600-f16stream-live-pcie.txt` |
| Dual-Partition Concurrent MC \|\| GFX Gate | MC `132.90 Melem/s` concurrent with GFX `14.50M` shaded HD px (`194.9 FPS` raster), `errs=0` | `logs/gate/20261204-061000-dual-mc-gfx-card0.txt` |
| GFX V2 Final HD F16 HDR + 8C ACES Gate | Quads `146.4 FPS` (`6.83 ms`, `14.06/16` lanes), Voxel DDA `65.2 FPS` (`15.34 ms`), ACES `0.36..0.42 ms`, `errs=0` | `logs/gate/20261204-063300-gfx-final-card0.txt` |
| 25-Unit Global Card ISA + Host VEX Audit | Card: `x87=0 fp64=0 host=0`, `0` illegal, `0` suspect; Host: `vex=742`, `legacy_sse=0` | `logs/gate/20261204-063200-gfx-final-card-isa-audit.txt`, `logs/gate/20261204-062600-gfx-v2-host-isa-audit.txt` |
| `phioffload-0.12.0.jar` Mixin + Live Dual Smoke | `PHIOFFLOAD AUDIT PASS` + live `Smoke0120` (`K_POLY30` + `unpackF16` + `K_MC_GFX=55` + `hdrF16ToRgba8` + close/reopen `0` SIGSEGV) | `logs/gate/20261204-063400-jar0120-audit.txt`, `logs/gate/20261204-063500-jar0120-live-smoke.txt` |
