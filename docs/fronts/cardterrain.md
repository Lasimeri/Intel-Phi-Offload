# Front cardterrain: the terrain job of request kind 49

Owner: worker `cardterrain` (wave 3). All numbers below were measured on the host on 2026-11-15 (07:08 to 07:20) unless a line says otherwise. Nothing was run on the card
(rule 3); the worker was built, audited and not copied anywhere.

## 1. Design

### 1.1 The job record (`src/card/dpworker.h`)

`struct dpw_job` keeps its 64 bytes and the offsets of every field a density job uses. The 36 bytes `pad[9]` became an anonymous union of `pad[9]` and a struct, so a
density job (kind 1, `pad` zero) is byte for byte what it was. A terrain job (kind 2, `DPW_J_TERRAIN`):

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `kind` | 2 |
| 4, 8 | `prog_off`, `prog_len` | the folded finalDensity program (several jobs may share one) |
| 12 | `vol_off` | `struct dp_vol` of the chunk: sx 16, sy height, sz 16, steps 1, origin = the aquifer params' x0, y0, z0 |
| 16 | `nhost` | 0 |
| 20, 24 | `out_off`, `out_len` | in the output: a multiple of 64 past the status words; `out_len >= dp_blocks_out_bytes(height / 16)` (302,912 at height 384) |
| 28 | `terr_off` | the terrain params block inside the request block, multiple of 64 (`pad[0]`) |
| 32 | `terr_len` | its bytes, multiple of 64, equal to the block's own `size` field (`pad[1]`) |
| 36 | `height` | blocks, equal to `vol.sy` and to the params' height (`pad[2]`) |
| 40..63 | `rsv[6]` | zero |

Added to the header: `DPW_J_TERRAIN`, `DPW_E_TERRAIN_BASE (-16)`, `DPW_ST_UNRESOLVED (-18)`, `dpw_terrain_scratch(height)` (= 256 * height + 40,960, asserted equal to
`dp_terrain_scratch_bytes` in `dpworker.c`), `dpw_terrain_job_scratch(arena, height)`. `struct dpw_head`, `dpw_check`, `dpw_slice` keep their layout and signatures.

### 1.2 What `dpw_check` proves for a terrain job (all before any thread runs)

1. The request block's base is 64-byte aligned (the kernels refuse an unaligned params block; a request, not a chunk, is refused).
2. `height` in 16..1024 and a multiple of 16; `rsv` zero; `terr_off`, `terr_len` multiples of 64, `terr_len >= 64`, `terr_off + terr_len <= total`.
3. The volume is 16 x height x 16 with steps 1 (and passes the shared volume checks: sizes, `n`, `npad`).
4. `dp_terrain_check(base + terr_off, terr_len) == 0` (the block's own magic, size, offsets, both kernels' checks and the cross conditions); a block shared by consecutive jobs is proven once.
5. What that check cannot know: the params' `height` equals the job's, and the volume's origin equals the aquifer's (x0, y0, z0): the density is the params' chunk.
6. `out_len >= dp_blocks_out_bytes(height / 16)`, `out_off` a multiple of 64 and not below the status words, `out_off + out_len <= out_bytes`.
7. The program passes `dp_program_check_kernels`, `nhost == 0`.
8. Scratch: `dpw_terrain_job_scratch(arena, height) <= slice_scratch`, where the slice's scratch is `[density arena][density floats, 4 * npad = 4 * 256 * height bytes][dp_terrain_scratch_bytes(height)]`, every part a multiple of 64
   (arena by `dp_density_arena_bytes`, 2,364,224 for the overworld program; density floats 393,216; terrain part 139,264 at height 384).

`dpw_slice` for a terrain job: `dp_density` into the slice's scratch with arena length = arena bytes; zero the job's output block; `dp_terrain_chunk(params, density, scratch, out)`.
The block is read, never written (`dp_aquifer_prepare` ran on the host).

### 1.3 The output block is zeroed by the job (a finding)

`dp_blocks_chunk` writes only the bytes its counts name (unused palette slots, the unused tail of each post-processing list). Measured: the same 62 chunks replayed with the output buffer
filled with 0xa5 differ from the expected block (made on a zeroed buffer) in 10,976,094 of 12,442,240 bytes (log `logs/gate/20261115-071041-cardterrain-replay-host.txt`, kept as the evidence; the density
floats were all equal to the game's in that run). The blocks gate had always used zeroed buffers. Decision: `dpw_slice` zeroes the job's `out_len` bytes first (an 8-byte store loop, no libc call, 0 x87), so the returned block
is a function of the inputs alone and a byte compare is meaningful. After that change both fills (0xa5, 0x00) give 0 different (log `20261115-071115-...`). The mod's `BulkSections.install` reads by count, so it never depended on the tail.

### 1.4 The status word of a job

| Value | Meaning |
| --- | --- |
| 0 | the output block is valid |
| -1 .. -6 | `DP_E_*` of `dp_density` (-1 check, -2 volume, -3 arena, -4 kernel, -5 host, -6 argument) |
| -18 (`DPW_ST_UNRESOLVED`) | terrain kernel returned -2: a table entry was out of range, the block is wrong, the host runs the game's own doFill |
| -19, -20, -21 | terrain kernel -3 (pointer null or unaligned), -4, -5 (blocks codes; cannot happen with four classes) |

The terrain kernel's own codes (-2 .. -5) are NOT stored raw: `DP_E_VOL` is also -2, so a raw -2 would be ambiguous. The stored value is `DPW_E_TERRAIN_BASE + rc` = -16 + rc. Any non-zero status means: the block is not usable, run doFill.
A refused request is the reply's status, as for density jobs.

### 1.5 Sizes of a request of 64 chunks (one params block a job, one shared program, one shared volume per distinct chunk)

| Preset (height) | block in (bytes) | output out (bytes) | params block each | output block each | slice scratch |
| --- | --- | --- | --- | --- | --- |
| overworld (384) | 33,493,824 | 19,386,624 | 519,168 | 302,912 | 2,896,704 |
| nether (128) | 122,816 | 6,508,800 | 1,088 | 101,696 | 468,672 |
| caves (192) | 139,200 | 9,728,256 | 1,344 | 152,000 | 682,496 |
| floating_islands (256) | 155,584 | 12,947,712 | 1,600 | 202,304 | 895,296 |

Overworld: 64 + 4,096 (jobs) + 261,632 (program) + 20 * 64 (volumes of the dump) + 64 * 519,168 (params) = 33,493,824; out = 256 + 64 * 302,912. Both fit the 2 GiB window beside each other. For comparison, the
density job returned 47 MB of floats for 120 chunks (393,216 B each); the terrain job returns 302,912 B a chunk but ships 519,168 B of params in (76 % of it the 393,216-byte barrier table: the
one thing the density-program front could produce on the card, aquifer.md section 7). So per chunk the link carries 519,168 + 302,912 = 822,080 B against 393,216 B back for a density job: the terrain job moves the
host's aquifer and block storage onto the card at the price of 2.1 times the bytes on the link. Not measured on the card.

## 2. Files

| File | Change and reason |
| --- | --- |
| `src/card/dpworker.h` | terrain job fields (union over `pad`), constants, scratch helpers; density layout unchanged |
| `src/card/dpworker.c` | `dpw_check` and `dpw_slice` handle kind 2; shared `vol_ok`; `zero_block`; integer code only, no global written, 0 x87 |
| `src/card/build-worker.sh` | `dp/aquifer dp/blocks dp/terrain` added to the kind 49 object list (not `aquifer_host.c`); x87 refusal kept |
| `src/host/terrjobs.c` | the protocol client with `--local` |
| `out/harness/cardterrain/DumpTerrain.java`, `dump.sh` | the dump |
| `out/harness/cardterrain/replay_terrain.c`, `proof.sh`, `build-card.sh`, `build-terrjobs.sh` | replay, its proofs, the card objects and link line, the terrjobs build |
| `out/harness/cardterrain/terrain-cases.bin` | the dump (generated) |

No edit to `terrain.*`, `aquifer*`, `blocks.*` or the mod's Java: the terrain gate was not rerun because nothing it covers changed.

## 3. The dump (`bash out/harness/cardterrain/dump.sh`, log `logs/gate/20261115-070941-cardterrain-dump.txt`)

`out/harness/cardterrain/terrain-cases.bin`, 39,418,432 bytes (limit 64 MB), sha256 c13854e78e998fcfb3ed9060cfc5c4d712456ae2c05fc11cd7b66c0d3ce21279. Seed 20261115 for every preset.
Format: the comment of `DumpTerrain.java`. Per chunk: volume, params block after `dp_aquifer_prepare`, expected block (`dp_terrain_chunk` on the game's floats, zeroed buffer), the game's floats.

| Preset | height | program | chunks | oceans / mountains / cave-rich | stage against the game's own doFill (positions compared / different) |
| --- | --- | --- | --- | --- | --- |
| overworld | 384 | 261,632 B, 237 nodes | 20 | 3 / 2 / 6 | 1,966,080 / 0 |
| nether | 128 | 48,128 B, 17 nodes | 14 | 0 / 0 / 11 | 458,752 / 0 |
| caves | 192 | 48,128 B, 17 nodes | 14 | 0 / 0 / 11 | 688,128 / 0 |
| floating_islands | 256 | 48,128 B, 17 nodes | 14 | 0 / 12 / 12 | 917,504 / 0 |

62 chunks, 4,030,464 positions, 0 different (also counters, palettes, bit widths, packed longs, heightmaps, post-processing lists; marked positions game 209 = stage 209 for the overworld). Chunks: (0,0), (3,-7), (-1,-1),
(-411,262), (1875000,-1875000), (-60000,-60000), then chunks that add an ocean, a mountain or a cave-rich chunk, then the gate's list. Only 2 overworld mountains (the search is bounded at about 650 candidates; the
terrain gate needed up to 2,500). End is not dumped (its finalDensity has a host node).

## 4. Host proofs

| Proof | Command | Result | Log |
| --- | --- | --- | --- |
| replay, one thread, `dpw_check` + `dpw_slice` per chunk | `bash out/harness/cardterrain/proof.sh` (clang `-O2 -Wall -Wextra -Werror -ffp-contract=off`, 0 diagnostics) | 62 chunks, 12,442,240 output bytes compared, 0 different, 0 statuses other than 0, 0 refused, density equal to the game's in every chunk; output filled 0xa5 and 0x00: both PASS | `logs/gate/20261115-071115-cardterrain-replay-host.txt` |
| controls | same | one flipped bit of one expected byte: 1 different byte (want 1); flipped params magic refused by `dpw_check` (1); wrong job height refused (1) | same |
| float-free main | same (assembly only, vector compiler, `replay_terrain.c` alone) | 0 x87, 0 scalar SSE float, 0 vector instructions; only call `exit` | `logs/gate/20261115-071117-cardterrain-replay-main-float-free.txt` |
| terrjobs `--local` | `out/host/terrjobs --local out/harness/cardterrain/terrain-cases.bin PRESET 64 4 3` | all 4 presets PASS: overworld 19,386,368 block bytes compared, 0 wrong, 0 bad status, control 1; refusal controls yes | `logs/gate/20261115-071224-cardterrain-terrjobs-local.txt` |
| worker build | `bash src/card/build-worker.sh` | see section 6 | `logs/gate/20261115-071121-cardterrain-build-worker-final.txt` |
| card objects | `bash out/harness/cardterrain/build-card.sh` | 11 objects, 0 diagnostics, 0 x87 | `logs/gate/` `*-cardterrain-build-card.txt` |

The first replay run (log `20261115-071041-...`, before section 1.3) FAILED with the 0xa5 fill: it is the reason for the zeroing, not evidence of the final state.

## 5. Host measurement (labelled: this host, Ryzen 7 5800X, clang -O2 generic x86-64, NOT the card)

`terrjobs --local ... overworld 64 1 3`, direct calls, one thread, 20 chunks x 3 repeats (60 samples), milliseconds a chunk: density program median 5.977 (min 5.873, max 11.466); terrain kernels (aquifer + blocks) median
1.488 (min 1.013, max 3.414); sum of medians 7.465. Whole job through `dpw_slice` on one thread: 499.5 to 516.6 ms for 64 jobs = 7.8 to 8.1 ms a job (includes the 302,912-byte zeroing). Four threads: 133.7 to 138.6 ms for 64 jobs = 462 to 479 chunks a second.
Log `logs/gate/20261115-071224-cardterrain-terrjobs-local.txt`. The density program is 80 % of a job's time on the host.

## 6. Worker build (final)

`bash src/card/build-worker.sh`, log `logs/gate/20261115-071121-cardterrain-build-worker-final.txt`: mcperlin 0 x87; mcworker 0; flatten 0 (0 vector); link 0 (0); arith 0 (1,081 vector instructions); interp 0 (439);
noise 0 (1,301); spline 0 (252); aquifer 0 (683); blocks 0 (251); terrain 0 (0); dpworker 0 (0). Size 376,016 bytes (350,792 before), md5 8e833fd62a4ed8212357512a61e3596b (24f3092b... before). Audit
`phi-isa-audit out/card/mc/phi-vpu-worker-mc | tail -n 3`: 38,390 instructions, `result: 0 illegal, 0 suspect, 12628 KNC vector`. Not copied anywhere. (The build script prints the path cut at the first space, a trait of its `awk '{print $5, $9}'`.)

## 7. The commands the coordinator runs on the card

```
cd "/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
bash src/card/build-worker.sh                                        # already built: md5 8e833fd62a4ed8212357512a61e3596b; deploy it the way the kind 49 deploy did
bash out/harness/cardterrain/build-card.sh                           # compiles the objects, prints the link line:
bash -c '. "/media/1TB-NVMe/Xeon-Phi/Intel Phi 7120A/toolchain/env.sh" && knc-cc -O2 -std=gnu11 -Wall -Wextra -Werror -static -I src/card/dp -I src/card -o out/harness/cardterrain/replay_terrain_card out/harness/cardterrain/replay_terrain.c out/harness/cardterrain/obj/dpworker.o out/harness/cardterrain/obj/flatten.o out/harness/cardterrain/obj/link.o out/harness/cardterrain/obj/arith.o out/harness/cardterrain/obj/interp.o out/harness/cardterrain/obj/noise.o out/harness/cardterrain/obj/spline.o out/harness/cardterrain/obj/aquifer.o out/harness/cardterrain/obj/blocks.o out/harness/cardterrain/obj/terrain.o out/harness/cardterrain/obj/mcperlin.o out/harness/cardterrain/obj/mcgather.o'
# copy replay_terrain_card (the knc-cc result) and terrain-cases.bin (39.4 MB) to the card, run:  ./replay_terrain_card terrain-cases.bin   (expect: replay_terrain: PASS, control lines 1, 1, 1)
bash out/harness/cardterrain/build-terrjobs.sh                       # out/host/terrjobs
out/host/terrjobs out/harness/cardterrain/terrain-cases.bin overworld 64 120 3     # then nether, caves, floating_islands, with the new worker running
```

`terrjobs` takes the window's lock itself; per round it prints the reply's compute, pull, push and total milliseconds and chunks a second.

## 8. Not done, expected versus happened

- Nothing ran on the card: the speed, the stack use of the aquifer and blocks kernels on a pool thread (blocks.c about 2 KB of spills; the pool's stack size was not read), `mc_gather16` with these index vectors, 64-byte
  alignment of the request block in the worker's reserve (the check refuses an unaligned base), whether 33.5 MB of request and 19.4 MB of output fit the worker's staging for kind 49 (the window is 2 GiB; the worker's own limits for a request were not read). Unverified.
- Expected the dump to hold 3 or more mountains in the overworld: it holds 2 (bounded search).
- The density-job-only worker behaviour is unchanged by construction; no density request was run against the new check (the replay and terrjobs run terrain jobs only). A mixed request of both kinds was not tested.
- The mod side (`modglue`) must write `terr_off`, `terr_len`, `height` and read the status as in 1.4; its params builder must finish `dp_aquifer_prepare` before the block is sent.

## 9. Diagram

```
╔══════════════════════════ HOST (coordinator) ═══════════════════════════╗
║ terrjobs CASES PRESET 64 120 3   (src/host/terrjobs.c)                  ║
║   request 33,493,824 B: head, 64 jobs, program 261,632 B once,          ║
║   volumes, 64 x terrain params 519,168 B (overworld)                    ║
╚════════════════╤════════════════════════════════════════════════════════╝
                 ▼ pvc, kind 49, /dev/shm/phi-hostmem (push 33.5 MB)       
╔═════════════════ CARD: 7120A worker, 120 pool threads ══════════════════╗
║ dpw_check (once): terrain params, volume = params chunk, scratch        ║
║ ┌─────────────── dpw_slice: job i on slice i mod n ─────────────────┐   ║
║ │ dp_density -> [arena][density floats 393,216 B] stay on the card  │   ║
║ │ zero out block, dp_terrain_chunk: aquifer -> class bytes -> blocks│   ║
║ └───────────────────────────────────────────────────────────────────┘   ║
╚════════════════╤════════════════════════════════════════════════════════╝
                 ▼ pull back: status 256 B + 64 x 302,912 B = 19,386,624 B 
╔═════════════════════ HOST: compares byte for byte ══════════════════════╗
║ status 0 | -1..-6 density | -18..-21 terrain (-18 unresolved: doFill)   ║
╚═════════════════════════════════════════════════════════════════════════╝
```
