package io.github.lasimeri.phioffload.dp.blocks;

import com.mojang.serialization.DataResult;
import it.unimi.dsi.fastutil.shorts.ShortList;
import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.Optional;
import java.util.stream.LongStream;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.PalettedContainer;
import net.minecraft.world.level.chunk.PalettedContainerFactory;
import net.minecraft.world.level.chunk.PalettedContainerRO;
import net.minecraft.world.level.chunk.Strategy;
import net.minecraft.world.level.levelgen.Heightmap;

/**
 * Host side of the block-storage kernel (src/card/dp/blocks.c): from the kernel's output block and a table
 * from class to BlockState, installs in a fresh chunk what NoiseBasedChunkGenerator.doFill leaves after its
 * per-block setBlockState / Heightmap.update / markPosForPostProcessing calls: every section's
 * PalettedContainer and four counters, the raw data of OCEAN_FLOOR_WG and WORLD_SURFACE_WG, and the
 * post-processing lists. Plain Java, no mixins. The contract of "the same result" is docs/fronts/blocks.md
 * section 5.
 *
 * Precondition: the chunk is fresh (ProtoChunk right after construction: every section holds the
 * factory's default state alone, no heightmap exists, no post-processing list exists).
 *
 * Private members of the game this class reaches by reflection, and only in Mode.FAST:
 *   LevelChunkSection.states (final), nonEmptyBlockCount, fluidCount, tickingBlockCount, tickingFluidCount.
 * Mode.PUBLIC reaches none (it builds a new LevelChunkSection with the public constructor, which recounts the
 * four counters with one pass over the section's storage). Everything else used is public API:
 * PalettedContainer.unpack, PalettedContainerRO.PackedData, Strategy via PalettedContainerFactory.blockStatesStrategy,
 * ChunkAccess.getSections / setHeightmap / getPostProcessing / getOrCreateOffsetList, Heightmap.Types.isOpaque.
 */
public final class BulkSections {
    public static final int F_SKIP = 1;
    public static final int F_AIR = 2;
    public static final int F_FLUID = 4;
    public static final int F_TICK = 8;
    public static final int F_FTICK = 16;
    public static final int F_OF = 32;
    public static final int F_WS = 64;
    public static final int FOREIGN = 255;
    public static final int MAGIC = 0x314b4c42;
    public static final int VERSION = 1;
    public static final int PARAMS_BYTES = 320;
    public static final int MAX_CLASSES = 254;

    /** How the new section objects are made; see the class comment. */
    public enum Mode { PUBLIC, FAST }

    /** The class table of one fill: class index to BlockState, and the flags the kernel needs. */
    public static final class ClassTable {
        public final BlockState[] states;
        public final byte[] flags;
        public final BlockState init;
        public final int initClass;
        public final boolean scheduleFluid;
        /** true: bit 7 of a class byte is that block's own fluid-update flag (the aquifer's byte as it is), see blocks.h post_bit. */
        public final boolean postBit;

        private ClassTable(BlockState[] states, byte[] flags, BlockState init, int initClass, boolean scheduleFluid, boolean postBit) {
            this.states = states;
            this.flags = flags;
            this.init = init;
            this.initClass = initClass;
            this.scheduleFluid = scheduleFluid;
            this.postBit = postBit;
        }

        /**
         * @param states the distinct states of the fill (by identity, as the game's palettes compare); index = class byte
         * @param init the container's initial state (PalettedContainerFactory.defaultBlockState())
         * @param scheduleFluid Aquifer.shouldScheduleFluidUpdate()
         */
        public static ClassTable of(BlockState[] states, BlockState init, boolean scheduleFluid) {
            return of(states, init, scheduleFluid, false);
        }

        /**
         * The table for a class byte that carries the per-block fluid-update flag in bit 7 (the aquifer's output, src/card/dp/terrain.h):
         * the kernel's post_bit mode, at most 127 classes, no chunk-wide schedule flag.
         */
        public static ClassTable ofPostBit(BlockState[] states, BlockState init) {
            if (states.length > 127) {
                throw new IllegalArgumentException("classes: " + states.length);
            }
            return of(states, init, false, true);
        }

        private static ClassTable of(BlockState[] states, BlockState init, boolean scheduleFluid, boolean postBit) {
            if (states.length < 1 || states.length > MAX_CLASSES) {
                throw new IllegalArgumentException("classes: " + states.length);
            }
            byte[] flags = new byte[256];
            int initClass = FOREIGN;
            for (int i = 0; i < states.length; i++) {
                for (int j = 0; j < i; j++) {
                    if (states[i] == states[j]) {
                        throw new IllegalArgumentException("classes " + j + " and " + i + " are the same state");
                    }
                }
                if (states[i] == init) {
                    initClass = i;
                }
                flags[i] = (byte) flagsOf(states[i]);
            }
            return new ClassTable(states.clone(), flags, init, initClass, scheduleFluid, postBit);
        }

        /** The 320-byte params block of struct dp_blocks_params (little-endian). */
        public ByteBuffer params(int height, int minY) {
            ByteBuffer b = ByteBuffer.allocateDirect(PARAMS_BYTES).order(ByteOrder.LITTLE_ENDIAN);
            b.putInt(0, MAGIC);
            b.putInt(4, VERSION);
            b.putInt(8, states.length);
            b.putInt(12, height);
            b.putInt(16, minY);
            b.putInt(20, initClass);
            b.putInt(24, initClass == FOREIGN ? flagsOf(init) : flags[initClass] & 0xff);
            b.putInt(28, scheduleFluid ? 1 : 0);
            b.putInt(32, postBit ? 1 : 0);
            for (int i = 0; i < 256; i++) {
                b.put(64 + i, flags[i]);
            }
            return b;
        }
    }

    /** The flags of one state, from the game's own predicates. */
    public static int flagsOf(BlockState s) {
        int f = 0;
        if (s == Blocks.AIR.defaultBlockState()) {
            f |= F_SKIP;
        }
        if (s.isAir()) {
            f |= F_AIR;
        }
        if (!s.getFluidState().isEmpty()) {
            f |= F_FLUID;
            if (s.getFluidState().isRandomlyTicking()) {
                f |= F_FTICK;
            }
        }
        if (s.isRandomlyTicking()) {
            f |= F_TICK;
        }
        if (Heightmap.Types.OCEAN_FLOOR_WG.isOpaque().test(s)) {
            f |= F_OF;
        }
        if (Heightmap.Types.WORLD_SURFACE_WG.isOpaque().test(s)) {
            f |= F_WS;
        }
        return f;
    }

    // layout of the output block, mirrored from blocks.h
    private static long align(long n) {
        return (n + 63) & ~63L;
    }

    public static long palOff(int nsec) {
        return align(64 + 32L * nsec);
    }

    public static long longsOff(int nsec) {
        return palOff(nsec) + align(256L * nsec);
    }

    public static long postOff(int nsec) {
        return longsOff(nsec) + 4096L * nsec;
    }

    public static long hmOff(int nsec) {
        return postOff(nsec) + 8192L * nsec;
    }

    public static long outBytes(int nsec) {
        return hmOff(nsec) + 1024;
    }

    private static final Field STATES = field("states");
    private static final Field NON_EMPTY = field("nonEmptyBlockCount");
    private static final Field FLUID = field("fluidCount");
    private static final Field TICKING = field("tickingBlockCount");
    private static final Field TICKING_FLUID = field("tickingFluidCount");

    private static Field field(String name) {
        try {
            Field f = LevelChunkSection.class.getDeclaredField(name);
            f.setAccessible(true);
            return f;
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    private final Strategy<BlockState> strategy;

    public BulkSections(PalettedContainerFactory factory) {
        this.strategy = factory.blockStatesStrategy();
    }

    /** Installs the kernel's result in a fresh chunk. out is the whole output block, little-endian, position 0 at its header. */
    public void install(ChunkAccess chunk, ClassTable table, ByteBuffer out, Mode mode) {
        ByteBuffer o = out.duplicate().order(ByteOrder.LITTLE_ENDIAN);
        if (o.getInt(0) != MAGIC) {
            throw new IllegalArgumentException("not a blocks output");
        }
        int nsec = o.getInt(4);
        if (nsec != chunk.getSectionsCount()) {
            throw new IllegalArgumentException("sections: kernel " + nsec + ", chunk " + chunk.getSectionsCount());
        }
        LevelChunkSection[] sections = chunk.getSections();
        long pal = palOff(nsec);
        long lon = longsOff(nsec);
        long post = postOff(nsec);
        for (int s = 0; s < nsec; s++) {
            int rec = 64 + 32 * s;
            int bits = o.getInt(rec + 4);
            int npal = o.getInt(rec + 8);
            int nlongs = o.getInt(rec + 12);
            List<BlockState> entries = new ArrayList<>(npal);
            for (int i = 0; i < npal; i++) {
                int c = o.get((int) (pal + 256L * s + i)) & 0xff;
                entries.add(c == FOREIGN ? table.init : table.states[c]);
            }
            Optional<LongStream> storage = Optional.empty();
            if (nlongs != 0) {
                long[] data = new long[nlongs];
                int at = (int) (lon + 4096L * s);
                for (int i = 0; i < nlongs; i++) {
                    data[i] = o.getLong(at + 8 * i);
                }
                storage = Optional.of(LongStream.of(data));
            }
            final int sec = s;
            DataResult<PalettedContainer<BlockState>> r = PalettedContainer.unpack(strategy, new PalettedContainerRO.PackedData<>(entries, storage));
            PalettedContainer<BlockState> states = r.getOrThrow(m -> new IllegalStateException("section " + sec + ": " + m));
            if (states.bitsPerEntry() != bits) {
                throw new IllegalStateException("section " + s + ": the game's container has " + states.bitsPerEntry() + " bits, the kernel " + bits);
            }
            LevelChunkSection old = sections[s];
            short ne = o.getShort(rec + 16);
            short fl = o.getShort(rec + 18);
            short tk = o.getShort(rec + 20);
            short tf = o.getShort(rec + 22);
            if (mode == Mode.PUBLIC) {
                sections[s] = new LevelChunkSection(states, old.getBiomes());
            } else {
                try {
                    STATES.set(old, states);
                    NON_EMPTY.setShort(old, ne);
                    FLUID.setShort(old, fl);
                    TICKING.setShort(old, tk);
                    TICKING_FLUID.setShort(old, tf);
                } catch (IllegalAccessException e) {
                    throw new IllegalStateException(e);
                }
            }
            int npost = o.getInt(rec + 24);
            if (npost > 0) {
                ShortList list = ChunkAccess.getOrCreateOffsetList(chunk.getPostProcessing(), s);
                int at = (int) (post + 8192L * s);
                for (int i = 0; i < npost; i++) {
                    list.add(o.getShort(at + 2 * i));
                }
            }
        }
        int hmLongs = o.getInt(12);
        long hm = hmOff(nsec);
        Heightmap.Types[] types = { Heightmap.Types.OCEAN_FLOOR_WG, Heightmap.Types.WORLD_SURFACE_WG };
        for (int m = 0; m < 2; m++) {
            long[] data = new long[hmLongs];
            int at = (int) (hm + 512L * m);
            for (int i = 0; i < hmLongs; i++) {
                data[i] = o.getLong(at + 8 * i);
            }
            chunk.setHeightmap(types[m], data);
        }
    }
}
