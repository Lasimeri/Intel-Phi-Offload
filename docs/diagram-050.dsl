D desktop: Minecraft 26.3 JVM, Fabric Loader 0.20.1, phioffload 0.5.1 (Ryzen 7 5800X)
L Worker-Main threads (15): biome task ─▶ terrain task (noise chunk, fill, surface, carvers)
L   Offload: a lattice per noise family, learned per generator and stage; a fill inside its
L   family's lattice is served from the card's floats (125,504,994 compared, 0 different)
L   asked ahead: at the end of biomes, when terrain is queued ─▶ back of the queue
L   asked now: stage start, a fill no lattice covers, a column query ─▶ front of the queue
L thread phioffload-card (CardLink): all waiting tickets ─▶ ONE request (5.49 measured)
L   card late or unreachable: the request is repeated every second, stages wait, no host code
E
C stage 0.078 ms; round trip 1.378 ms; copy out 0.187 ms
S window /dev/shm/phi-hostmem, matrix data [1, 32) MiB, shared with the card
L lock word at 15360 = owner pid, held from staging to copy-out; request at 64, reply at 256
L PHMC block: head │ records (pieces of <= 2048 floats, largest first) │ tables │ floats out
E
C 288.4 records and 365,497 floats a request
D Xeon Phi 7120A, card 0: /opt/phi/vpu/phi-vpu-worker-mc, matrix service, kind 48
L pull 0.253 ms ─▶ record i on pool thread i mod 120: compute 0.434 ms ─▶ push 0.615 ms
L 120 threads, 512-bit kernel of src/card/mcperlin.c: 12 gathers and float32 lerps, 16 lanes
L not on the card: density program, surface, carvers, features, light, every chunk tick
E
