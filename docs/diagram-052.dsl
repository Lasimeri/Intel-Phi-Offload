D host: Minecraft 26.3 JVM, Fabric Loader 0.20.1, phioffload 0.5.2 (Ryzen 7 5800X)
L Worker-Main threads: biome task ─▶ terrain task (noise chunk, fill, surface, carvers)
L   Offload: a lattice per noise family, learned per generator and stage; a fill inside its
L   family's lattice is served from the card's floats (125,917,946 compared, 0 different)
L   asked ahead: at the end of biomes, when terrain is queued ─▶ back of the queue
L   asked now: stage start, a fill no lattice covers, a column query ─▶ front of the queue
L thread phioffload-card (CardLink): all waiting tickets ─▶ ONE request (5.06 measured)
L   fallback=off: a late or unreachable card is asked again every second, stages wait
E
C stage 0.069 ms; round trip 1.422 ms; copy out 0.180 ms
S window /dev/shm/phi-hostmem, matrix data [1, 32) MiB, shared with the card
L lock word at 15360 = owner pid, held from staging to copy-out; request at 64, reply at 256
L PHMC block: head │ records (pieces of <= 2048 floats, largest first) │ tables │ floats out
E
C 300.7 records and 385,835 floats a request
D Xeon Phi 7120A, card 0: /opt/phi/vpu/phi-vpu-worker-mc, matrix service, kind 48
L pull 0.221 ms ─▶ record i on pool thread i mod 120: compute 0.475 ms ─▶ push 0.658 ms
L 120 pool threads, 512-bit kernel of src/card/mcperlin.c: float32, 16 lanes, no x87
L not on the card: density program, aquifers, surface rules, carvers, features, light, ticks
E
