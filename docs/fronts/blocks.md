# Front "blocks": block storage and heightmaps of a chunk

Decoded from the bytecode of the 26.3 jar (`javap -p -c -constants -cp "$HOME/.minecraft/versions/26.3/26.3.jar" <class>`),
the dumps are in `out/harness/blocks/ref/`. Every statement in sections 1 to 4 was then checked by the gate of
section 7 (2,508 chunks, 0 differences), so a decode error would have shown as a difference.

## 1. What the game does

### 1.1 doFill (NoiseBasedChunkGenerator.doFill)

- Heightmaps first: `chunk.getOrCreateHeightmapUnprimed(OCEAN_FLOOR_WG)` and `(WORLD_SURFACE_WG)`.
- Loops, outermost first: `z` 0..15 over `volume.sizeZ()`, `x` 0..15, then `y` from `sizeY - 1` DOWN to 0.
  `blockY(y) = minY + y`; the section is `chunk.getSection(chunk.getSectionIndex(blockY))`; the density is
  `buffer.get(indexUnchecked(x, y, z))`, index `y + (x + z * sizeX) * sizeY`.
- `state = aquifer.computeSubstance(blockX, blockY, blockZ, (double) density)`; null becomes `settings.defaultBlock()`.
  `debugPreliminarySurfaceLevel` only acts with `SharedConstants.DEBUG_AQUIFERS`.
- `if (state == AIR) continue;` : identity against the generator's `AIR` field (Blocks.AIR.defaultBlockState()).
  An air block is NEVER written: no setBlockState, no heightmap update, no post-processing mark. Cave air is not skipped.
- Otherwise: `section.setBlockState(x, SectionPos.sectionRelative(blockY), z, state, false)`;
  `oceanFloor.update(x, blockY, z, state)`; `worldSurface.update(x, blockY, z, state)` (x and z chunk-local,
  y absolute); then `if (aquifer.shouldScheduleFluidUpdate() && !state.getFluidState().isEmpty())
  chunk.markPosForPostProcessing(pos(blockX, blockY, blockZ))`.
- Consequence: inside one section the states arrive in the order z, x, y descending. Each position is written at most
  once. Within a column the writes go from the top block down.

### 1.2 LevelChunkSection and the counters

- A fresh section is `new LevelChunkSection(PalettedContainerFactory)`: `states = new PalettedContainer(defaultBlockState, strategy)`
  (the default is `Blocks.AIR.defaultBlockState()`): a SingleValuePalette holding AIR, ZeroBitStorage(4096). The four counters
  start at 0.
- `setBlockState(x, y, z, state, false)` = `states.getAndSetUnchecked(...)`, which returns the old state `old`. No early
  return when `old == state`. Then, in this order (shorts, `(short)(x +- 1)`):
  - `if (!old.isAir())`: `nonEmptyBlockCount--`; `if (old.isRandomlyTicking()) tickingBlockCount--`; `fluid = old.getFluidState()`;
    `if (!fluid.isEmpty())`: `fluidCount--`; `if (fluid.isRandomlyTicking()) tickingFluidCount--`.
  - `if (!state.isAir())`: the same with `++` for the new state.
  So the fluid counters count only non-air states. `recalcBlockCounts()` (run by the public constructor that takes a
  container) counts the same quantities from the palette and storage in one pass.

### 1.3 PalettedContainer, strategies, palettes

- Block strategy (`Strategy$1`, `createForBlockStates`): `bitsPerAxis = 4`, `entryCount = 4096`,
  `getIndex(x, y, z) = ((y << 4) | z) << 4 | x = y * 256 + z * 16 + x`. Configuration by bit count (`ceillog2` of the palette
  size): 0 bits: SingleValuePalette (ZeroBitStorage); 1, 2, 3, 4 bits: LinearPalette with 4 bits (FOUR_BITS_LINEAR, 16 slots,
  4 bits in memory); 5, 6, 7, 8 bits: HashMapPalette with that many bits; more: GlobalPalette (never reached by this front:
  the kernel takes at most 254 classes plus the initial state, 255 entries).
  (Biomes, `Strategy$2`: 0 single, 1..3 linear with that many bits, else global; not part of this front.)
- `SimpleBitStorage(bits, size)`: bits 1..32, `mask = (1 << bits) - 1`, `valuesPerLong = 64 / bits`, `longs = (size + vpl - 1) / vpl`.
  Entry `i` lives in long `i / vpl` (computed with a multiply-add-shift magic that equals integer division) at bit
  `(i % vpl) * bits`. Entries NEVER span two longs; the top `64 - vpl * bits` bits of every long are padding and stay 0
  when written by `set`. For 4096 entries: 4 bits 256 longs, 5 bits 342 (12 a long), 6 bits 410 (10), 7 bits 456 (9),
  8 bits 512 (8). `fill(v)` replicates the pattern over all 64 bits, padding included: never used with v != 0 here
  (see 1.4, `copyFrom` with a one-entry palette fills id 0).
- `idFor` of each palette:
  - SingleValuePalette: `value == null || value == this.value` (identity) returns 0; any other state calls
    `onResize(1, state)`.
  - LinearPalette (16 slots): identity search over `size`; found returns the index; else if `size < 16` appends
    (`id = size`); else `onResize(bits + 1 = 5, state)`.
  - HashMapPalette: identity lookup; absent: `add` gives the next id (ids are 0, 1, 2, ... in insertion order); if
    `id >= 1 << bits` then `onResize(bits + 1, state)`.
  All comparisons are by object identity: two states are the same entry only when they are the same object.
- `PalettedContainer.getAndSet` / `set`: `id = palette.idFor(state, this)`, then `storage.getAndSet(index, id)`, reading
  `this.data` again after `idFor` (a resize replaces `data`).
- `onResize(newBits, state)`: `new = createOrReuseData(old, newBits)` (new configuration, empty palette, new storage of
  that width), `new.copyFrom(old.palette, old.storage)`, `this.data = new`, `new.palette.idFor(state, noResizeExpected)`.
  `copyFrom`: if the old palette has size 1 the new storage is filled with `idFor(old value)` = 0; otherwise it scans the
  old storage in INDEX ORDER 0..4095 and for each entry (skipping runs of equal ids) does `new.palette.idFor(old.valueFor(id))`,
  so the NEW PALETTE IS REORDERED to the first appearance in storage index order (y * 256 + z * 16 + x), and an old palette
  entry that no longer occurs in the storage is dropped. The state that caused the resize is appended last.

### 1.4 What the resizes do to a doFill section

- The initial AIR stays palette entry 0 until the first resize. Single to linear (first non-initial state): palette
  [AIR, state], 4 bits, storage zero (all AIR) then one entry set. Linear never resizes below 17 distinct entries
  (the initial state counts as one).
- At the 17th, 33rd, 65th and 129th distinct entry the palette is rebuilt in storage index order. The initial state is
  always present in the storage at those moments (an arrival is a write to a position not yet written, so at least one
  position still holds the initial state), so no entry is ever dropped in a doFill section: the final palette size is the
  number of distinct entries and the width is `ceillog2(size)` (4 for 2..16, 5 for 17..32, 6, 7, 8 above; a section that
  only ever wrote the initial state stays SingleValuePalette with 0 bits). This is why `PalettedContainer.unpack` on the
  final entry list reproduces the container the game ends with (section 4).
- Palette order: a section with at most 16 distinct entries has the palette `[initial, classes in first-seen order of the
  loop z, x, y descending]`, no re-sorting. A section with more has been re-sorted at each resize, so its order depends on
  the storage contents at the moments of the resizes: the kernel simulates this exactly (reference path).

### 1.5 Heightmap

- `new Heightmap(chunk, type)`: `SimpleBitStorage(ceillog2(chunk.getHeight() + 1), 256)`; index `x + z * 16`; stored value
  `height - minY` where height is the Y of the first free block above the topmost opaque block (0 means none).
  384 high: 9 bits, 7 a long, 37 longs.
- `update(x, y, z, state)`: `first = stored + minY`; `if (y <= first - 2) return false`; if `isOpaque(state)`: when
  `y >= first` set `y + 1`; else if `first - 1 == y` scan down with `chunk.getBlockState` for an opaque block (this branch
  needs the same position written twice or a non-opaque write directly under the top, which doFill's top-down, write-once
  order never produces). So after doFill: stored = (highest written position with an opaque state) + 1 - minY, or 0.
- Predicates: WORLD_SURFACE_WG `!state.isAir()`; OCEAN_FLOOR_WG `state.is(BlockTags.BLOCKS_MOTION_IN_HEIGHTMAP)`.
  Both are taken from `Heightmap.Types.isOpaque()` by the host when it builds the class table.
- `setRawData(chunk, type, long[])` copies into the raw array when the lengths match (else it re-primes: slow); public.

### 1.6 Post-processing

`ProtoChunk.markPosForPostProcessing(pos)`: `ChunkAccess.getOrCreateOffsetList(postProcessing, sectionIndex(y)).add(packOffsetCoordinates(pos))`,
packed short `x | (y & 15) << 4 | z << 8`. The list of a section exists only after its first mark. `getPostProcessing()` and
`getOrCreateOffsetList` are public.

## 2. What "the same result as the per-block path" means

For a fresh chunk filled by doFill's loop (section 1.1) versus the bulk path:

- (a) the block state (object identity) at every position of every section;
- (b) the four counters of every section (nonEmptyBlockCount, fluidCount, tickingBlockCount, tickingFluidCount, shorts);
- (c) the raw longs of OCEAN_FLOOR_WG and WORLD_SURFACE_WG (same length, same values);
- (d) per section: the palette class (Single, Linear, HashMap), the entries in palette order (identity), the bit width,
  the raw longs of the storage (length and every value, padding bits included);
- (e) the post-processing list of every section (null versus non-null and the shorts in order).

The gate checks all five, for the kernel's output decoded directly (K) and for the chunk the host class builds (H).

## 3. The kernel (`src/card/dp/blocks.h`, `blocks.c`)

- Input: `cls[(x + z * 16) * height + y]`, one byte a block (the order of a DensityVolume), 64-byte aligned. Params
  (`struct dp_blocks_params`, 320 bytes, no pointers): number of classes (1..254), height (multiple of 16, up to 1024),
  min_y (multiple of 16), the class of the container's initial state (255 when it is no class), its flags,
  `schedule_fluid`, and `flags[256]` per class: SKIP (the state is exactly AIR: never written), AIR, FLUID, TICK, FTICK
  (the fluid state ticks), OF and WS (opaque for OCEAN_FLOOR_WG and WORLD_SURFACE_WG). `dp_blocks_check(params, len)`
  returns 0 or -1 and refuses every malformed field (20 corruptions tried, 20 refused).
- Output block (`dp_blocks_out_bytes(nsec)`, regions 64-byte aligned): header (magic, nsec, heightmap bits and longs),
  `struct dp_blocks_sec[nsec]` (kind, bits, palette size, longs, 4 counters, post count), `u8 palette[nsec][256]` (class
  ids; 255 is the initial state when it is no class), `u64 longs[nsec][512]`, `u16 post[nsec][4096]`, `u64 hm[2][64]`.
  Only the used prefix of each region is written and meaningful.
- Entry points: `dp_blocks_section(p, cls, s, scratch, out)` (one section, one thread: the worker can spread sections over
  its 120 threads), `dp_blocks_heightmaps`, `dp_blocks_chunk` (all), and the scalar references `*_ref`. Scratch:
  `DP_BLOCKS_SCRATCH` = 40,960 bytes, 64-byte aligned, per calling thread (no stack buffers, no globals, no libc).
  Returns 0, -2 (class byte >= nclasses), -3 (misaligned or null), -4 (section out of range).
- Scalar reference (`*_ref`): the game's algorithm step for step, including palette growth and the raster re-encoding of
  every resize, plain loops. It is exact for any class mix.
- Vector path (`dp_blocks_section`, `dp_blocks_heightmaps`): written on `kncv.h` only (v16i, `gather_i`, masks, `sel_i`).
  - Section: one column (16 y of one x, z) is one register. One `gather_i` of the class-to-word table gives, per block,
    its palette id (bits 0..7) and the counter bits (8..13); first sight of a class (rare, at most 15 times a section)
    goes through a scalar handler that walks the 16 lanes in doFill's order (y descending) and appends to the palette.
    The counters are five lane accumulators, reduced once; the count of a section is `new - written * old` with the
    initial state's contribution `old`. Then the packer (below). A section that would need a 17th entry is handed to
    `dp_blocks_section_ref` (the resize path is scalar: it needs the storage at the resize moment).
  - Packer: lane L is long `k0 + L`, slot j its j-th entry (`e = k * vpl + j`); `gather_i` fetches the 16 ids (for a
    section through the transpose `W[(z * 16 + x) * 16 + y]`, because the class bytes are y-contiguous and the storage is
    x-contiguous), `<<` and `|` place them at bit `j * bits` into a low and a high 32-bit word (an entry may straddle the
    words, never two longs; no 64-bit vector arithmetic), and the words are stored as `u64` pairs. One packer serves
    4-bit sections and the heightmaps of any width (9 bits for 384 high).
  - Heightmaps: per column, 16 blocks a step from the top, one gather of the opaque bits, `any` test, the highest lane
    of the first hit, early exit when both maps are found.
- Both bodies agree: reference versus vector, used output bytes, 2,508 chunks gate + 600 chunks under AddressSanitizer
  and UBSan, 0 different.

## 4. The host side (`mod/src/main/java/io/github/lasimeri/phioffload/dp/blocks/BulkSections.java`)

- `ClassTable.of(states, init, scheduleFluid)`: flags from the game's own predicates (`isAir`, `getFluidState`,
  `isRandomlyTicking`, `Heightmap.Types.*.isOpaque()`), SKIP = identity with `Blocks.AIR.defaultBlockState()`.
  `params(height, minY)` is the 320-byte block.
- `BulkSections(PalettedContainerFactory).install(chunk, table, outBuffer, mode)`: per section, the palette entries
  become a `List<BlockState>`, the longs a `LongStream`, and `PalettedContainer.unpack(strategy, PackedData)` builds the
  container (public API; it creates the palette from the list in order and wraps the long array in a SimpleBitStorage
  without re-encoding because `bitsInStorage == bitsInMemory`; the container's bit width is checked against the kernel's).
  Heightmaps: `chunk.setHeightmap(type, long[])` (public). Post-processing: `ChunkAccess.getOrCreateOffsetList` plus
  `ShortList.add`, only for sections with marks.
- Mode.PUBLIC: `chunk.getSections()[s] = new LevelChunkSection(container, oldSection.getBiomes())`: no reflection;
  the constructor recounts the four counters (one pass over the storage, 296.6 us a chunk in total, section 7).
- Mode.FAST: sets the section's container and four counters in place by reflection.
- Private members reached (only Mode.FAST): `LevelChunkSection.states` (private FINAL: JDK 27 prints a warning for the
  mutation unless started with `--enable-final-field-mutation=ALL-UNNAMED`, and says it will be blocked in a future
  release), `nonEmptyBlockCount`, `fluidCount`, `tickingBlockCount`, `tickingFluidCount` (private short). Everything else
  used is public. A mixin accessor for the five (the container as an invoker or a setter) replaces the reflection.

## 5. Headless chunk (what was driven, what failed)

`new ProtoChunk(new ChunkPos(x, z), UpgradeData.EMPTY, LevelHeightAccessor.create(minY, height), factory, null)` works as hinted,
for (minY, height) = (-64, 384), (0, 128), (0, 256), (-64, 320), (0, 16), (-32, 64), (48, 96), (-1024, 1024). The factory is the
record constructor with `Strategy.createForBlockStates(Block.BLOCK_STATE_REGISTRY)`, `Blocks.AIR.defaultBlockState()`, null
codecs (never used), `Strategy.createForBiomes(IdMapper of the biome holders of Boot.lookup())` and the plains holder. Nothing
failed. One trap: a `static final BlockState AIR` in a gate class initialises before `Boot.lookup()` and throws
"Not bootstrapped"; take it after the bootstrap.

## 6. Files

| File | What |
| --- | --- |
| `src/card/dp/blocks.h`, `blocks.c` | the kernel, scalar reference and vector path |
| `mod/src/main/java/io/github/lasimeri/phioffload/dp/blocks/BulkSections.java` | host install |
| `out/harness/blocks/GateBlocks.java` | the gate (game per-block path against kernel and host) |
| `out/harness/blocks/asan_test.c` | the kernel under ASan and UBSan, exact-size buffers |
| `out/harness/blocks/gate.sh` | builds and runs both gates, `card-asm` adds the card compile |
| `out/harness/blocks/ref/` | the javap dumps of the decoded classes |
| `logs/gate/20261115-060842-blocks-gate.txt`, `...-060842-blocks-asan.txt` | the final runs |

## 7. Gates (command: `out/harness/blocks/gate.sh card-asm`; logs above; earlier identical-result runs: 20261115-060615-blocks-gate.txt, 20261115-060803-blocks-asan.txt)

Input: 2,400 random chunks (class counts 1: 399, 2 to 4: 1,115, 5 to 16: 414, 17 and more: 472; heights 16, 64, 96, 128,
256, 320, 384, 1024; whole-section styles: uniform mixes, single class, all air, sparse intruders, layers, columns; AIR
in the table in 80 % of cases, cave air, fluids, ticking blocks and waterlogged states in the pool of 597 states;
`schedule_fluid` both ways) and 108 real chunks (36 each of overworld, nether, end: `Boot.noiseChunk`, finalDensity over the
volume, `aquifer.computeSubstance` in doFill's order, the aquifer's own `shouldScheduleFluidUpdate()`), 2,508 chunks in all, 12.1 s.
The game's side is doFill's loop (section 1.1) on a ProtoChunk. Sections the game ended with: SingleValuePalette 11,938,
LinearPalette 4 bits 28,305, HashMapPalette 5 bits 1,066, 6 bits 529, 7 bits 237, 8 bits 394.

| Gate | compared | different |
| --- | --- | --- |
| kernel output vs game, (a) positions (decoded from the kernel's longs) | 173,953,024 | 0 |
| kernel vs game, (b) counters | 169,876 | 0 |
| kernel vs game, (c) heightmaps | 5,016 | 0 |
| kernel vs game, (d) sections (kind, entries, bits, longs) | 42,469 | 0 |
| kernel vs game, (e) post-processing lists | 42,469 | 0 |
| host PUBLIC vs game, (a) (b) (c) (d) (e) | 173,953,024 / 169,876 / 5,016 / 42,469 / 42,469 | 0 / 0 / 0 / 0 / 0 |
| host FAST vs game, (a) (b) (c) (d) (e) | the same counts | 0 / 0 / 0 / 0 / 0 |
| scalar reference vs vector kernel, used output bytes | 2,508 chunks | 0 |
| ASan + UBSan, 600 chunks, exact-size output and scratch, reference vs vector | 600 | 0 |
| `dp_blocks_check` against 20 corrupted params blocks | 20 | 0 accepted |
| class byte >= nclasses | 1 | both bodies return -2 |

Control (one class byte flipped to a different class, the game's chunk from the unflipped input, the kernel on the flipped
input): 77 chunks, reported different in 77 (differences found: (a) 77 of 5,922,816, (b) 76 of 5,784, (c) 13 of 154,
(d) 77 of 1,446, (e) 14 of 1,446; a flip does not always move a counter, a heightmap or a list).

## 8. Timing on the host (`gate.sh`, log 20261115-060842-blocks-gate.txt)

18 real overworld chunks cycled, 1,000 chunks a variant (5 interleaved rounds of 200, rotating order), fresh ProtoChunk per
chunk built outside the timer, median of the 5 rounds a chunk and the spread (min to max):

| Variant | us a chunk | spread |
| --- | --- | --- |
| game per-block path (doFill loop, the three calls) | 1,076.4 | 1,057.9 to 1,097.5 |
| kernel vector (host build, clang -O2; `gather_i` is a scalar loop here) | 153.1 | 146.3 to 153.9 |
| kernel scalar reference | 182.8 | 177.0 to 195.9 |
| kernel + install, Mode.PUBLIC | 296.6 | 285.4 to 307.9 |
| kernel + install, Mode.FAST | 160.3 | 147.7 to 184.4 |

The host build of the vector kernel is a correctness build: the card's `mc_gather16` and 16-lane integer unit are not
modelled by the host's loop bodies, so 153 us says nothing about the card kernel's speed. The ratio the host path shows
(game 1,076 us against kernel + install 160 us, 6.7x) is the measured gain if the kernel's work cost what it costs here;
on the card the kernel runs on 120 threads (sections are independent) but the link adds its own cost (1.4 to 1.6 ms for a
typical request, INDEX 1.4). Earlier runs of the same gate, same machine, with other fronts running: game 1,017 to 1,227 us.

## 9. Card proof (compile only, never run: rule 3)

Command of INDEX 1.8, output `out/harness/blocks/blocks-card.s` (2,643 lines): x87 instructions 0. Calls: `mc_gather16` 6
sites, `dp_blocks_section_ref` 2 (the fallback, own file), `dp_blocks_section` 1 (chunk loop, own file); no memset, memcpy
or other libc call. Vector instructions 232 lines: vmovaps 113, vpbroadcastd 30, vpxord 18, vpandd 14, vpaddd 14, vpsravd 11,
vpsllvd 8, vpcmpltd 7, vpord 6, vpblendmd 6, vpmulld 5, plus 10 mask instructions. Zero diagnostics with `-Wall -Wextra -Werror`.
Observation: `__builtin_convertvector(uint8 x 16, int32 x 16)` (the class bytes of a column) compiles to 16 scalar `movzbl`
loads plus register inserts, not a vector load with up-conversion. Correct and integer-only, but it is the one place where
the hot loop is not a single vector instruction; an up-converting load would need a builtin that `kncv.h` does not export.

## 10. Not done, unverified, expected versus happened

- NOT run on the card (rule 3 forbids it): speed, the `mc_gather16` calls with this kernel's index vectors, the stack frame
  of `dp_blocks_section` (about 2 KB of spills in the assembly) on a worker thread. The kernel's results are verified on the
  host build only; the card build is proven to compile, to hold no x87, and to call only own functions and `mc_gather16`.
- The vector path covers sections of up to 16 distinct entries (every real chunk seen: the real chunks of the three
  dimensions have 2 to 5 classes a section). A section with 17 or more distinct entries runs the scalar reference inside the
  same call (exact, verified: 2,226 of the 42,469 sections of the gate are hashmap sections), slower on the card.
- Palettes beyond 8 bits (GlobalPalette) are not produced: at most 254 classes plus the initial state.
- Expected a vector load for the class bytes; happened 16 scalar loads (section 9).
- A `python3 --version` probe was run once by mistake while writing a shell command (rule 1); it executed nothing else.
- `Mode.FAST` mutates a private final field: warns on JDK 27 without `--enable-final-field-mutation`.
- Not tested: a chunk that is not fresh (the kernel assumes fresh sections and heightmaps), blending, structures
  (the beardifier only changes the density and so the class bytes, not this stage), `debugPreliminarySurfaceLevel` (debug only).

## 11. What is needed in shared files

- A mixin accessor/invoker pair on `LevelChunkSection` for `states` and the four counters (replaces Mode.FAST's reflection),
  or accept Mode.PUBLIC (296.6 us instead of 160.3 us, no reflection).
- The worker side: a request kind for this kernel (the check `dp_blocks_check` and one scratch of `DP_BLOCKS_SCRATCH` bytes a
  thread; sections spread over the pool by index), and its output block (`dp_blocks_out_bytes(height / 16)`, 64-byte
  aligned: 302,912 bytes for 24 sections) on the return path. `mcdensity.h`'s
  `dp_kernel` type (float registers) does not fit a byte-in, struct-out kernel; this front's signatures are in `blocks.h`.
- The class bytes must be produced by the card's aquifer stage as one byte a block in the DensityVolume order (y fastest),
  64-byte aligned, `height` a multiple of 16, `min_y` a multiple of 16.
- `docs/mkindex.sh`: add the new files to the index.
