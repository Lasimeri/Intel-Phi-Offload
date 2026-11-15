M|DESKTOP host: Minecraft 26.3 client + integrated server, shared through Essential
T|~/.minecraft/mods/phioffload-0.3.0.jar (53,548 B): installed, NOT yet run in a world
L|doFill HEAD ─▶ Offload.beginChunk: one request for the chunk's learned fill list
L|PerlinNoise.addToVolume HEAD ─▶ Offload.serve: card floats, or the game's own code
L|mode from config/phioffload.properties: check (default), on, off
L|PerlinRequest: wrap, floor, fractions, smoothstep per axis, in double, on the host
E|
T|card/Pvc.java ─▶ libpvc.so inside the jar (Java 25 foreign function API, no JNI)
L|one lock a process; data only in window [1, 32) MiB; kind 48 = K_MC_PERLIN
E|
T|Intel-Phi-LLVM clang 23.1.1, rebuilt 18:53 and installed (old binary kept beside)
L|generic float32 fadd fsub fmul fma ─▶ vaddps vsubps vmulps vfmadd213ps, 0 x87
E|
m|
F|        │  PCIe 5.0 GT/s x8: request block in, padded float columns out
F|        ▼
M|XEON PHI 7120A: /opt/phi/vpu/phi-vpu-worker-mc da9dbbb922bb, beside the original
T|pids 6065 + 6066, matrix service: 120 pool threads, 768 huge pages
L|.Lreq_mc: vpu_pull ─▶ mc_check ─▶ vpu_pool_map(mc_slice) ─▶ vpu_push
L|mc_perlin_fill: 16 y points a register, 12 gathers, float32 mul add sub, 0 x87
L|against the game: 318,740 of 318,740 points bit exact; 68.46 ns a point a thread
E|
T|audit: 21,266 instructions, 0 illegal, 0 suspect, 8,621 KNC vector
L|open: the slot check phi-vpu-fexec returns zeros on both binaries, cause unknown
E|
m|
