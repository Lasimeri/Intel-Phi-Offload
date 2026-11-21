import io.github.lasimeri.phioffload.dp.blocks.BulkSections;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections.ClassTable;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections.Mode;
import it.unimi.dsi.fastutil.shorts.ShortList;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.SplittableRandom;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Holder;
import net.minecraft.core.HolderLookup;
import net.minecraft.core.IdMapper;
import net.minecraft.core.SectionPos;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.LevelHeightAccessor;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.Palette;
import net.minecraft.world.level.chunk.PalettedContainer;
import net.minecraft.world.level.chunk.PalettedContainerFactory;
import net.minecraft.world.level.chunk.ProtoChunk;
import net.minecraft.world.level.chunk.Strategy;
import net.minecraft.world.level.chunk.UpgradeData;
import net.minecraft.util.BitStorage;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * Gate of the "blocks" front: the game's per-block path of NoiseBasedChunkGenerator.doFill (setBlockState,
 * Heightmap.update, markPosForPostProcessing, in doFill's order) against the kernel dp_blocks_chunk
 * (libblocks.so through java.lang.foreign) and against BulkSections.install. Compares (a) the block state of
 * every position, (b) the four counters, (c) the raw data of both heightmaps, (d) palette kind, entries in
 * order, bit width and packed longs, (e) the post-processing lists, for the kernel's output directly (K) and
 * for the chunk BulkSections builds in both modes (H). Controls, then timing.
 */
public final class GateBlocks {
    static PalettedContainerFactory factory;
    static BulkSections bulk;
    static MethodHandle hChunk;
    static MethodHandle hChunkRef;
    static MethodHandle hCheck;
    static final Arena ARENA = Arena.ofAuto();
    static BlockState AIR;
    static Field dataField;
    static Method palOf;
    static Method storOf;
    static Field fNonEmpty, fFluid, fTicking, fTickingFluid;

    // ------------------------------------------------------------------------------------ cases
    static final class Case {
        String name;
        int minY;
        int height;
        ClassTable table;
        byte[] cls;
        int cx;
        int cz;
        boolean post;   // class bytes carry the block's own fluid-update flag in bit 7 (the kernel's post_bit mode)
    }

    static final class Counts {
        final String name;
        final long[] cmp = new long[5];
        final long[] bad = new long[5];
        Counts(String name) {
            this.name = name;
        }
        String line() {
            return String.format("%-22s (a) %,d/%,d  (b) %,d/%,d  (c) %,d/%,d  (d) %,d/%,d  (e) %,d/%,d   [compared/different]", name,
                cmp[0], bad[0], cmp[1], bad[1], cmp[2], bad[2], cmp[3], bad[3], cmp[4], bad[4]);
        }
        boolean clean() {
            for (long b : bad) {
                if (b != 0) {
                    return false;
                }
            }
            return true;
        }
    }

    static int shown;

    static void show(String msg) {
        if (shown++ < 40) {
            Boot.out("  MISMATCH " + msg);
        }
    }

    @SuppressWarnings("restricted")
    static void init() throws Exception {
        HolderLookup.Provider lk = Boot.lookup();
        Tags.bindBlockTags();   // without the tags OCEAN_FLOOR_WG never fires and its heightmap is all zero in the game and the kernel alike
        AIR = Blocks.AIR.defaultBlockState();
        HolderLookup.RegistryLookup<Biome> biomes = lk.lookupOrThrow(Registries.BIOME);
        IdMapper<Holder<Biome>> ids = new IdMapper<>();
        biomes.listElements().forEach(ids::add);
        Holder<Biome> plains = biomes.getOrThrow(Biomes.PLAINS);
        factory = new PalettedContainerFactory(Strategy.createForBlockStates(Block.BLOCK_STATE_REGISTRY), AIR, null, Strategy.createForBiomes(ids), plains, null);
        bulk = new BulkSections(factory);
        dataField = PalettedContainer.class.getDeclaredField("data");
        dataField.setAccessible(true);
        Class<?> dc = Class.forName("net.minecraft.world.level.chunk.PalettedContainer$Data");
        palOf = dc.getDeclaredMethod("palette");
        palOf.setAccessible(true);
        storOf = dc.getDeclaredMethod("storage");
        storOf.setAccessible(true);
        fNonEmpty = LevelChunkSection.class.getDeclaredField("nonEmptyBlockCount");
        fFluid = LevelChunkSection.class.getDeclaredField("fluidCount");
        fTicking = LevelChunkSection.class.getDeclaredField("tickingBlockCount");
        fTickingFluid = LevelChunkSection.class.getDeclaredField("tickingFluidCount");
        for (Field f : new Field[] { fNonEmpty, fFluid, fTicking, fTickingFluid }) {
            f.setAccessible(true);
        }
        Linker linker = Linker.nativeLinker();
        SymbolLookup lib = SymbolLookup.libraryLookup(Path.of(System.getProperty("blocks.lib")), ARENA);
        FunctionDescriptor fd = FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS);
        hChunk = linker.downcallHandle(lib.find("dp_blocks_chunk").orElseThrow(), fd);
        hChunkRef = linker.downcallHandle(lib.find("dp_blocks_chunk_ref").orElseThrow(), fd);
        hCheck = linker.downcallHandle(lib.find("dp_blocks_check").orElseThrow(),
            FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.JAVA_LONG));
    }

    static ProtoChunk newChunk(int minY, int height, int cx, int cz) {
        return new ProtoChunk(new ChunkPos(cx, cz), UpgradeData.EMPTY, LevelHeightAccessor.create(minY, height), factory, null);
    }

    /** NoiseBasedChunkGenerator.doFill's loop, on the class bytes: z, x, y from the top, AIR skipped, the three side effects. */
    static void gameFill(ChunkAccess chunk, Case c) {
        Heightmap of = chunk.getOrCreateHeightmapUnprimed(Heightmap.Types.OCEAN_FLOOR_WG);
        Heightmap ws = chunk.getOrCreateHeightmapUnprimed(Heightmap.Types.WORLD_SURFACE_WG);
        BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();
        BlockState[] st = c.table.states;
        boolean sched = c.table.scheduleFluid;
        int h = c.height;
        for (int z = 0; z < 16; z++) {
            for (int x = 0; x < 16; x++) {
                for (int y = h - 1; y >= 0; y--) {
                    int by = c.minY + y;
                    LevelChunkSection section = chunk.getSection(chunk.getSectionIndex(by));
                    int raw = c.cls[y + (x + z * 16) * h] & 0xff;
                    BlockState s = st[c.post ? raw & 0x7f : raw];
                    if (s == AIR) {
                        continue;
                    }
                    section.setBlockState(x, SectionPos.sectionRelative(by), z, s, false);
                    of.update(x, by, z, s);
                    ws.update(x, by, z, s);
                    if ((c.post ? (raw >> 7) != 0 : sched) && !s.getFluidState().isEmpty()) {
                        pos.set(c.cx * 16 + x, by, c.cz * 16 + z);
                        chunk.markPosForPostProcessing(pos);
                    }
                }
            }
        }
    }

    // ----------------------------------------------------------------------- the kernel through FFI
    static final class Native implements AutoCloseable {
        final Arena arena = Arena.ofConfined();
        final MemorySegment params;
        final MemorySegment cls;
        final MemorySegment scratch;
        final MemorySegment out;
        final ByteBuffer outBuf;
        final int nsec;

        Native(Case c) {
            nsec = c.height / 16;
            ByteBuffer pb = c.table.params(c.height, c.minY);
            params = arena.allocate(pb.capacity(), 64);
            MemorySegment.copy(MemorySegment.ofBuffer(pb), 0, params, 0, pb.capacity());
            cls = arena.allocate(c.cls.length, 64);
            MemorySegment.copy(c.cls, 0, cls, ValueLayout.JAVA_BYTE, 0, c.cls.length);
            scratch = arena.allocate(40960, 64);
            out = arena.allocate(BulkSections.outBytes(nsec), 64);
            outBuf = out.asByteBuffer().order(ByteOrder.LITTLE_ENDIAN);
        }

        @Override
        public void close() {
            arena.close();
        }

        int run(boolean ref) throws Throwable {
            return (int) (ref ? hChunkRef : hChunk).invokeExact(params, cls, scratch, out);
        }
    }

    // -------------------------------------------------------------------------------- comparisons
    static Object dataOf(PalettedContainer<BlockState> pc) throws Exception {
        return dataField.get(pc);
    }

    @SuppressWarnings("unchecked")
    static Palette<BlockState> palette(PalettedContainer<BlockState> pc) throws Exception {
        return (Palette<BlockState>) palOf.invoke(dataOf(pc));
    }

    static BitStorage storage(PalettedContainer<BlockState> pc) throws Exception {
        return (BitStorage) storOf.invoke(dataOf(pc));
    }

    static int counter(LevelChunkSection s, Field f) throws Exception {
        return f.getShort(s);
    }

    static int[] counters(LevelChunkSection s) throws Exception {
        return new int[] { counter(s, fNonEmpty), counter(s, fFluid), counter(s, fTicking), counter(s, fTickingFluid) };
    }

    static String describe(PalettedContainer<BlockState> pc) throws Exception {
        Palette<BlockState> p = palette(pc);
        StringBuilder sb = new StringBuilder(p.getClass().getSimpleName()).append(" bits=").append(storage(pc).getBits()).append(" [");
        for (int i = 0; i < p.getSize(); i++) {
            sb.append(i == 0 ? "" : ",").append(System.identityHashCode(p.valueFor(i)) & 0xffff);
        }
        return sb.append(']').toString();
    }

    /** (a) to (e) of a host-built chunk against the game's. */
    static void compareChunks(ChunkAccess game, ChunkAccess other, Counts k, String tag) throws Exception {
        int nsec = game.getSectionsCount();
        for (int s = 0; s < nsec; s++) {
            LevelChunkSection g = game.getSection(s);
            LevelChunkSection o = other.getSection(s);
            long badA = 0;
            for (int y = 0; y < 16; y++) {
                for (int z = 0; z < 16; z++) {
                    for (int x = 0; x < 16; x++) {
                        if (g.getBlockState(x, y, z) != o.getBlockState(x, y, z)) {
                            badA++;
                        }
                    }
                }
            }
            k.cmp[0] += 4096;
            k.bad[0] += badA;
            if (badA != 0) {
                show(tag + " section " + s + " (a) " + badA + " positions");
            }
            int[] cg = counters(g);
            int[] co = counters(o);
            for (int i = 0; i < 4; i++) {
                k.cmp[1]++;
                if (cg[i] != co[i]) {
                    k.bad[1]++;
                    show(tag + " section " + s + " (b) counter " + i + ": game " + cg[i] + ", other " + co[i]);
                }
            }
            k.cmp[3]++;
            PalettedContainer<BlockState> pg = g.getStates();
            PalettedContainer<BlockState> po = o.getStates();
            boolean same = palette(pg).getClass() == palette(po).getClass() && storage(pg).getBits() == storage(po).getBits()
                && palette(pg).getSize() == palette(po).getSize() && Arrays.equals(storage(pg).getRaw(), storage(po).getRaw());
            if (same) {
                for (int i = 0; i < palette(pg).getSize(); i++) {
                    same &= palette(pg).valueFor(i) == palette(po).valueFor(i);
                }
            }
            if (!same) {
                k.bad[3]++;
                show(tag + " section " + s + " (d) game " + describe(pg) + " other " + describe(po));
            }
        }
        for (Heightmap.Types t : new Heightmap.Types[] { Heightmap.Types.OCEAN_FLOOR_WG, Heightmap.Types.WORLD_SURFACE_WG }) {
            k.cmp[2]++;
            if (!Arrays.equals(game.getOrCreateHeightmapUnprimed(t).getRawData(), other.getOrCreateHeightmapUnprimed(t).getRawData())) {
                k.bad[2]++;
                show(tag + " heightmap " + t);
            }
        }
        ShortList[] pgl = game.getPostProcessing();
        ShortList[] pol = other.getPostProcessing();
        for (int s = 0; s < nsec; s++) {
            k.cmp[4]++;
            ShortList a = pgl[s];
            ShortList b = pol[s];
            boolean eq = a == null ? b == null : b != null && a.equals(b);
            if (!eq) {
                k.bad[4]++;
                show(tag + " section " + s + " (e) post-processing " + (a == null ? "null" : a.size()) + " vs " + (b == null ? "null" : b.size()));
            }
        }
    }

    static final long[][] KH = new long[3][9];

    static String kindHist() {
        StringBuilder sb = new StringBuilder();
        for (int kd = 0; kd < 3; kd++) {
            for (int b = 0; b < 9; b++) {
                if (KH[kd][b] != 0) {
                    sb.append(KIND[kd]).append(" ").append(b).append(" bits: ").append(KH[kd][b]).append("; ");
                }
            }
        }
        return sb.toString();
    }

    static final String[] KIND = { "SingleValuePalette", "LinearPalette", "HashMapPalette" };

    /** (a) to (e) of the kernel's output block against the game's chunk. (a) is the block at every position decoded from the packed longs. */
    static void compareKernel(ChunkAccess game, Case c, ByteBuffer o, Counts k, String tag) throws Exception {
        int nsec = c.height / 16;
        long pal = BulkSections.palOff(nsec);
        long lon = BulkSections.longsOff(nsec);
        long post = BulkSections.postOff(nsec);
        long hm = BulkSections.hmOff(nsec);
        for (int s = 0; s < nsec; s++) {
            int rec = 64 + 32 * s;
            int kind = o.getInt(rec);
            int bits = o.getInt(rec + 4);
            int npal = o.getInt(rec + 8);
            int nlongs = o.getInt(rec + 12);
            if (!tag.equals("control")) {
                KH[kind][bits]++;
            }
            LevelChunkSection g = game.getSection(s);
            PalettedContainer<BlockState> pg = g.getStates();
            BlockState[] entries = new BlockState[npal];
            for (int i = 0; i < npal; i++) {
                int cl = o.get((int) (pal + 256L * s + i)) & 0xff;
                entries[i] = cl == 255 ? c.table.init : c.table.states[cl];
            }
            long[] raw = new long[nlongs];
            for (int i = 0; i < nlongs; i++) {
                raw[i] = o.getLong((int) (lon + 4096L * s) + 8 * i);
            }
            // (a): decode the kernel's longs the way SimpleBitStorage reads them and compare with the game's block
            long badA = 0;
            for (int e = 0; e < 4096; e++) {
                int id = 0;
                if (bits != 0) {
                    int vpl = 64 / bits;
                    id = (int) ((raw[e / vpl] >>> ((e % vpl) * bits)) & ((1L << bits) - 1));
                }
                BlockState mine = id < npal ? entries[id] : null;
                int y = e >> 8;
                int z = (e >> 4) & 15;
                int x = e & 15;
                if (mine != g.getBlockState(x, y, z)) {
                    badA++;
                }
            }
            k.cmp[0] += 4096;
            k.bad[0] += badA;
            if (badA != 0) {
                show(tag + " section " + s + " (a) " + badA + " positions");
            }
            int[] cg = counters(g);
            for (int i = 0; i < 4; i++) {
                k.cmp[1]++;
                if (cg[i] != o.getShort(rec + 16 + 2 * i)) {
                    k.bad[1]++;
                    show(tag + " section " + s + " (b) counter " + i + ": game " + cg[i] + ", kernel " + o.getShort(rec + 16 + 2 * i));
                }
            }
            k.cmp[3]++;
            Palette<BlockState> p = palette(pg);
            boolean same = p.getClass().getSimpleName().equals(KIND[kind]) && storage(pg).getBits() == bits && p.getSize() == npal
                && Arrays.equals(storage(pg).getRaw(), raw);
            if (same) {
                for (int i = 0; i < npal; i++) {
                    same &= p.valueFor(i) == entries[i];
                }
            }
            if (!same) {
                k.bad[3]++;
                show(tag + " section " + s + " (d) game " + describe(pg) + " kernel kind " + kind + " bits " + bits + " npal " + npal + " nlongs " + nlongs);
            }
            k.cmp[4]++;
            ShortList a = game.getPostProcessing()[s];
            int npost = o.getInt(rec + 24);
            boolean eq = a == null ? npost == 0 : a.size() == npost;
            if (eq && a != null) {
                for (int i = 0; i < npost; i++) {
                    eq &= a.getShort(i) == o.getShort((int) (post + 8192L * s) + 2 * i);
                }
            }
            if (!eq) {
                k.bad[4]++;
                show(tag + " section " + s + " (e) game " + (a == null ? "null" : a.size()) + " kernel " + npost);
            }
        }
        int hmLongs = o.getInt(12);
        Heightmap.Types[] types = { Heightmap.Types.OCEAN_FLOOR_WG, Heightmap.Types.WORLD_SURFACE_WG };
        for (int m = 0; m < 2; m++) {
            k.cmp[2]++;
            long[] raw = game.getOrCreateHeightmapUnprimed(types[m]).getRawData();
            boolean eq = raw.length == hmLongs;
            for (int i = 0; eq && i < hmLongs; i++) {
                eq = raw[i] == o.getLong((int) (hm + 512L * m) + 8 * i);
            }
            if (!eq) {
                k.bad[2]++;
                show(tag + " heightmap " + types[m]);
            }
        }
    }

    /** The scalar reference and the vector kernel must write the same used bytes. */
    static boolean sameOutput(ByteBuffer a, ByteBuffer b, int nsec) {
        for (int i = 0; i < 16; i++) {
            if (a.get(i) != b.get(i)) {
                return false;
            }
        }
        long pal = BulkSections.palOff(nsec);
        long lon = BulkSections.longsOff(nsec);
        long post = BulkSections.postOff(nsec);
        long hm = BulkSections.hmOff(nsec);
        for (int s = 0; s < nsec; s++) {
            int rec = 64 + 32 * s;
            for (int i = 0; i < 32; i++) {
                if (a.get(rec + i) != b.get(rec + i)) {
                    return false;
                }
            }
            for (int i = 0; i < 256; i++) {
                if (a.get((int) (pal + 256L * s) + i) != b.get((int) (pal + 256L * s) + i)) {
                    return false;
                }
            }
            int nl = a.getInt(rec + 12);
            for (int i = 0; i < nl; i++) {
                if (a.getLong((int) (lon + 4096L * s) + 8 * i) != b.getLong((int) (lon + 4096L * s) + 8 * i)) {
                    return false;
                }
            }
            int np = a.getInt(rec + 24);
            for (int i = 0; i < np; i++) {
                if (a.getShort((int) (post + 8192L * s) + 2 * i) != b.getShort((int) (post + 8192L * s) + 2 * i)) {
                    return false;
                }
            }
        }
        int hl = a.getInt(12);
        for (int m = 0; m < 2; m++) {
            for (int i = 0; i < hl; i++) {
                if (a.getLong((int) (hm + 512L * m) + 8 * i) != b.getLong((int) (hm + 512L * m) + 8 * i)) {
                    return false;
                }
            }
        }
        return true;
    }

    // ------------------------------------------------------------------------------ case builders
    static BlockState[] pool;

    static void buildPool() {
        List<BlockState> all = new ArrayList<>();
        for (BlockState s : Block.BLOCK_STATE_REGISTRY) {
            all.add(s);
        }
        List<BlockState> p = new ArrayList<>();
        SplittableRandom r = new SplittableRandom(77);
        for (BlockState s : all) {
            if (r.nextInt(60) == 0) {
                p.add(s);
            }
        }
        p.add(Blocks.STONE.defaultBlockState());
        p.add(Blocks.WATER.defaultBlockState());
        p.add(Blocks.LAVA.defaultBlockState());
        p.add(Blocks.CAVE_AIR.defaultBlockState());
        p.add(Blocks.GRASS_BLOCK.defaultBlockState());
        p.add(Blocks.DEEPSLATE.defaultBlockState());
        p.add(Blocks.BEDROCK.defaultBlockState());
        p.add(Blocks.NETHERRACK.defaultBlockState());
        p.add(Blocks.END_STONE.defaultBlockState());
        p.add(Blocks.KELP.defaultBlockState());
        p.add(Blocks.SEAGRASS.defaultBlockState());
        pool = p.stream().filter(s -> s != AIR).distinct().toArray(BlockState[]::new);
    }

    static BlockState[] pick(SplittableRandom r, int k, boolean withAir, BlockState first) {
        List<BlockState> l = new ArrayList<>();
        if (first != null) {
            l.add(first);
        }
        if (withAir) {
            l.add(AIR);
        }
        IdentityHashMap<BlockState, Boolean> seen = new IdentityHashMap<>();
        for (BlockState s : l) {
            seen.put(s, true);
        }
        while (l.size() < k) {
            BlockState s = pool[r.nextInt(pool.length)];
            if (seen.put(s, true) == null) {
                l.add(s);
            }
        }
        while (l.size() > k) {
            l.remove(l.size() - 1);
        }
        BlockState[] a = l.toArray(BlockState[]::new);
        for (int i = a.length - 1; i > 0; i--) {
            int j = r.nextInt(i + 1);
            BlockState t = a[i];
            a[i] = a[j];
            a[j] = t;
        }
        return a;
    }

    static final int[][] DIMS = { { -64, 384 }, { 0, 128 }, { 0, 256 }, { -64, 320 }, { 0, 16 }, { -32, 64 }, { 48, 96 }, { -1024, 1024 } };

    static Case randomCase(int n, SplittableRandom r) {
        Case c = new Case();
        int[] d = DIMS[n % 41 == 40 ? 7 : n % 13 == 12 ? 4 + r.nextInt(3) : r.nextInt(4)];
        if (d[1] == 1024 && n % 41 != 40) {
            d = DIMS[0];
        }
        c.minY = d[0];
        c.height = d[1];
        c.cx = r.nextInt(2000) - 1000;
        c.cz = r.nextInt(2000) - 1000;
        int k;
        int roll = r.nextInt(100);
        if (n < 400) {
            k = 1 + (n % 4);
        } else if (roll < 55) {
            k = 1 + r.nextInt(4);
        } else if (roll < 75) {
            k = 5 + r.nextInt(12);
        } else if (roll < 92) {
            k = 17 + r.nextInt(24);
        } else {
            k = 41 + r.nextInt(BulkSections.MAX_CLASSES - 40);
        }
        boolean withAir = r.nextInt(10) < 8;
        if (k == 1 && !withAir) {
            withAir = false;
        }
        BlockState[] st = pick(r, k, withAir, null);
        boolean sched = r.nextBoolean();
        c.table = ClassTable.of(st, AIR, sched);
        c.name = "random k=" + k;
        int h = c.height;
        int nsec = h / 16;
        c.cls = new byte[h * 256];
        int airClass = -1;
        for (int i = 0; i < k; i++) {
            if (st[i] == AIR) {
                airClass = i;
            }
        }
        for (int s = 0; s < nsec; s++) {
            int style = r.nextInt(8);
            int m = 1 + r.nextInt(Math.min(k, 4));
            int[] sub = new int[Math.max(m, 1)];
            for (int i = 0; i < sub.length; i++) {
                sub[i] = r.nextInt(k);
            }
            int lone = r.nextInt(k);
            for (int z = 0; z < 16; z++) {
                for (int x = 0; x < 16; x++) {
                    int col = (x + z * 16) * h + s * 16;
                    for (int y = 0; y < 16; y++) {
                        int v;
                        switch (style) {
                            case 0 -> v = sub[r.nextInt(sub.length)];
                            case 1 -> v = lone;
                            case 2 -> v = airClass >= 0 ? airClass : lone;
                            case 3 -> v = r.nextInt(300) == 0 ? r.nextInt(k) : sub[0];
                            case 4 -> v = sub[(y + s) % sub.length];
                            case 5 -> v = r.nextInt(k);
                            case 6 -> v = sub[(x + z) % sub.length];
                            default -> v = (y + x * 3 + z * 5) % 7 == 0 ? r.nextInt(k) : sub[0];
                        }
                        c.cls[col + y] = (byte) v;
                    }
                }
            }
        }
        return c;
    }

    static Case realCase(ResourceKey<NoiseGeneratorSettings> key, String name, long seed, int cx, int cz) throws Exception {
        NoiseGeneratorSettings settings = Boot.settings(key);
        RandomState rs = Boot.randomState(settings, seed);
        Case c = new Case();
        c.name = "real " + name;
        c.minY = settings.noiseSettings().minY();
        c.height = settings.noiseSettings().height();
        c.cx = cx;
        c.cz = cz;
        int h = c.height;
        c.cls = new byte[h * 256];
        IdentityHashMap<BlockState, Integer> ids = new IdentityHashMap<>();
        List<BlockState> list = new ArrayList<>();
        boolean sched;
        try (NoiseChunk nc = Boot.noiseChunk(settings, rs, cx, cz)) {
            DensityVolume vol = nc.volume();
            float[] dens = Boot.sample(rs, settings.noiseRouter().finalDensity(), vol);
            Aquifer aq = nc.aquifer();
            BlockState dflt = settings.defaultBlock();
            for (int z = 0; z < vol.sizeZ(); z++) {
                for (int x = 0; x < vol.sizeX(); x++) {
                    for (int y = vol.sizeY() - 1; y >= 0; y--) {
                        BlockState s = aq.computeSubstance(vol.blockX(x), vol.blockY(y), vol.blockZ(z), dens[vol.indexUnchecked(x, y, z)]);
                        if (s == null) {
                            s = dflt;
                        }
                        Integer id = ids.get(s);
                        if (id == null) {
                            id = list.size();
                            ids.put(s, id);
                            list.add(s);
                        }
                        c.cls[y + (x + z * 16) * h] = (byte) (int) id;
                    }
                }
            }
            sched = aq.shouldScheduleFluidUpdate();
        }
        c.table = ClassTable.of(list.toArray(BlockState[]::new), AIR, sched);
        return c;
    }

    /** A random case re-read in the post_bit mode: the same states, a random 1/3 of the blocks carry the fluid-update flag in bit 7. */
    static Case postCase(Case c, SplittableRandom r) {
        Case p = new Case();
        p.name = "post " + c.name;
        p.minY = c.minY;
        p.height = c.height;
        p.cx = c.cx;
        p.cz = c.cz;
        p.post = true;
        p.table = ClassTable.ofPostBit(c.table.states, AIR);
        p.cls = c.cls.clone();
        for (int i = 0; i < p.cls.length; i++) {
            if (r.nextInt(3) == 0) {
                p.cls[i] |= (byte) 0x80;
            }
        }
        return p;
    }

    /** A real chunk, doFill's model exactly: the class byte of each block carries that block's own shouldScheduleFluidUpdate() in bit 7. */
    static Case realPostCase(ResourceKey<NoiseGeneratorSettings> key, String name, long seed, int cx, int cz) throws Exception {
        NoiseGeneratorSettings settings = Boot.settings(key);
        RandomState rs = Boot.randomState(settings, seed);
        Case c = new Case();
        c.name = "real post " + name;
        c.post = true;
        c.minY = settings.noiseSettings().minY();
        c.height = settings.noiseSettings().height();
        c.cx = cx;
        c.cz = cz;
        int h = c.height;
        c.cls = new byte[h * 256];
        IdentityHashMap<BlockState, Integer> ids = new IdentityHashMap<>();
        List<BlockState> list = new ArrayList<>();
        try (NoiseChunk nc = Boot.noiseChunk(settings, rs, cx, cz)) {
            DensityVolume vol = nc.volume();
            float[] dens = Boot.sample(rs, settings.noiseRouter().finalDensity(), vol);
            Aquifer aq = nc.aquifer();
            BlockState dflt = settings.defaultBlock();
            for (int z = 0; z < vol.sizeZ(); z++) {
                for (int x = 0; x < vol.sizeX(); x++) {
                    for (int y = vol.sizeY() - 1; y >= 0; y--) {
                        BlockState s = aq.computeSubstance(vol.blockX(x), vol.blockY(y), vol.blockZ(z), dens[vol.indexUnchecked(x, y, z)]);
                        int flag = aq.shouldScheduleFluidUpdate() ? 0x80 : 0;
                        if (s == null) {
                            s = dflt;
                        }
                        Integer id = ids.get(s);
                        if (id == null) {
                            id = list.size();
                            ids.put(s, id);
                            list.add(s);
                        }
                        c.cls[y + (x + z * 16) * h] = (byte) (id | flag);
                    }
                }
            }
        }
        c.table = ClassTable.ofPostBit(list.toArray(BlockState[]::new), AIR);
        return c;
    }

    // ----------------------------------------------------------------------------------- the gate
    static void checkCase(Case c, Counts kernel, Counts hostPublic, Counts hostFast, long[] refVec) throws Throwable {
        ChunkAccess game = newChunk(c.minY, c.height, c.cx, c.cz);
        gameFill(game, c);
        try (Native n = new Native(c); Native nr = new Native(c)) {
        if ((int) hCheck.invokeExact(n.params, 320L) != 0) {
            throw new IllegalStateException("dp_blocks_check refused the params of " + c.name);
        }
        int r = n.run(false);
        if (r != 0) {
            throw new IllegalStateException("kernel returned " + r + " for " + c.name);
        }
        compareKernel(game, c, n.outBuf, kernel, c.name);
        // the scalar reference on the same input must write the same used bytes
        nr.cls.copyFrom(n.cls);
        int rr = nr.run(true);
        refVec[0]++;
        if (rr != 0 || !sameOutput(n.outBuf, nr.outBuf, n.nsec)) {
            refVec[1]++;
            show("reference and vector kernel differ on " + c.name + " (ref status " + rr + ")");
        }
        ChunkAccess h1 = newChunk(c.minY, c.height, c.cx, c.cz);
        bulk.install(h1, c.table, n.outBuf, Mode.PUBLIC);
        compareChunks(game, h1, hostPublic, c.name + " PUBLIC");
        ChunkAccess h2 = newChunk(c.minY, c.height, c.cx, c.cz);
        bulk.install(h2, c.table, n.outBuf, Mode.FAST);
        compareChunks(game, h2, hostFast, c.name + " FAST");
        }
    }

    static double median(double[] v) {
        double[] s = v.clone();
        Arrays.sort(s);
        return s[s.length / 2];
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        init();
        buildPool();
        int nRandom = Integer.getInteger("gate.random", 2400);
        int nReal = Integer.getInteger("gate.real", 36);
        Boot.out("blocks gate: pool of " + pool.length + " states, " + nRandom + " random chunks, " + nReal + " real chunks per dimension, JVM " + Runtime.version());
        Counts kernel = new Counts("kernel (K)");
        Counts hostPublic = new Counts("host PUBLIC (H)");
        Counts hostFast = new Counts("host FAST (H)");
        long[] refVec = new long[2];
        SplittableRandom rnd = new SplittableRandom(20261115L);
        Map<String, Integer> byK = new HashMap<>();
        List<Case> keep = new ArrayList<>();
        long t0 = System.nanoTime();
        for (int i = 0; i < nRandom; i++) {
            Case c = randomCase(i, rnd);
            checkCase(c, kernel, hostPublic, hostFast, refVec);
            byK.merge(c.name, 1, Integer::sum);
            if (keep.size() < 64 && i % 37 == 0) {
                keep.add(c);
            }
        }
        long chunksRandom = nRandom;
        List<ResourceKey<NoiseGeneratorSettings>> keys;

        keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END);
        String[] names = { "overworld", "nether", "end" };
        List<Case> realKeep = new ArrayList<>();
        long chunksReal = 0;
        for (int d = 0; d < 3; d++) {
            long tr = System.nanoTime();
            for (int i = 0; i < nReal; i++) {
                Case c = realCase(keys.get(d), names[d], 20261115L + d, 7 * i - 100, 11 * i - 50 + d);
                checkCase(c, kernel, hostPublic, hostFast, refVec);
                chunksReal++;
                if (realKeep.size() < 24 && d == 0 && i % 2 == 0) {
                    realKeep.add(c);
                }
            }
            Boot.out(String.format("  real %s: %d chunks, %.1f s", names[d], nReal, (System.nanoTime() - tr) / 1e9));
        }
        Boot.out(String.format("chunks compared: %d random + %d real = %d, %.1f s", chunksRandom, chunksReal, chunksRandom + chunksReal, (System.nanoTime() - t0) / 1e9));
        // ----- the post_bit mode (terrain front): bit 7 of a class byte is that block's own fluid-update flag
        Counts pK = new Counts("post_bit kernel (K)");
        Counts pP = new Counts("post_bit PUBLIC (H)");
        Counts pF = new Counts("post_bit FAST (H)");
        long[] refVecP = new long[2];
        SplittableRandom rnd2 = new SplittableRandom(20261116L), pr = new SplittableRandom(777);
        long postRandom = 0, postReal = 0;
        for (int i = 0; i < nRandom; i++) {
            Case c = randomCase(i, rnd2);
            if (c.table.states.length > 127) {
                continue;
            }
            checkCase(postCase(c, pr), pK, pP, pF, refVecP);
            postRandom++;
        }
        for (int d = 0; d < 3; d++) {
            for (int i = 0; i < nReal; i++) {
                checkCase(realPostCase(keys.get(d), names[d], 20261115L + d, 7 * i - 100, 11 * i - 50 + d), pK, pP, pF, refVecP);
                postReal++;
            }
        }
        Boot.out("post_bit chunks compared: " + postRandom + " random + " + postReal + " real (doFill's per-block fluid-update flag) = " + (postRandom + postReal));
        Boot.out(pK.line());
        Boot.out(pP.line());
        Boot.out(pF.line());
        Boot.out("post_bit reference vs vector kernel, used output bytes: compared " + refVecP[0] + " chunks, different " + refVecP[1]);
        Boot.out(kernel.line());
        Boot.out(hostPublic.line());
        Boot.out(hostFast.line());
        Boot.out("reference vs vector kernel, used output bytes: compared " + refVec[0] + " chunks, different " + refVec[1]);
        // random cases by class count
        StringBuilder sb = new StringBuilder("random cases by classes:");
        byK.entrySet().stream().sorted(Map.Entry.comparingByKey()).limit(0).forEach(e -> { });
        int k1 = 0;
        int k24 = 0;
        int k516 = 0;
        int k17 = 0;
        for (Map.Entry<String, Integer> e : byK.entrySet()) {
            int k = Integer.parseInt(e.getKey().substring("random k=".length()));
            if (k == 1) {
                k1 += e.getValue();
            } else if (k <= 4) {
                k24 += e.getValue();
            } else if (k <= 16) {
                k516 += e.getValue();
            } else {
                k17 += e.getValue();
            }
        }
        Boot.out(sb.append(" k=1: ").append(k1).append(", k=2..4: ").append(k24).append(", k=5..16: ").append(k516).append(", k>=17: ").append(k17).toString());

        // ----- control: one flipped class byte, the game's chunk from the unflipped input, the kernel on the flipped input
        Counts ctl = new Counts("control (one byte flipped)");
        long ctlChunks = 0;
        long detected = 0;
        SplittableRandom cr = new SplittableRandom(99);
        List<Case> controls = new ArrayList<>(keep);
        controls.addAll(realKeep);
        for (Case c : controls) {
            ChunkAccess game = newChunk(c.minY, c.height, c.cx, c.cz);
            gameFill(game, c);
            Case f = new Case();
            f.name = c.name;
            f.minY = c.minY;
            f.height = c.height;
            f.table = c.table;
            f.cx = c.cx;
            f.cz = c.cz;
            f.cls = c.cls.clone();
            int at = cr.nextInt(f.cls.length);
            int old = f.cls[at] & 0xff;
            int nu = (old + 1 + cr.nextInt(Math.max(1, c.table.states.length - 1))) % c.table.states.length;
            if (nu == old) {
                continue;
            }
            f.cls[at] = (byte) nu;
            Native n = new Native(f);
            if (n.run(false) != 0) {
                throw new IllegalStateException("control kernel failed");
            }
            long before = 0;
            for (long b : ctl.bad) {
                before += b;
            }
            compareKernel(game, c, n.outBuf, ctl, "control");
            n.close();
            long after = 0;
            for (long b : ctl.bad) {
                after += b;
            }
            ctlChunks++;
            if (after > before) {
                detected++;
            }
        }
        Boot.out(ctl.line());
        Boot.out("control: " + ctlChunks + " chunks with one flipped class byte, reported different in " + detected + " (must equal " + ctlChunks + "; the line above is the gate's differences, expected nonzero)");

        // ----- the check and the error path
        Case nc = keep.get(0);
        int nclsCount = nc.table.states.length;
        int tried = 0;
        int refused = 0;
        int[][] mut = { { 0, 0x12345678 }, { 4, 2 }, { 8, 0 }, { 8, 255 }, { 8, 1000 }, { 12, 0 }, { 12, 17 }, { 12, 2048 }, { 16, 5 }, { 20, 200 }, { 20, nclsCount },
            { 24, 0x80 }, { 24, 0xff }, { 28, 2 }, { 32, 2 }, { 36, 1 }, { 60, 1 }, { 64 + 255, 1 }, { 64 + nclsCount, 1 }, { 64, 0x80 } };
        for (int[] m : mut) {
            if (m[0] == 64 + nclsCount && nclsCount >= 255) {
                continue;
            }
            try (Arena a = Arena.ofConfined()) {
                ByteBuffer pb = nc.table.params(nc.height, nc.minY);
                if (m[0] >= 64) {
                    pb.put(m[0], (byte) (pb.get(m[0]) | m[1]));
                } else {
                    pb.putInt(m[0], m[1]);
                }
                MemorySegment ps = a.allocate(320, 64);
                MemorySegment.copy(MemorySegment.ofBuffer(pb), 0, ps, 0, 320);
                tried++;
                if ((int) hCheck.invokeExact(ps, 320L) == -1) {
                    refused++;
                }
            }
        }
        int[][] pairMut = { { 28, 1, 32, 1 }, { 8, 128, 32, 1 }, { 8, 255, 32, 1 } };   // post_bit with schedule_fluid; post_bit with more than 127 classes
        for (int[] m : pairMut) {
            try (Arena a = Arena.ofConfined()) {
                ByteBuffer pb = nc.table.params(nc.height, nc.minY);
                pb.putInt(m[0], m[1]);
                pb.putInt(m[2], m[3]);
                MemorySegment ps = a.allocate(320, 64);
                MemorySegment.copy(MemorySegment.ofBuffer(pb), 0, ps, 0, 320);
                tried++;
                if ((int) hCheck.invokeExact(ps, 320L) == -1) {
                    refused++;
                }
            }
        }
        try (Arena a = Arena.ofConfined()) {
            ByteBuffer pb = nc.table.params(nc.height, nc.minY);
            MemorySegment ps = a.allocate(320, 64);
            MemorySegment.copy(MemorySegment.ofBuffer(pb), 0, ps, 0, 320);
            tried++;
            if ((int) hCheck.invokeExact(ps, 319L) == -1) {
                refused++;
            }
            int good = (int) hCheck.invokeExact(ps, 320L);
            Boot.out("check: " + tried + " corrupted params blocks, refused " + refused + " (must equal " + tried + "); the intact block returns " + good + " (must be 0)");
            if (refused != tried || good != 0) {
                throw new IllegalStateException("dp_blocks_check failed its negative tests");
            }
        }
        try (Native n = new Native(nc)) {
            n.cls.set(ValueLayout.JAVA_BYTE, 12345 % n.cls.byteSize(), (byte) nclsCount);
            int rv = n.run(false);
            int rr = n.run(true);
            Boot.out("class byte " + nclsCount + " (>= nclasses): vector kernel returns " + rv + ", reference returns " + rr + " (must be -2, -2)");
            if (rv != -2 || rr != -2) {
                throw new IllegalStateException("range error not reported");
            }
        }
        Boot.out("sections by the game's own palette (kind, bits): " + kindHist());

        // ----- timing
        int perRound = 200;
        int rounds = 5;
        List<Case> real = new ArrayList<>(realKeep);
        Boot.out("timing set: " + real.size() + " real overworld chunks, " + perRound * rounds + " chunks a variant, " + rounds + " interleaved rounds of " + perRound);
        String[] variants = { "game per-block (doFill order)", "kernel vector (host, clang -O2)", "kernel scalar reference", "kernel + install PUBLIC", "kernel + install FAST" };
        double[][] us = new double[variants.length][rounds];
        // warm up
        for (int w = 0; w < 2; w++) {
            for (Case c : real) {
                ChunkAccess ch = newChunk(c.minY, c.height, c.cx, c.cz);
                gameFill(ch, c);
                Native n = new Native(c);
                n.run(false);
                n.run(true);
                bulk.install(newChunk(c.minY, c.height, c.cx, c.cz), c.table, n.outBuf, Mode.PUBLIC);
                bulk.install(newChunk(c.minY, c.height, c.cx, c.cz), c.table, n.outBuf, Mode.FAST);
                n.close();
            }
        }
        Native[] nat = new Native[real.size()];
        for (int i = 0; i < nat.length; i++) {
            nat[i] = new Native(real.get(i));
            nat[i].run(false);
        }
        long sink = 0;
        for (int round = 0; round < rounds; round++) {
            for (int v = 0; v < variants.length; v++) {
                int vv = (v + round) % variants.length;
                ChunkAccess[] fresh = new ChunkAccess[perRound];
                if (vv == 0 || vv >= 3) {
                    for (int i = 0; i < perRound; i++) {
                        Case c = real.get(i % real.size());
                        fresh[i] = newChunk(c.minY, c.height, c.cx, c.cz);
                    }
                }
                long t = System.nanoTime();
                for (int i = 0; i < perRound; i++) {
                    int ci = i % real.size();
                    Case c = real.get(ci);
                    switch (vv) {
                        case 0 -> gameFill(fresh[i], c);
                        case 1 -> sink += nat[ci].run(false);
                        case 2 -> sink += nat[ci].run(true);
                        case 3 -> {
                            sink += nat[ci].run(false);
                            bulk.install(fresh[i], c.table, nat[ci].outBuf, Mode.PUBLIC);
                        }
                        default -> {
                            sink += nat[ci].run(false);
                            bulk.install(fresh[i], c.table, nat[ci].outBuf, Mode.FAST);
                        }
                    }
                }
                us[vv][round] = (System.nanoTime() - t) / 1e3 / perRound;
            }
        }
        for (int v = 0; v < variants.length; v++) {
            double[] x = us[v];
            double mn = Arrays.stream(x).min().orElse(0);
            double mx = Arrays.stream(x).max().orElse(0);
            Boot.out(String.format("  %-34s median %9.1f us a chunk   (min %.1f, max %.1f over %d rounds)", variants[v], median(x), mn, mx, rounds));
        }
        Boot.out("  sink " + sink + " (keeps the calls alive)");
        boolean ok = kernel.clean() && hostPublic.clean() && hostFast.clean() && refVec[1] == 0 && pK.clean() && pP.clean() && pF.clean() && refVecP[1] == 0 && postRandom > 0 && postReal > 0 && detected == ctlChunks && ctlChunks > 0;
        Boot.out(ok ? "blocks gate: PASS" : "blocks gate: FAIL");
        System.exit(ok ? 0 : 1);
    }
}
