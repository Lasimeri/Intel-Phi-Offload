import io.github.lasimeri.phioffload.dp.blocks.BulkSections.Mode;
import io.github.lasimeri.phioffload.dp.terrain.TerrainStage;
import it.unimi.dsi.fastutil.shorts.ShortList;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import net.minecraft.core.Holder;
import net.minecraft.core.HolderLookup;
import net.minecraft.core.IdMapper;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.util.BitStorage;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.LevelHeightAccessor;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.biome.FixedBiomeSource;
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
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;

/**
 * Gate of the terrain front: for every preset, one ProtoChunk filled by the game's own private NoiseBasedChunkGenerator.doFill
 * (reflection) and one filled by TerrainStage from the density floats of its own NoiseChunk (both modes of BulkSections: PUBLIC and FAST),
 * compared on: the block state at every position, the four counters of every section, the palette class, entries, bit width and packed longs
 * of every section, the raw data of both heightmaps, and the post-processing list of every section. Controls: one density float pushed across
 * zero, one class-table entry changed, each must be reported. Args: libPath [chunksPerPreset] [seed].
 */
public final class TerrainGate {
    static PalettedContainerFactory factory;
    static Field dataField, fNonEmpty, fFluid, fTicking, fTickingFluid;
    static Method palOf, storOf;

    static final String[] CMP = { "positions (a)", "counters (b)", "palette kind", "palette entries", "bit width", "packed longs", "heightmaps (c)", "post-processing lists (e)" };

    /** Compared and different, per quantity, for one preset and one install mode. */
    static final class Counts {
        final long[] cmp = new long[CMP.length];
        final long[] bad = new long[CMP.length];
        long marksGame, marksStage, fallbacks, chunks;

        boolean clean() {
            for (long b : bad) {
                if (b != 0) {
                    return false;
                }
            }
            return fallbacks == 0 && marksGame == marksStage;
        }

        long total() {
            long t = 0;
            for (long b : bad) {
                t += b;
            }
            return t;
        }

        String line() {
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < CMP.length; i++) {
                sb.append(String.format("%s %,d/%,d; ", CMP[i], cmp[i], bad[i]));
            }
            return sb.append(String.format("positions marked for post-processing: game %,d, stage %,d; fallbacks %d", marksGame, marksStage, fallbacks)).toString();
        }
    }

    static int shown;

    static void show(String msg) {
        if (shown++ < 60) {
            Boot.out("  MISMATCH " + msg);
        }
    }

    static void init() throws Exception {
        HolderLookup.Provider lk = Boot.lookup();
        Tags.bindBlockTags();
        HolderLookup.RegistryLookup<Biome> biomes = lk.lookupOrThrow(Registries.BIOME);
        IdMapper<Holder<Biome>> ids = new IdMapper<>();
        biomes.listElements().forEach(ids::add);
        Holder<Biome> plains = biomes.getOrThrow(Biomes.PLAINS);
        factory = new PalettedContainerFactory(Strategy.createForBlockStates(Block.BLOCK_STATE_REGISTRY), Blocks.AIR.defaultBlockState(), null, Strategy.createForBiomes(ids), plains, null);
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
    }

    @SuppressWarnings("unchecked")
    static Palette<BlockState> palette(PalettedContainer<BlockState> pc) throws Exception {
        return (Palette<BlockState>) palOf.invoke(dataField.get(pc));
    }

    static BitStorage storage(PalettedContainer<BlockState> pc) throws Exception {
        return (BitStorage) storOf.invoke(dataField.get(pc));
    }

    static int[] counters(LevelChunkSection s) throws Exception {
        return new int[] { fNonEmpty.getShort(s), fFluid.getShort(s), fTicking.getShort(s), fTickingFluid.getShort(s) };
    }

    /** Everything the task names, game against other; returns the number of differences found (all quantities). */
    static void compare(ChunkAccess game, ChunkAccess other, Counts k, String tag) throws Exception {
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
                show(tag + " section " + s + " positions " + badA);
            }
            int[] cg = counters(g);
            int[] co = counters(o);
            for (int i = 0; i < 4; i++) {
                k.cmp[1]++;
                if (cg[i] != co[i]) {
                    k.bad[1]++;
                    show(tag + " section " + s + " counter " + i + " game " + cg[i] + " other " + co[i]);
                }
            }
            PalettedContainer<BlockState> pg = g.getStates();
            PalettedContainer<BlockState> po = o.getStates();
            Palette<BlockState> palG = palette(pg), palO = palette(po);
            k.cmp[2]++;
            if (palG.getClass() != palO.getClass()) {
                k.bad[2]++;
                show(tag + " section " + s + " palette kind " + palG.getClass().getSimpleName() + " vs " + palO.getClass().getSimpleName());
            }
            k.cmp[3]++;
            boolean same = palG.getSize() == palO.getSize();
            for (int i = 0; same && i < palG.getSize(); i++) {
                same = palG.valueFor(i) == palO.valueFor(i);
            }
            if (!same) {
                k.bad[3]++;
                show(tag + " section " + s + " palette entries");
            }
            k.cmp[4]++;
            if (storage(pg).getBits() != storage(po).getBits()) {
                k.bad[4]++;
                show(tag + " section " + s + " bits " + storage(pg).getBits() + " vs " + storage(po).getBits());
            }
            k.cmp[5]++;
            if (!Arrays.equals(storage(pg).getRaw(), storage(po).getRaw())) {
                k.bad[5]++;
                show(tag + " section " + s + " packed longs");
            }
        }
        for (Heightmap.Types t : new Heightmap.Types[] { Heightmap.Types.OCEAN_FLOOR_WG, Heightmap.Types.WORLD_SURFACE_WG }) {
            k.cmp[6]++;
            if (!Arrays.equals(game.getOrCreateHeightmapUnprimed(t).getRawData(), other.getOrCreateHeightmapUnprimed(t).getRawData())) {
                k.bad[6]++;
                show(tag + " heightmap " + t);
            }
        }
        ShortList[] pgl = game.getPostProcessing();
        ShortList[] pol = other.getPostProcessing();
        for (int s = 0; s < nsec; s++) {
            k.cmp[7]++;
            ShortList a = pgl[s];
            ShortList b = pol[s];
            k.marksGame += a == null ? 0 : a.size();
            k.marksStage += b == null ? 0 : b.size();
            if (!(a == null ? b == null : b != null && a.equals(b))) {
                k.bad[7]++;
                show(tag + " section " + s + " post-processing " + (a == null ? "null" : a.size()) + " vs " + (b == null ? "null" : b.size()));
            }
        }
        k.chunks++;
    }

    /** Differences of every quantity between two chunks, as a single number (for the controls). */
    static long differences(ChunkAccess a, ChunkAccess b) throws Exception {
        Counts c = new Counts();
        int saved = shown;
        shown = 1000;
        compare(a, b, c, "control");
        shown = saved;
        return c.total() + Math.abs(c.marksGame - c.marksStage);
    }

    static final class Rig {
        final NoiseGeneratorSettings settings;
        final RandomState state;
        final NoiseBasedChunkGenerator generator;
        final LevelHeightAccessor accessor;
        final Method doFill;

        Rig(ResourceKey<NoiseGeneratorSettings> key, long seed, Holder<Biome> plains) throws Exception {
            Holder<NoiseGeneratorSettings> holder = Boot.lookup().lookupOrThrow(Registries.NOISE_SETTINGS).getOrThrow(key);
            settings = holder.value();
            state = Boot.randomState(settings, seed);
            generator = new NoiseBasedChunkGenerator(new FixedBiomeSource(plains), holder);
            accessor = LevelHeightAccessor.create(settings.noiseSettings().minY(), settings.noiseSettings().height());
            doFill = NoiseBasedChunkGenerator.class.getDeclaredMethod("doFill", NoiseChunk.class, ChunkAccess.class);
            doFill.setAccessible(true);
        }

        ProtoChunk fresh(int cx, int cz) {
            return new ProtoChunk(new ChunkPos(cx, cz), UpgradeData.EMPTY, accessor, factory, null);
        }

        /** The game's own doFill on a fresh chunk. */
        ProtoChunk gameChunk(int cx, int cz) throws Exception {
            ProtoChunk c = fresh(cx, cz);
            try (NoiseChunk n = Boot.noiseChunk(settings, state, cx, cz)) {
                doFill.invoke(generator, n, c);
            }
            return c;
        }
    }

    record Content(boolean ocean, boolean mountain, boolean cave, boolean fluid) {}

    static Content classify(ChunkAccess game, int minY) {
        int deep = 0, high = 0;
        long caves = 0, fluid = 0;
        for (int z = 0; z < 16; z++) {
            for (int x = 0; x < 16; x++) {
                int of = game.getHeight(Heightmap.Types.OCEAN_FLOOR_WG, x, z);
                int ws = game.getHeight(Heightmap.Types.WORLD_SURFACE_WG, x, z);
                if (ws - of >= 4) {
                    deep++;
                }
                if (of >= 140) {
                    high++;
                }
                for (int y = minY; y < of - 8; y += 3) {
                    LevelChunkSection s = game.getSection(game.getSectionIndex(y));
                    BlockState b = s.getBlockState(x, y & 15, z);
                    if (b.isAir()) {
                        caves++;
                    } else if (!b.getFluidState().isEmpty()) {
                        fluid++;
                    }
                }
            }
        }
        return new Content(deep >= 128, high >= 16, caves >= 400, fluid > 0 || deep > 0);
    }

    static List<int[]> chunkList(int total) {
        List<int[]> l = new ArrayList<>();
        long s = 0x9E3779B97F4A7C15L;
        int nearN = Math.min(64, total / 4);
        for (int i = 0; i < nearN; i++) {
            l.add(new int[] { (i % 8) - 4, (i / 8) - 4 });
        }
        int[][] plan = { { 40, 100, 100 }, { 50, 1000, 1800000 }, { 40, 60000, 60000 }, { 0, 0, 0 } };
        for (int q = 0; q < plan.length; q++) {
            int want = q == 3 ? total - l.size() : Math.min(plan[q][0] * total / 240, total - l.size());
            for (int i = 0; i < want; i++) {
                s = s * 6364136223846793005L + 1442695040888963407L;
                long r1 = (s >>> 33), r2 = (s >>> 11) & 0x7FFFFFFFL;
                int range = q == 3 ? 1800000 : plan[q][2];
                int lo = q == 1 ? plan[q][1] : 0;
                int cx = (int) (lo + r1 % (range - lo + 1)), cz = (int) (lo + r2 % (range - lo + 1));
                if (q == 1 || q == 3) {
                    if ((r1 & 1) == 1) {
                        cx = -cx;
                    }
                    if ((r2 & 1) == 1) {
                        cz = -cz;
                    }
                } else if (q == 2) {
                    cx = -1 - cx;
                    cz = -1 - cz;
                } else {
                    cx -= range / 2;
                    cz -= range / 2;
                }
                l.add(new int[] { cx, cz });
            }
        }
        return l;
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        init();
        TerrainStage.Kernel kernel = new TerrainStage.HostKernel(Path.of(args[0]));
        int perPreset = args.length > 1 ? Integer.parseInt(args[1]) : 200;
        long seed = args.length > 2 ? Long.parseLong(args[2]) : 20261115L;
        String[] names = { "overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands" };
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES, NoiseGeneratorSettings.AMPLIFIED,
            NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        Holder<Biome> plains = Boot.lookup().lookupOrThrow(Registries.BIOME).getOrThrow(Biomes.PLAINS);
        Boot.out("terrain gate: seed " + seed + ", at least " + perPreset + " chunks a preset, library " + args[0] + ", JVM " + Runtime.version());
        boolean all = true;
        long grandChunks = 0, grandPositions = 0;
        for (int k = 0; k < names.length; k++) {
            Rig rig = new Rig(keys.get(k), seed, plains);
            TerrainStage pub = new TerrainStage(rig.settings, rig.state, factory, kernel, Mode.PUBLIC);
            TerrainStage fast = new TerrainStage(rig.settings, rig.state, factory, kernel, Mode.FAST);
            Counts cPub = new Counts(), cFast = new Counts();
            int minY = rig.settings.noiseSettings().minY();
            long t0 = System.nanoTime();
            int nOcean = 0, nMountain = 0, nCave = 0, nFluid = 0, done = 0;
            List<int[]> ctlCand = new ArrayList<>();
            List<int[]> chunks = new ArrayList<>(chunkList(perPreset));
            boolean overworldLike = k < 3;
            for (int ci = 0; ci < chunks.size(); ci++) {
                int[] c = chunks.get(ci);
                ProtoChunk game = rig.gameChunk(c[0], c[1]);
                for (int m = 0; m < 2; m++) {
                    TerrainStage st = m == 0 ? pub : fast;
                    ProtoChunk other = rig.fresh(c[0], c[1]);
                    try (NoiseChunk n = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                        float[] d = st.densityOf(n);
                        int rc = st.fill(n, other, d, null);
                        if (rc != TerrainStage.OK) {
                            (m == 0 ? cPub : cFast).fallbacks++;
                            show((m == 0 ? "PUBLIC " : "FAST ") + names[k] + " chunk " + c[0] + " " + c[1] + " fallback status " + rc);
                            continue;
                        }
                    }
                    compare(game, other, m == 0 ? cPub : cFast, (m == 0 ? "PUBLIC " : "FAST ") + names[k] + " chunk " + c[0] + " " + c[1]);
                }
                Content ct = classify(game, minY);
                nOcean += ct.ocean() ? 1 : 0;
                nMountain += ct.mountain() ? 1 : 0;
                nCave += ct.cave() ? 1 : 0;
                nFluid += ct.fluid() ? 1 : 0;
                if (ct.fluid() && ctlCand.size() < 6) {
                    ctlCand.add(c);
                }
                done++;
                /* coverage: an overworld-like preset keeps drawing chunks until it has 10 oceans, 10 mountains and 10 cave chunks (bounded) */
                if (ci == chunks.size() - 1 && overworldLike && chunks.size() < perPreset + 2500 && (nOcean < 10 || nMountain < 10 || nCave < 10)) {
                    long s = 0x51ED270B0AF3C7D1L * (chunks.size() + 1);
                    for (int e = 0; e < 40; e++) {
                        s = s * 6364136223846793005L + 1442695040888963407L;
                        chunks.add(new int[] { (int) (s >> 40) % 3000, (int) (s >> 16) % 3000 });
                    }
                }
            }
            if (ctlCand.isEmpty()) {
                ctlCand.add(chunks.get(0));
            }
            long ms = (System.nanoTime() - t0) / 1_000_000L;
            boolean pass = cPub.clean() && cFast.clean() && done >= perPreset;
            grandChunks += done;
            grandPositions += cPub.cmp[0] + cFast.cmp[0];
            Boot.out(String.format("%-17s chunks %d (oceans %d, mountains %d, cave-rich %d, with fluid %d); %d ms; %s", names[k], done, nOcean, nMountain, nCave, nFluid, ms, pass ? "PASS" : "FAIL"));
            Boot.out("  PUBLIC: " + cPub.line());
            Boot.out("  FAST:   " + cFast.line());
            all &= pass;
            all &= controls(names[k], rig, pub, ctlCand, kernel, seed);
        }
        Boot.out("totals: " + grandChunks + " chunks (each filled by the game and by the stage in both modes), " + grandPositions + " block positions compared");
        Boot.out(all ? "terrain gate: PASS" : "terrain gate: FAIL");
        System.exit(all ? 0 : 1);
    }

    /**
     * Controls. (1) one density float pushed across zero: the stage's chunk from the perturbed floats must differ from the game's chunk.
     * (2) one class-table entry changed (the default block to dirt, then AIR to cave air): the stage's chunk must differ from the game's.
     * A control "acted" when its stage chunk differs from the unperturbed stage chunk; it must then be reported against the game's chunk
     * (the same count: the unperturbed stage chunk equals the game's). The gate fails when a control acted and was not reported, or when no
     * candidate chunk lets a control act.
     */
    static boolean controls(String name, Rig rig, TerrainStage base, List<int[]> cands, TerrainStage.Kernel kernel, long seed) throws Throwable {
        boolean ok = true;
        String r1 = "none", r2a = "none", r2b = "none";
        long d1 = 0, d2a = 0, d2b = 0;
        boolean got1 = false, got2a = false, got2b = false;
        for (int[] c : cands) {
            if (got1 && got2a && got2b) {
                break;
            }
            ProtoChunk game = rig.gameChunk(c[0], c[1]);
            ProtoChunk clean = rig.fresh(c[0], c[1]);
            float[] d;
            try (NoiseChunk n = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                d = base.densityOf(n);
                if (base.fill(n, clean, d, null) != TerrainStage.OK) {
                    return false;
                }
            }
            if (!got1) {
                /* a solid block with air or fluid directly below it, then any block: pushed across zero */
                for (int pass = 0; pass < 2 && !got1; pass++) {
                    int tries = 0;
                    for (int i = 1; i < d.length && !got1 && tries < 120; i++) {
                        boolean pick = pass == 0 ? (d[i] > 0.0f && d[i - 1] <= 0.0f) : (i % 997 == 0);
                        if (!pick) {
                            continue;
                        }
                        tries++;
                        float old = d[i];
                        d[i] = old > 0.0f ? -1.0f : 1.0f;
                        ProtoChunk p = rig.fresh(c[0], c[1]);
                        try (NoiseChunk n = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                            if (base.fill(n, p, d, null) != TerrainStage.OK) {
                                return false;
                            }
                        }
                        d[i] = old;
                        long acted = differences(clean, p);
                        if (acted > 0) {
                            d1 = differences(game, p);
                            got1 = true;
                            r1 = "density float " + i + " of chunk " + c[0] + " " + c[1] + " " + old + " -> " + (old > 0.0f ? -1.0f : 1.0f);
                            if (d1 == 0) {
                                ok = false;
                            }
                        }
                    }
                }
            }
            for (int v = 0; v < 2; v++) {
                if ((v == 0 ? got2a : got2b)) {
                    continue;
                }
                BlockState[] st = TerrainStage.defaultStates(rig.settings);
                String what;
                if (v == 0) {
                    st[0] = st[0] == Blocks.DIRT.defaultBlockState() ? Blocks.COBBLESTONE.defaultBlockState() : Blocks.DIRT.defaultBlockState();
                    what = "class 0 (default block) -> " + st[0];
                } else {
                    st[1] = Blocks.CAVE_AIR.defaultBlockState();
                    what = "class 1 (AIR) -> cave air";
                }
                TerrainStage mod = new TerrainStage(rig.settings, rig.state, factory, kernel, Mode.PUBLIC, st);
                ProtoChunk p = rig.fresh(c[0], c[1]);
                try (NoiseChunk n = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                    if (mod.fill(n, p, d, null) != TerrainStage.OK) {
                        return false;
                    }
                }
                long acted = differences(clean, p);
                if (acted > 0) {
                    long rep = differences(game, p);
                    if (v == 0) {
                        got2a = true;
                        d2a = rep;
                        r2a = what + ", chunk " + c[0] + " " + c[1];
                    } else {
                        got2b = true;
                        d2b = rep;
                        r2b = what + ", chunk " + c[0] + " " + c[1];
                    }
                    if (rep == 0) {
                        ok = false;
                    }
                }
            }
        }
        ok &= got1 && got2a && got2b;
        Boot.out("  control (" + name + "): " + r1 + " -> " + d1 + " differences reported; " + r2a + " -> " + d2a + "; " + r2b + " -> " + d2b + "; " + (ok ? "REPORTED" : "NOT REPORTED"));
        return ok;
    }
}
