import io.github.lasimeri.phioffload.dp.aquifer.AquiferTables;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections.ClassTable;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections.Mode;
import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import io.github.lasimeri.phioffload.dp.terrain.TerrainStage;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import net.minecraft.core.Holder;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.chunk.ProtoChunk;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

/**
 * Writes what a terrain job needs, so that it can be replayed where no JVM exists (out/harness/cardterrain/replay_terrain.c, terrjobs):
 * for each preset (overworld, nether, caves, floating_islands) the folded finalDensity program (once), and for each chosen chunk the volume,
 * the terrain params block after dp_aquifer_prepare, the GAME's own density floats (NoiseChunk.cachingSamplers, exactly as doFill takes them),
 * and the expected output block = dp_terrain_chunk (host build, terrain.c) on those floats. As a side proof, for every chunk the stage's chunk
 * (TerrainStage.fill on the same floats) is compared with the game's own doFill chunk by TerrainGate.compare: that count is printed.
 *
 * File (little-endian, every part padded to 64 bytes):
 *   head 64: u32 magic 0x43525254 "TRRC", u32 version 1, u32 npresets, u32 0, u64 file bytes, u64 seed, 32 zero
 *   preset: 128 B (name[96], u64 program bytes @96, u32 nchunks @104, u32 nodes @108, u32 height @112, i32 minY @116, u32 0 @120, u32 0 @124),
 *           then the program block (padded)
 *   chunk:  64 B head (i32 cx, i32 cz, u32 flags (1 ocean, 2 mountain, 4 cave), u32 params bytes, u32 out bytes (exact), u32 density bytes,
 *           u32 terrain scratch bytes, u32 0 ...), struct dp_vol 64 B, params (padded), expected output (padded), the game's density floats
 *
 *   java DumpTerrain LIB FILE [SEED [CHUNKS_OVERWORLD [CHUNKS_OTHER]]]
 */
public final class DumpTerrain {
    private DumpTerrain() {}

    private static ByteBuffer le(int bytes) {
        return ByteBuffer.allocate(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static int pad(int n) {
        return (n + 63) & ~63;
    }

    private static final int[][] FIXED = { { 0, 0 }, { 3, -7 }, { -1, -1 }, { -411, 262 }, { 1875000, -1875000 }, { -60000, -60000 } };

    /** The chunk list of a preset: the fixed ones, then chunks that add an ocean, a mountain or a cave-rich chunk, then the next of the gate's list. */
    private static List<int[]> choose(TerrainGate.Rig rig, int want, int minY, int[] cnt) throws Exception {
        List<int[]> cand = new ArrayList<>();
        for (int[] f : FIXED) {
            cand.add(f);
        }
        cand.addAll(TerrainGate.chunkList(240));
        long s = 0x2545F4914F6CDD1DL;
        for (int i = 0; i < 400; i++) {
            s = s * 6364136223846793005L + 1442695040888963407L;
            cand.add(new int[] { (int) (s >> 40) % 3000, (int) (s >> 16) % 3000 });
        }
        List<int[]> pick = new ArrayList<>();
        Set<Long> seen = new HashSet<>();
        List<Integer> flags = new ArrayList<>();
        int[] quota = new int[3];
        int nf = 0;
        for (int[] c : cand) {
            if (pick.size() >= want) {
                break;
            }
            if (!seen.add(((long) c[0] << 32) ^ (c[1] & 0xffffffffL))) {
                continue;
            }
            ProtoChunk game = rig.gameChunk(c[0], c[1]);
            TerrainGate.Content ct = TerrainGate.classify(game, minY);
            int f = (ct.ocean() ? 1 : 0) | (ct.mountain() ? 2 : 0) | (ct.cave() ? 4 : 0);
            boolean fixed = nf < FIXED.length;
            nf++;
            boolean adds = ((f & 1) != 0 && quota[0] < 3) || ((f & 2) != 0 && quota[1] < 3) || ((f & 4) != 0 && quota[2] < 3);
            if (fixed || adds) {
                pick.add(c);
                flags.add(f);
                for (int b = 0; b < 3; b++) {
                    if ((f & (1 << b)) != 0) {
                        quota[b]++;
                    }
                }
            }
        }
        /* second pass: fill the remaining places in list order */
        for (int[] c : cand) {
            if (pick.size() >= want) {
                break;
            }
            boolean in = false;
            for (int[] p : pick) {
                in |= p[0] == c[0] && p[1] == c[1];
            }
            if (in) {
                continue;
            }
            ProtoChunk game = rig.gameChunk(c[0], c[1]);
            TerrainGate.Content ct = TerrainGate.classify(game, minY);
            int f = (ct.ocean() ? 1 : 0) | (ct.mountain() ? 2 : 0) | (ct.cave() ? 4 : 0);
            pick.add(c);
            flags.add(f);
            for (int b = 0; b < 3; b++) {
                if ((f & (1 << b)) != 0) {
                    quota[b]++;
                }
            }
        }
        for (int i = 0; i < pick.size(); i++) {
            pick.set(i, new int[] { pick.get(i)[0], pick.get(i)[1], flags.get(i) });
        }
        cnt[0] = quota[0];
        cnt[1] = quota[1];
        cnt[2] = quota[2];
        return pick;
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        TerrainGate.init();
        TerrainStage.Kernel kernel = new TerrainStage.HostKernel(Path.of(args[0]));
        long seed = args.length > 2 ? Long.parseLong(args[2]) : 20261115L;
        int wantOver = args.length > 3 ? Integer.parseInt(args[3]) : 20;
        int wantOther = args.length > 4 ? Integer.parseInt(args[4]) : 14;
        String[] names = { "overworld", "nether", "caves", "floating_islands" };
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        Holder<Biome> plains = Boot.lookup().lookupOrThrow(Registries.BIOME).getOrThrow(Biomes.PLAINS);
        long totalChunks = 0, totalDiff = 0, totalPositions = 0;
        try (FileChannel ch = FileChannel.open(Path.of(args[1]), StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING);
            Arena arena = Arena.ofConfined()) {
            ch.write(le(64));
            for (int k = 0; k < names.length; k++) {
                TerrainGate.Rig rig = new TerrainGate.Rig(keys.get(k), seed, plains);
                int minY = rig.settings.noiseSettings().minY();
                int height = rig.settings.noiseSettings().height();
                DensitySampler root = Boot.sampler(rig.state, rig.settings.noiseRouter().finalDensity());
                Flattener.Result r = Flattener.flatten(root, true);
                for (int n = 0; n < r.nodeCount; n++) {
                    if (r.op[n] == Flattener.OP_HOST) {
                        throw new IllegalStateException(names[k] + ": finalDensity holds a host node");
                    }
                }
                int[] cnt = new int[3];
                List<int[]> chunks = choose(rig, k == 0 ? wantOver : wantOther, minY, cnt);
                TerrainStage stage = new TerrainStage(rig.settings, rig.state, TerrainGate.factory, kernel, Mode.PUBLIC);
                ClassTable table = stage.classTable();
                ByteBuffer ph = le(128);
                byte[] nm = names[k].getBytes(java.nio.charset.StandardCharsets.US_ASCII);
                ph.put(nm, 0, nm.length);
                ph.position(96);
                ph.putLong(r.block.length).putInt(chunks.size()).putInt(r.nodeCount).putInt(height).putInt(minY);
                ph.position(0);
                ch.write(ph);
                ByteBuffer pb = le(pad(r.block.length));
                pb.put(r.block);
                pb.position(0);
                ch.write(pb);
                TerrainGate.Counts counts = new TerrainGate.Counts();
                int nsec = height / 16;
                long outBytes = BulkSections.outBytes(nsec);
                MemorySegment dens = arena.allocate(4L * 256 * height, 64);
                MemorySegment scratch = arena.allocate(256L * height + 40960, 64);
                MemorySegment out = arena.allocate(outBytes, 64);
                for (int[] c : chunks) {
                    ProtoChunk game = rig.gameChunk(c[0], c[1]);
                    float[] d;
                    ProtoChunk other = rig.fresh(c[0], c[1]);
                    ByteBuffer vol;
                    ByteBuffer params;
                    try (NoiseChunk n = Boot.noiseChunk(rig.settings, rig.state, c[0], c[1])) {
                        d = stage.densityOf(n);
                        if (stage.fill(n, other, d, null) != TerrainStage.OK) {
                            throw new IllegalStateException(names[k] + " chunk " + c[0] + " " + c[1] + ": the stage fell back");
                        }
                        /* the params block, assembled as TerrainStage.fill assembles it, then the per-cell stage */
                        AquiferTables.Built built = AquiferTables.build(rig.settings, rig.state, n);
                        ByteBuffer aq = built.block();
                        int aqLen = aq.limit();
                        int offBl = 64 + aqLen;
                        int total = offBl + BulkSections.PARAMS_BYTES;
                        MemorySegment p = arena.allocate(total, 64);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 0, 0x314e5254);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 4, 1);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 8, total);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 12, height);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 16, 64);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 20, aqLen);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 24, offBl);
                        p.set(ValueLayout.JAVA_INT_UNALIGNED, 28, BulkSections.PARAMS_BYTES);
                        MemorySegment.copy(MemorySegment.ofBuffer(aq), 0, p, 64, aqLen);
                        MemorySegment.copy(MemorySegment.ofBuffer(table.params(height, minY)), 0, p, offBl, BulkSections.PARAMS_BYTES);
                        if (kernel.check(p, total) != 0) {
                            throw new IllegalStateException("dp_terrain_check refused the params of " + names[k] + " " + c[0] + " " + c[1]);
                        }
                        if (kernel.prepare(p.asSlice(64, aqLen)) != 0) {
                            throw new IllegalStateException("dp_aquifer_prepare failed");
                        }
                        MemorySegment.copy(d, 0, dens, ValueLayout.JAVA_FLOAT, 0, d.length);
                        out.fill((byte) 0);
                        int rc = kernel.chunk(p, dens, scratch, out);
                        if (rc != 0) {
                            throw new IllegalStateException("dp_terrain_chunk returned " + rc + " for " + names[k] + " " + c[0] + " " + c[1]);
                        }
                        params = ByteBuffer.allocate(pad(total)).order(ByteOrder.LITTLE_ENDIAN);
                        params.put(p.asByteBuffer());
                        params.position(0);
                        vol = le(64);
                        vol.putInt(16).putInt(height).putInt(16).putInt(n.volume().minBlockX()).putInt(n.volume().minBlockY()).putInt(n.volume().minBlockZ())
                            .putInt(1).putInt(1).putInt(1).putInt(d.length).putInt(d.length);
                        vol.position(0);
                    }
                    /* the stage's chunk against the game's own doFill chunk */
                    TerrainGate.compare(game, other, counts, names[k] + " " + c[0] + " " + c[1]);
                    ByteBuffer head = le(64);
                    head.putInt(c[0]).putInt(c[1]).putInt(c[2]).putInt(params.capacity()).putInt((int) outBytes).putInt(4 * d.length)
                        .putInt((int) (256L * height + 40960));
                    head.position(0);
                    ch.write(head);
                    ch.write(vol);
                    ch.write(params);
                    ByteBuffer ob = ByteBuffer.allocate(pad((int) outBytes)).order(ByteOrder.LITTLE_ENDIAN);
                    ob.put(out.asByteBuffer());
                    ob.position(0);
                    ch.write(ob);
                    ByteBuffer db = le(pad(4 * d.length));
                    for (float f : d) {
                        db.putInt(Float.floatToRawIntBits(f));
                    }
                    db.position(0);
                    ch.write(db);
                }
                long bad = counts.total() + Math.abs(counts.marksGame - counts.marksStage);
                totalChunks += chunks.size();
                totalDiff += bad;
                totalPositions += counts.cmp[0];
                Boot.out(String.format("%-17s height %d, program %d bytes (%d nodes), chunks %d (oceans %d, mountains %d, cave-rich %d); stage vs the game's doFill: positions %,d compared, "
                    + "all quantities different %d, marked positions game %d stage %d", names[k], height, r.block.length, r.nodeCount, chunks.size(), cnt[0], cnt[1], cnt[2],
                    counts.cmp[0], bad, counts.marksGame, counts.marksStage));
            }
            ByteBuffer head = le(64);
            head.putInt(0x43525254).putInt(1).putInt(names.length).putInt(0).putLong(ch.size()).putLong(seed);
            head.position(0);
            ch.write(head, 0);
            Boot.out("DumpTerrain: seed " + seed + ", presets " + names.length + ", chunks " + totalChunks + ", positions compared stage vs game " + totalPositions
                + ", different " + totalDiff + ", bytes " + ch.size());
            System.exit(totalDiff == 0 ? 0 : 1);
        }
    }
}
