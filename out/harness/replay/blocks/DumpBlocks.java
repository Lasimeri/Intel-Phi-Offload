import io.github.lasimeri.phioffload.dp.blocks.BulkSections;
import it.unimi.dsi.fastutil.shorts.ShortList;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.SplittableRandom;
import net.minecraft.resources.ResourceKey;
import net.minecraft.util.Mth;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.Palette;
import net.minecraft.world.level.chunk.PalettedContainer;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;

/**
 * Writes out/harness/replay/blocks/cases.bin: the cases of the blocks gate (GateBlocks.java: its state pool, its random chunk builder with
 * the class-count and dimension spread, its real chunks from the game's aquifer, its doFill loop gameFill on a fresh ProtoChunk) with the game's
 * answer in the kernel's output layout (what GateBlocks.compareKernel reads back), for replay_blocks.c.
 * Kernels: 1 dp_blocks_chunk, 2 dp_blocks_chunk_ref (every fifth case of 1 again), 3 dp_blocks_check on corrupted params (the gate's 19 mutations,
 * a truncated length, and the intact block), and the class-byte error path of kernel 1 (status -2).
 * Args: output path, libblocks.so (only to let GateBlocks.init() bind its handles; no kernel is called here) [random cases=44] [real chunks per dimension=5].
 */
public final class DumpBlocks {
    static final String[] KIND = {"SingleValuePalette", "LinearPalette", "HashMapPalette"};

    static byte[] params(GateBlocks.Case c) {
        ByteBuffer pb = c.table.params(c.height, c.minY);
        byte[] b = new byte[pb.capacity()];
        pb.get(0, b);
        return b;
    }

    /** the output block the game's chunk implies, in the kernel's layout (docs of blocks.h); the unused regions are zero. */
    static byte[] expected(ChunkAccess game, GateBlocks.Case c) throws Exception {
        int nsec = c.height / 16;
        ByteBuffer o = ByteBuffer.allocate((int) BulkSections.outBytes(nsec)).order(ByteOrder.LITTLE_ENDIAN);
        IdentityHashMap<BlockState, Integer> cls = new IdentityHashMap<>();
        for (int i = 0; i < c.table.states.length; i++) {
            cls.put(c.table.states[i], i);
        }
        long pal = BulkSections.palOff(nsec), lon = BulkSections.longsOff(nsec), post = BulkSections.postOff(nsec), hm = BulkSections.hmOff(nsec);
        long[] hm0 = game.getOrCreateHeightmapUnprimed(Heightmap.Types.OCEAN_FLOOR_WG).getRawData();
        long[] hm1 = game.getOrCreateHeightmapUnprimed(Heightmap.Types.WORLD_SURFACE_WG).getRawData();
        o.putInt(0, BulkSections.MAGIC).putInt(4, nsec).putInt(8, Mth.ceillog2(c.height + 1)).putInt(12, hm0.length);
        for (int s = 0; s < nsec; s++) {
            LevelChunkSection g = game.getSection(s);
            PalettedContainer<BlockState> pc = g.getStates();
            Palette<BlockState> p = GateBlocks.palette(pc);
            int kind = -1;
            for (int k = 0; k < 3; k++) {
                if (p.getClass().getSimpleName().equals(KIND[k])) {
                    kind = k;
                }
            }
            if (kind < 0) {
                throw new IllegalStateException("palette " + p.getClass());
            }
            long[] raw = GateBlocks.storage(pc).getRaw();
            int rec = 64 + 32 * s;
            o.putInt(rec, kind).putInt(rec + 4, GateBlocks.storage(pc).getBits()).putInt(rec + 8, p.getSize()).putInt(rec + 12, raw.length);
            int[] cn = GateBlocks.counters(g);
            for (int i = 0; i < 4; i++) {
                o.putShort(rec + 16 + 2 * i, (short) cn[i]);
            }
            for (int i = 0; i < p.getSize(); i++) {
                BlockState st = p.valueFor(i);
                Integer idx = cls.get(st);
                if (idx == null && st != c.table.init) {
                    throw new IllegalStateException("palette entry that is neither a class nor the initial state");
                }
                o.put((int) (pal + 256L * s) + i, (byte) (idx != null ? idx : 255));
            }
            for (int i = 0; i < raw.length; i++) {
                o.putLong((int) (lon + 4096L * s) + 8 * i, raw[i]);
            }
            ShortList a = game.getPostProcessing()[s];
            int np = a == null ? 0 : a.size();
            o.putInt(rec + 24, np);
            for (int i = 0; i < np; i++) {
                o.putShort((int) (post + 8192L * s) + 2 * i, a.getShort(i));
            }
        }
        for (int i = 0; i < hm0.length; i++) {
            o.putLong((int) hm + 8 * i, hm0[i]);
            o.putLong((int) hm + 512 + 8 * i, hm1[i]);
        }
        return o.array();
    }

    static int outBytes(GateBlocks.Case c) {
        return (int) BulkSections.outBytes(c.height / 16);
    }

    static void add(ReplayFile f, GateBlocks.Case c, int kernel, long[] count) throws Exception {
        ChunkAccessHolder h = new ChunkAccessHolder(c);
        f.add(new ReplayFile.Case(kernel).params(params(c)).inBytes(c.cls).outBytes(h.expected, outBytes(c), ReplayFile.CMP_SPECIAL));
        count[kernel]++;
    }

    static final class ChunkAccessHolder {
        final byte[] expected;

        ChunkAccessHolder(GateBlocks.Case c) throws Exception {
            ChunkAccess game = GateBlocks.newChunk(c.minY, c.height, c.cx, c.cz);
            GateBlocks.gameFill(game, c);
            expected = expected(game, c);
        }
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        System.setProperty("blocks.lib", args[1]);
        GateBlocks.init();
        GateBlocks.buildPool();
        int nRandom = args.length > 2 ? Integer.parseInt(args[2]) : 44;
        int nReal = args.length > 3 ? Integer.parseInt(args[3]) : 5;
        long[] count = new long[5];
        // the gate's random cases are indexed n; the class count of a case depends on n (n < 400: 1 to 4 classes) and every 41st one is 1024 blocks tall
        List<Integer> picks = new ArrayList<>();
        for (int n = 0; n < 12; n++) {
            picks.add(n);
        }
        picks.add(40);
        picks.add(81);
        for (int n = 400; picks.size() < nRandom; n++) {
            picks.add(n);
        }
        SplittableRandom rnd = new SplittableRandom(20261115L);
        List<GateBlocks.Case> all = new ArrayList<>();
        List<GateBlocks.Case> posts = new ArrayList<>();
        SplittableRandom pr = new SplittableRandom(777);
        try (ReplayFile f = new ReplayFile(args[0], 5)) {
            int idx = 0;
            for (int n : picks) {
                GateBlocks.Case c = GateBlocks.randomCase(n, rnd);
                add(f, c, 1, count);
                if (idx++ % 5 == 0) {
                    add(f, c, 2, count);
                }
                all.add(c);
                // the post_bit mode (terrain front): bit 7 of a class byte is that block's own fluid-update flag; at most 127 classes
                if (idx % 3 == 1 && c.table.states.length <= 127) {
                    GateBlocks.Case pc = GateBlocks.postCase(c, pr);
                    add(f, pc, 1, count);
                    posts.add(pc);
                    if (idx % 6 == 1) {
                        add(f, pc, 2, count);
                    }
                }
            }
            List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END);
            String[] names = {"overworld", "nether", "end"};
            for (int d = 0; d < 3; d++) {
                for (int i = 0; i < nReal; i++) {
                    GateBlocks.Case c = GateBlocks.realCase(keys.get(d), names[d], 20261115L + d, 7 * i - 100, 11 * i - 50 + d);
                    add(f, c, 1, count);
                    if (i % 2 == 0) {
                        add(f, c, 2, count);
                    }
                    if (i % 2 == 1) {
                        GateBlocks.Case rp = GateBlocks.realPostCase(keys.get(d), names[d], 20261115L + d, 7 * i - 100, 11 * i - 50 + d);
                        add(f, rp, 1, count);
                        posts.add(rp);
                    }
                }
            }
            // the check on corrupted params: the gate's mutation list, one truncated length, the intact block
            GateBlocks.Case nc = all.get(0);
            int ncls = nc.table.states.length;
            int[][] mut = {{0, 0x12345678}, {4, 2}, {8, 0}, {8, 255}, {8, 1000}, {12, 0}, {12, 17}, {12, 2048}, {16, 5}, {20, 200}, {20, ncls},
                {24, 0x80}, {24, 0xff}, {28, 2}, {32, 2}, {36, 1}, {60, 1}, {64 + 255, 1}, {64 + ncls, 1}, {64, 0x80}};
            for (int[] m : mut) {
                if (m[0] == 64 + ncls && ncls >= 255) {
                    continue;
                }
                ByteBuffer pb = nc.table.params(nc.height, nc.minY);
                if (m[0] >= 64) {
                    pb.put(m[0], (byte) (pb.get(m[0]) | m[1]));
                } else {
                    pb.putInt(m[0], m[1]);
                }
                byte[] b = new byte[320];
                pb.get(0, b);
                f.add(new ReplayFile.Case(3).params(b).status(-1));
                count[3]++;
            }
            int[][] pairMut = {{28, 1, 32, 1}, {8, 128, 32, 1}, {8, 255, 32, 1}}; // post_bit with schedule_fluid; post_bit with more than 127 classes
            for (int[] m : pairMut) {
                ByteBuffer pb = nc.table.params(nc.height, nc.minY);
                pb.putInt(m[0], m[1]);
                pb.putInt(m[2], m[3]);
                byte[] b = new byte[320];
                pb.get(0, b);
                f.add(new ReplayFile.Case(3).params(b).status(-1));
                count[3]++;
            }
            byte[] t = params(nc);
            f.add(new ReplayFile.Case(3).params(java.util.Arrays.copyOf(t, 319)).status(-1));
            f.add(new ReplayFile.Case(3).params(t).status(0));
            count[3] += 2;
            // the error path: a class byte >= nclasses must give -2
            byte[] bad = nc.cls.clone();
            bad[12345 % bad.length] = (byte) ncls;
            f.add(new ReplayFile.Case(1).params(params(nc)).inBytes(bad).status(-2).outBytes(new byte[0], outBytes(nc), ReplayFile.CMP_BYTES));
            count[1]++;
            // the same in the post_bit mode: a class byte whose low 7 bits are >= nclasses (the 0x40 unresolved bit of the aquifer's byte) is -2
            GateBlocks.Case pc0 = null;
            for (GateBlocks.Case q : posts) {
                if (q.table.states.length < 127) {
                    pc0 = q;
                    break;
                }
            }
            if (pc0 != null) {
                byte[] badp = pc0.cls.clone();
                badp[777 % badp.length] = (byte) (pc0.table.states.length | 0x80);
                f.add(new ReplayFile.Case(1).params(params(pc0)).inBytes(badp).status(-2).outBytes(new byte[0], outBytes(pc0), ReplayFile.CMP_BYTES));
                count[1]++;
            }
            Boot.out("DumpBlocks: " + f.cases() + " cases, " + f.bytes() + " bytes; by kernel " + java.util.Arrays.toString(count));
        }
        System.exit(0);
    }
}
