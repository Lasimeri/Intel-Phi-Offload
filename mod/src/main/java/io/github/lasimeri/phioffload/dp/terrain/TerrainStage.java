package io.github.lasimeri.phioffload.dp.terrain;

import io.github.lasimeri.phioffload.dp.aquifer.AquiferTables;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections.ClassTable;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Path;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.PalettedContainerFactory;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;

/**
 * The whole tail of NoiseBasedChunkGenerator.doFill for one chunk, in one call: from the chunk's density floats to a filled chunk
 * (block sections, the four counters of each, both heightmaps, the post-processing positions). The kernel is
 * src/card/dp/terrain.c (aquifer kernel, then blocks kernel); this class builds its params block, calls it through the small
 * {@link Kernel} interface (today a host shared object through java.lang.foreign, later the card), and installs the result with
 * {@link BulkSections}. Plain Java, no mixins. Decode notes and every mismatch resolved: docs/fronts/terrain.md.
 *
 * Precondition (the kernels': a fresh chunk): the sections hold only the factory's default state, no heightmap exists and no
 * post-processing list exists, as right after the ProtoChunk constructor. On any non-zero status {@link #fill} has NOT touched the
 * chunk and the caller runs the game's own doFill for it.
 *
 * Private members of the game reached by reflection, complete list:
 *   - AquiferTables: the positional random factory's seeds (XoroshiroPositionalRandomFactory.seedLo / seedHi, or
 *     LegacyPositionalRandomFactory.seed), private long fields, read once a chunk (no accessor exists);
 *   - BulkSections in Mode.FAST only: LevelChunkSection.states (private final), nonEmptyBlockCount, fluidCount, tickingBlockCount,
 *     tickingFluidCount (private short); Mode.PUBLIC (the default here) reaches none.
 * This class itself reaches none: NoiseChunk.volume(), cachingSamplers(), NoiseGeneratorSettings.*, ChunkAccess.* are public.
 */
public final class TerrainStage {
    /** The kernel behind the stage: the host shared object today, the card's worker later. Addresses are native memory of the caller. */
    public interface Kernel {
        /** dp_terrain_check: 0 when the params block is safe to follow. */
        int check(MemorySegment params, long len);

        /** dp_aquifer_prepare on the aquifer part of the block (host-only stage: the per-cell fluid status); 0 on success. */
        int prepare(MemorySegment aquiferParams);

        /** dp_terrain_chunk: 0, or a negative status (-2 UNRESOLVED: a table entry out of range, the output is wrong). */
        int chunk(MemorySegment params, MemorySegment density, MemorySegment scratch, MemorySegment out);
    }

    /** The kernel from a host shared object (clang build of terrain.c, aquifer.c, aquifer_host.c, blocks.c). Needs --enable-native-access. */
    public static final class HostKernel implements Kernel {
        private final MethodHandle hCheck;
        private final MethodHandle hPrepare;
        private final MethodHandle hChunk;

        @SuppressWarnings("restricted")
        public HostKernel(Path lib) {
            Linker l = Linker.nativeLinker();
            SymbolLookup s = SymbolLookup.libraryLookup(lib, Arena.global());
            hCheck = l.downcallHandle(s.find("dp_terrain_check").orElseThrow(), FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.JAVA_LONG));
            hPrepare = l.downcallHandle(s.find("dp_aquifer_prepare").orElseThrow(), FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS));
            hChunk = l.downcallHandle(s.find("dp_terrain_chunk").orElseThrow(),
                FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        }

        @Override
        public int check(MemorySegment params, long len) {
            try {
                return (int) hCheck.invokeExact(params, len);
            } catch (Throwable t) {
                throw new IllegalStateException(t);
            }
        }

        @Override
        public int prepare(MemorySegment aquiferParams) {
            try {
                return (int) hPrepare.invokeExact(aquiferParams);
            } catch (Throwable t) {
                throw new IllegalStateException(t);
            }
        }

        @Override
        public int chunk(MemorySegment params, MemorySegment density, MemorySegment scratch, MemorySegment out) {
            try {
                return (int) hChunk.invokeExact(params, density, scratch, out);
            } catch (Throwable t) {
                throw new IllegalStateException(t);
            }
        }
    }

    public static final int OK = 0;
    /** The generator's classes are not the four of the kernel (an unknown fluid, a default block equal to a fluid): nothing was touched. */
    public static final int FALLBACK_UNSUPPORTED = 1;
    /** dp_terrain_check refused the params block (a layout bug, never data): nothing was touched. */
    public static final int FALLBACK_CHECK = 2;
    /** A block needed an aquifer table entry out of range (bit 6): nothing was touched. */
    public static final int FALLBACK_UNRESOLVED = 3;
    /** The kernel returned another error, or the per-cell stage failed: nothing was touched. */
    public static final int FALLBACK_KERNEL = 4;

    /** Indices of the stage clock: nanoseconds added to {@code clock[i]} when a clock array is passed to fill. */
    public static final int T_DENSITY = 0;
    public static final int T_TABLES = 1;
    public static final int T_ASSEMBLE = 2;
    public static final int T_PREPARE = 3;
    public static final int T_KERNEL = 4;
    public static final int T_INSTALL = 5;
    public static final int T_COUNT = 6;

    private static final int HEAD = 64;
    private static final int MAGIC = 0x314e5254;
    private static final int VERSION = 1;

    private final NoiseGeneratorSettings settings;
    private final RandomState randomState;
    private final Kernel kernel;
    private final BulkSections bulk;
    private final BulkSections.Mode mode;
    private final ClassTable table;
    private final int unsupported;

    /** Per calling thread: the native buffers, reused while the sizes stay the same. */
    private static final class Work {
        final Arena arena = Arena.ofAuto();
        MemorySegment params;
        MemorySegment density;
        MemorySegment scratch;
        MemorySegment out;
        ByteBuffer outBuf;

        void ensure(int paramsBytes, int height, int nsec) {
            if (params == null || params.byteSize() != paramsBytes) {
                params = arena.allocate(paramsBytes, 64);
            }
            long d = 4L * 256 * height;
            if (density == null || density.byteSize() != d) {
                density = arena.allocate(d, 64);
                scratch = arena.allocate(256L * height + 40960, 64);
            }
            long o = BulkSections.outBytes(nsec);
            if (out == null || out.byteSize() != o) {
                out = arena.allocate(o, 64);
                outBuf = out.asByteBuffer().order(ByteOrder.LITTLE_ENDIAN);
            }
        }
    }

    private final ThreadLocal<Work> work = ThreadLocal.withInitial(Work::new);

    /**
     * @param settings the generator's settings (default block, default fluid, sea level, aquifer config)
     * @param randomState the generator's RandomState (the aquifer's positional random factory)
     * @param factory the chunks' PalettedContainerFactory (its default state is the sections' initial state)
     * @param kernel where the kernel runs
     * @param mode how BulkSections makes the section objects (PUBLIC: no reflection)
     */
    public TerrainStage(NoiseGeneratorSettings settings, RandomState randomState, PalettedContainerFactory factory, Kernel kernel, BulkSections.Mode mode) {
        this(settings, randomState, factory, kernel, mode, defaultStates(settings));
    }

    /**
     * The four classes of the aquifer's byte: 0 the default block (the game's null), 1 the generator's AIR, 2 water, 3 lava. The states are the
     * game's own objects: the default fluid when it is water (a datapack may use another state of water: then the aquifer's class 2 is that
     * state, which AquiferTables maps by block), the blocks' default states otherwise.
     */
    public static BlockState[] defaultStates(NoiseGeneratorSettings settings) {
        BlockState water = settings.defaultFluid().is(Blocks.WATER) ? settings.defaultFluid() : Blocks.WATER.defaultBlockState();
        return new BlockState[] { settings.defaultBlock(), Blocks.AIR.defaultBlockState(), water, Blocks.LAVA.defaultBlockState() };
    }

    /** As above with the four class states given (the gate's control changes one entry of the class table this way). */
    public TerrainStage(NoiseGeneratorSettings settings, RandomState randomState, PalettedContainerFactory factory, Kernel kernel, BulkSections.Mode mode, BlockState[] states) {
        this.settings = settings;
        this.randomState = randomState;
        this.kernel = kernel;
        this.mode = mode;
        this.bulk = new BulkSections(factory);
        ClassTable t = null;
        int bad = OK;
        try {
            if (states.length != 4) {
                throw new IllegalArgumentException("the kernel has four classes");
            }
            t = ClassTable.ofPostBit(states, factory.defaultBlockState());
        } catch (IllegalArgumentException e) {
            bad = FALLBACK_UNSUPPORTED;
        }
        this.table = t;
        this.unsupported = bad;
    }

    /** The class table the stage built: [default block, AIR, water, lava]. Null when the settings are not supported. */
    public ClassTable classTable() {
        return table;
    }

    /**
     * The density floats exactly as doFill gets them: finalDensity through the NoiseChunk's caching samplers over its volume.
     * A fresh array of 16 x height x 16 floats, index y + (x + z * 16) * height.
     */
    public float[] densityOf(NoiseChunk noise) {
        DensityVolume vol = noise.volume();
        float[] d = new float[vol.size()];
        try (ScopedDensityBuffer buf = noise.cachingSamplers().get(settings.noiseRouter().finalDensity()).sampleVolume(vol)) {
            copy(buf, d);
        }
        return d;
    }

    private static void copy(DensityBuffer buf, float[] d) {
        for (int i = 0; i < d.length; i++) {
            d[i] = buf.get(i);
        }
    }

    /**
     * Fills a fresh chunk from the density floats of its NoiseChunk. Returns OK (0), or a FALLBACK_ status with the chunk untouched.
     *
     * @param noise the NoiseChunk of this chunk (its volume, the caching samplers of the aquifer)
     * @param chunk a fresh chunk of the same height and position
     * @param density 16 x height x 16 floats, index y + (x + z * 16) * height
     * @param clock null, or an array of T_COUNT longs that receives the nanoseconds of each stage added to it
     */
    public int fill(NoiseChunk noise, ChunkAccess chunk, float[] density, long[] clock) {
        if (unsupported != OK) {
            return unsupported;
        }
        DensityVolume vol = noise.volume();
        int height = vol.sizeY();
        int nsec = height / 16;
        if (vol.sizeX() != 16 || vol.sizeZ() != 16 || (height & 15) != 0 || height > 1024 || density.length != vol.size()
            || chunk.getSectionsCount() != nsec || chunk.getMinY() != vol.minBlockY()) {
            return FALLBACK_UNSUPPORTED;
        }
        long t0 = clock != null ? System.nanoTime() : 0;
        AquiferTables.Built built;
        try {
            built = AquiferTables.build(settings, randomState, noise);
        } catch (IllegalArgumentException e) {
            return FALLBACK_UNSUPPORTED;
        }
        long t1 = clock != null ? System.nanoTime() : 0;
        Work w = work.get();
        ByteBuffer aq = built.block();
        int aqLen = aq.limit();
        ByteBuffer bl = table.params(height, vol.minBlockY());
        int offBl = HEAD + aqLen;
        int total = offBl + BulkSections.PARAMS_BYTES;
        w.ensure(total, height, nsec);
        MemorySegment p = w.params;
        p.asSlice(0, HEAD).fill((byte) 0);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 0, MAGIC);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 4, VERSION);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 8, total);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 12, height);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 16, HEAD);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 20, aqLen);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 24, offBl);
        p.set(ValueLayout.JAVA_INT_UNALIGNED, 28, BulkSections.PARAMS_BYTES);
        MemorySegment.copy(MemorySegment.ofBuffer(aq), 0, p, HEAD, aqLen);
        MemorySegment.copy(MemorySegment.ofBuffer(bl), 0, p, offBl, BulkSections.PARAMS_BYTES);
        MemorySegment.copy(density, 0, w.density, ValueLayout.JAVA_FLOAT, 0, density.length);
        long t2 = clock != null ? System.nanoTime() : 0;
        if (kernel.check(p, total) != 0) {
            return FALLBACK_CHECK;
        }
        /* the params block was checked before the per-cell stage rewrites the cell arrays inside it (prepare writes only inside its own sections) */
        if (kernel.prepare(p.asSlice(HEAD, aqLen)) != 0) {
            return FALLBACK_KERNEL;
        }
        long t3 = clock != null ? System.nanoTime() : 0;
        int rc = kernel.chunk(p, w.density, w.scratch, w.out);
        long t4 = clock != null ? System.nanoTime() : 0;
        if (rc == -2) {
            return FALLBACK_UNRESOLVED;
        }
        if (rc != 0) {
            return FALLBACK_KERNEL;
        }
        bulk.install(chunk, table, w.outBuf, mode);
        if (clock != null) {
            long t5 = System.nanoTime();
            clock[T_TABLES] += t1 - t0;
            clock[T_ASSEMBLE] += t2 - t1;
            clock[T_PREPARE] += t3 - t2;
            clock[T_KERNEL] += t4 - t3;
            clock[T_INSTALL] += t5 - t4;
        }
        return OK;
    }
}
