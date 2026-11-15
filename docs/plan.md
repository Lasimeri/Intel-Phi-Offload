# Plan: Minecraft 26.3 (Fabric) offload to the card worker's 120-thread pool

> Working note written early on 2026-11-14, before the profile and the first offload. The state of the project is in the README.

Scope (ordered 2026-11-14): the chunk loader, the chunk generator and the update handler of
Minecraft 26.3 on Fabric Loader 0.20.1, run as operators of the Xeon Phi 7120A's VPU worker (its
matrix service: 120 pool threads, hardware threads 0 and 3 of cores 0 to 59), reached through the
AVX-512 wrapper's protocol (`card/vpu/vpu_proto.h`).

## Measured ground (2026-11-14, card 0, worker 26bb6811e274, 768 huge pages)

| Fact | Number | Log under logs/gate/ |
| --- | --- | --- |
| K_POLY30 from C, 16,777,216 float32, 120 slices | 0 wrong bits, 3 of 3 | 20261114-174047-stage1-poly120.txt |
| compute on the units (C gate) | 1.426 to 1.482 ms | same |
| pull + push of 64 MiB each way | 22.188 to 24.625 ms + 20.162 to 24.751 ms | same |
| warm request, 1,048,576 float32 | 2.952 to 4.886 ms total | same |
| K_POLY30 from Java 25 (FFM), both sizes | 0 wrong bits, 8 of 8 calls | 20261114-174422-stage3a-java-bridge.txt |
| doorbell round trip (ping) | median 9 us | 20261114-173752-stage0-after-restart2.txt |
| the preload (region) road | refused 4 of 4, step rc 1004 | same |
| worker rebuilt from wrapper/ | md5 identical to the card's | stage2-rebuild |

Consequence: an operator earns a request only when its bytes over the link are small beside its
work, or its state stays resident on the card. The link moves about 3 GB/s each way.

## How an operator joins the pool

A kind number (48 and up), one branch in `card/vpu/worker.S`'s dispatch, `reserve`, `vpu_pull`,
`vpu_pool_map(fn, arg, nslices)`, `vpu_push`, the reply. The slice function is a SysV function.

## Stages (each ends in a gate that runs on the card)

| Stage | Adds | Gate | State |
| --- | --- | --- | --- |
| 0 | the wrapper's region road, as is | seamless test | FAILED, road closed |
| 1 | host client `pvc` on the matrix service | K_POLY30 bit exact on 120 slices | PASSED |
| 2 | the mod's own copy of the wrapper tree | worker rebuilt byte-identical | PASSED |
| 3a | Java bridge (FFM) to `libpvc.so` | K_POLY30 bit exact from Java 25 | PASSED |
| 3b | the Fabric 26.3 mod, `/phi poly`, the card library inside the jar | the jar builds and reaches the card alone: PASSED; the command in game: open (needs a launch) | half |
| 4 | a profile of 26.3: where loading, generation and ticking spend their time | shares, three runs | |
| 5 | first operator kind (48): the Perlin volume fill as a building block (docs/perlin-volume.md) | bit exact against out/ref/perlin-ref-1.bin | |
| 6 | generator operators | chunks identical to vanilla | |
| 7 | loader operators | sections identical to vanilla | |
| 8 | update handler operators | identical world after N ticks | |

Not known yet: what share of 26.3's loader and update handler is vector work at all (stage 4
measures it); how the mod's hooks sit beside Lithium 0.26.3, which is installed.

## Verdict of 2026-11-14 on what a request must carry

The game's own `PerlinNoise.addToVolume` costs 7.5 to 19.5 ns a point and layer on one host thread
(11.2 to 23.8 us for a chunk's 1,225 cell corners); the card's request floor is 0.237 ms. One layer
of one chunk on the card is 10 to 21 times slower than the host. The card wins only when one
request carries a whole stack of layers, the whole density program of a volume, or many chunks.
So the generator operator is the density program for whole chunks, with the Perlin fill inside it.
The server is the integrated one of a client shared through Essential: world generation first,
chunk updates second, the loader last.
