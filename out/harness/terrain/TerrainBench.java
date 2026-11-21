import io.github.lasimeri.phioffload.dp.blocks.BulkSections.Mode;
import io.github.lasimeri.phioffload.dp.terrain.TerrainStage;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Holder;
import net.minecraft.core.SectionPos;
import net.minecraft.core.registries.Registries;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.ProtoChunk;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;

/**
 * Timing on the host (not the card): the game's doFill loop without the density evaluation (the density floats are given, the loop is
 * doFill's own sequence of Aquifer.computeSubstance, LevelChunkSection.setBlockState, Heightmap.update and markPosForPostProcessing)
 * against TerrainStage, split into its stages. N overworld chunks, R interleaved rounds (the order of the variants rotates each round),
 * fresh ProtoChunk and NoiseChunk for every call, built outside the timer. Args: libPath [chunks] [rounds] [seed].
 */
public final class TerrainBench {
    /** The terrain kernel in two calls with a clock on each: the aquifer kernel, then the blocks kernel, on the same scratch layout as dp_terrain_chunk. */
    static final class SplitKernel implements TerrainStage.Kernel {
        final TerrainStage.HostKernel host;
        final MethodHandle hAq;
        final MethodHandle hBl;
        long aqNs, blNs;

        @SuppressWarnings("restricted")
        SplitKernel(Path lib) {
            host = new TerrainStage.HostKernel(lib);
            Linker l = Linker.nativeLinker();
            SymbolLookup s = SymbolLookup.libraryLookup(lib, Arena.global());
            hAq = l.downcallHandle(s.find("dp_aquifer_chunk").orElseThrow(), FunctionDescriptor.ofVoid(ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
            hBl = l.downcallHandle(s.find("dp_blocks_chunk").orElseThrow(),
                FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        }

        @Override
        public int check(MemorySegment params, long len) {
            return host.check(params, len);
        }

        @Override
        public int prepare(MemorySegment aquiferParams) {
            return host.prepare(aquiferParams);
        }

        @Override
        public int chunk(MemorySegment params, MemorySegment density, MemorySegment scratch, MemorySegment out) {
            int height = params.get(ValueLayout.JAVA_INT_UNALIGNED, 12);
            int offAq = params.get(ValueLayout.JAVA_INT_UNALIGNED, 16);
            int offBl = params.get(ValueLayout.JAVA_INT_UNALIGNED, 24);
            try {
                long t0 = System.nanoTime();
                hAq.invokeExact(params.asSlice(offAq), density, scratch);
                long t1 = System.nanoTime();
                int rc = (int) hBl.invokeExact(params.asSlice(offBl), scratch, scratch.asSlice(256L * height), out);
                long t2 = System.nanoTime();
                aqNs += t1 - t0;
                blNs += t2 - t1;
                return rc;
            } catch (Throwable t) {
                throw new IllegalStateException(t);
            }
        }
    }

    /** doFill's per-block sequence, density given. */
    static void gameLoop(NoiseGeneratorSettings settings, NoiseChunk noise, ChunkAccess chunk, float[] d) {
        Heightmap of = chunk.getOrCreateHeightmapUnprimed(Heightmap.Types.OCEAN_FLOOR_WG);
        Heightmap ws = chunk.getOrCreateHeightmapUnprimed(Heightmap.Types.WORLD_SURFACE_WG);
        Aquifer aq = noise.aquifer();
        BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();
        DensityVolume vol = noise.volume();
        BlockState dflt = settings.defaultBlock();
        BlockState air = Blocks.AIR.defaultBlockState();
        for (int z = 0; z < vol.sizeZ(); z++) {
            int bz = vol.blockZ(z);
            for (int x = 0; x < vol.sizeX(); x++) {
                int bx = vol.blockX(x);
                for (int y = vol.sizeY() - 1; y >= 0; y--) {
                    int by = vol.blockY(y);
                    LevelChunkSection section = chunk.getSection(chunk.getSectionIndex(by));
                    BlockState s = aq.computeSubstance(bx, by, bz, (double) d[vol.indexUnchecked(x, y, z)]);
                    if (s == null) {
                        s = dflt;
                    }
                    if (s == air) {
                        continue;
                    }
                    section.setBlockState(x, SectionPos.sectionRelative(by), z, s, false);
                    of.update(x, by, z, s);
                    ws.update(x, by, z, s);
                    if (aq.shouldScheduleFluidUpdate() && !s.getFluidState().isEmpty()) {
                        pos.set(bx, by, bz);
                        chunk.markPosForPostProcessing(pos);
                    }
                }
            }
        }
    }

    static double median(double[] v) {
        double[] s = v.clone();
        Arrays.sort(s);
        return s[s.length / 2];
    }

    static String stat(double[] v) {
        double[] s = v.clone();
        Arrays.sort(s);
        return String.format("%9.1f   (%.1f to %.1f)", median(v), s[0], s[s.length - 1]);
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        TerrainGate.init();
        Path lib = Path.of(args[0]);
        int n = args.length > 1 ? Integer.parseInt(args[1]) : 200;
        int rounds = args.length > 2 ? Integer.parseInt(args[2]) : 5;
        long seed = args.length > 3 ? Long.parseLong(args[3]) : 20261115L;
        Holder<Biome> plains = Boot.lookup().lookupOrThrow(Registries.BIOME).getOrThrow(Biomes.PLAINS);
        TerrainGate.Rig rig = new TerrainGate.Rig(NoiseGeneratorSettings.OVERWORLD, seed, plains);
        TerrainStage.HostKernel hostK = new TerrainStage.HostKernel(lib);
        SplitKernel splitK = new SplitKernel(lib);
        TerrainStage stage = new TerrainStage(rig.settings, rig.state, TerrainGate.factory, hostK, Mode.PUBLIC);
        TerrainStage stageSplit = new TerrainStage(rig.settings, rig.state, TerrainGate.factory, splitK, Mode.PUBLIC);
        List<int[]> pos = TerrainGate.chunkList(n);
        while (pos.size() > n) {
            pos.remove(pos.size() - 1);
        }
        List<float[]> dens = new ArrayList<>();
        long copyNs = 0;
        for (int[] c : pos) {
            try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                dens.add(stage.densityOf(nc));
                /* the copy of the game's DensityBuffer into a float[]: three timed repetitions */
                DensityVolume vol = nc.volume();
                float[] tmp = new float[vol.size()];
                try (ScopedDensityBuffer buf = nc.cachingSamplers().get(rig.settings.noiseRouter().finalDensity()).sampleVolume(vol)) {
                    long t = System.nanoTime();
                    for (int r = 0; r < 3; r++) {
                        for (int i = 0; i < tmp.length; i++) {
                            tmp[i] = buf.get(i);
                        }
                    }
                    copyNs += (System.nanoTime() - t) / 3;
                }
            }
        }
        double copyUs = copyNs / 1000.0 / n;
        /* warm-up: every variant over 40 chunks, untimed */
        long[] clock = new long[TerrainStage.T_COUNT];
        for (int w = 0; w < 40; w++) {
            int[] c = pos.get(w % n);
            try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                gameLoop(rig.settings, nc, rig.fresh(c[0], c[1]), dens.get(w % n));
            }
            for (TerrainStage st : new TerrainStage[] { stage, stageSplit }) {
                try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                    if (st.fill(nc, rig.fresh(c[0], c[1]), dens.get(w % n), clock) != TerrainStage.OK) {
                        throw new IllegalStateException("fill failed in warm-up");
                    }
                }
            }
        }
        /* correctness line: the three variants on one chunk give one chunk */
        {
            int[] c = pos.get(3);
            ProtoChunk a = rig.fresh(c[0], c[1]);
            try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                gameLoop(rig.settings, nc, a, dens.get(3));
            }
            ProtoChunk b = rig.fresh(c[0], c[1]);
            try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                stage.fill(nc, b, dens.get(3), null);
            }
            ProtoChunk g = rig.gameChunk(c[0], c[1]);
            Boot.out("check before timing, chunk " + c[0] + " " + c[1] + ": game loop vs doFill differences " + TerrainGate.differences(g, a) + ", stage vs doFill differences " + TerrainGate.differences(g, b));
        }
        String[] vn = { "game loop", "stage (host kernel)", "stage (split kernel)" };
        double[][] total = new double[3][rounds];
        double[][] comp = new double[TerrainStage.T_COUNT + 2][rounds]; /* from the split run: tables, assemble, prepare, (combined kernel is in the host run), install, aquifer, blocks */
        double[][] compHost = new double[TerrainStage.T_COUNT][rounds];
        for (int r = 0; r < rounds; r++) {
            for (int k = 0; k < 3; k++) {
                int v = (r + k) % 3;
                long wall = 0;
                long[] ck = new long[TerrainStage.T_COUNT];
                splitK.aqNs = 0;
                splitK.blNs = 0;
                for (int i = 0; i < n; i++) {
                    int[] c = pos.get(i);
                    float[] d = dens.get(i);
                    ProtoChunk chunk = rig.fresh(c[0], c[1]);
                    try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                        long t0 = System.nanoTime();
                        if (v == 0) {
                            gameLoop(rig.settings, nc, chunk, d);
                        } else if ((v == 1 ? stage : stageSplit).fill(nc, chunk, d, ck) != TerrainStage.OK) {
                            throw new IllegalStateException("fill failed");
                        }
                        wall += System.nanoTime() - t0;
                    }
                }
                total[v][r] = wall / 1000.0 / n;
                if (v == 1) {
                    for (int j = 0; j < TerrainStage.T_COUNT; j++) {
                        compHost[j][r] = ck[j] / 1000.0 / n;
                    }
                }
                if (v == 2) {
                    for (int j = 0; j < TerrainStage.T_COUNT; j++) {
                        comp[j][r] = ck[j] / 1000.0 / n;
                    }
                    comp[TerrainStage.T_COUNT][r] = splitK.aqNs / 1000.0 / n;
                    comp[TerrainStage.T_COUNT + 1][r] = splitK.blNs / 1000.0 / n;
                }
            }
        }
        Boot.out("timing on the host (not the card): " + n + " overworld chunks, " + rounds + " interleaved rounds, microseconds a chunk, median (min to max)");
        Boot.out("  " + String.format("%-48s", "game doFill loop, density given") + stat(total[0]));
        Boot.out("  " + String.format("%-48s", "TerrainStage, one kernel call (dp_terrain_chunk)") + stat(total[1]));
        Boot.out("  " + String.format("%-48s", "  of which AquiferTables.build (Java sampling)") + stat(compHost[TerrainStage.T_TABLES]));
        Boot.out("  " + String.format("%-48s", "  of which params assembly + density copy in") + stat(compHost[TerrainStage.T_ASSEMBLE]));
        Boot.out("  " + String.format("%-48s", "  of which check + per-cell setup (prepare)") + stat(compHost[TerrainStage.T_PREPARE]));
        Boot.out("  " + String.format("%-48s", "  of which kernel (aquifer + blocks, one call)") + stat(compHost[TerrainStage.T_KERNEL]));
        Boot.out("  " + String.format("%-48s", "  of which BulkSections.install (PUBLIC)") + stat(compHost[TerrainStage.T_INSTALL]));
        Boot.out("  " + String.format("%-48s", "TerrainStage, kernel split in two calls") + stat(total[2]));
        Boot.out("  " + String.format("%-48s", "  of which aquifer kernel (dp_aquifer_chunk)") + stat(comp[TerrainStage.T_COUNT]));
        Boot.out("  " + String.format("%-48s", "  of which blocks kernel (dp_blocks_chunk)") + stat(comp[TerrainStage.T_COUNT + 1]));
        Boot.out("  " + String.format("%-48s", "  of which tables + assembly + prepare + install") + stat(sum(comp[TerrainStage.T_TABLES], comp[TerrainStage.T_ASSEMBLE], comp[TerrainStage.T_PREPARE], comp[TerrainStage.T_INSTALL])));
        Boot.out("  " + String.format("%-48s", "float[] copy out of the game's DensityBuffer") + String.format("%9.1f   (3 repetitions a chunk, one pass)", copyUs));
        double ratio = median(total[0]) / median(total[1]);
        Boot.out(String.format("ratio game loop / stage (host kernel): %.2f; stage plus the density copy: %.1f us, ratio %.2f", ratio, median(total[1]) + copyUs, median(total[0]) / (median(total[1]) + copyUs)));
        System.exit(0);
    }

    static double[] sum(double[]... parts) {
        double[] s = new double[parts[0].length];
        for (double[] p : parts) {
            for (int i = 0; i < s.length; i++) {
                s[i] += p[i];
            }
        }
        return s;
    }
}
