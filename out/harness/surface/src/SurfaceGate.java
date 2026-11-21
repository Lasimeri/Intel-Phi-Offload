import io.github.lasimeri.phioffload.dp.surface.SurfaceTables;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import net.minecraft.core.Holder;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.WorldGenerationContext;

/**
 * Gate writer: picks chunks by sampling the climate, runs the game's doFill, builds the CHUNK table (SurfaceTables), runs the game's own
 * buildSurface, and writes inputs and the game's answer to a data file for out/harness/surface/surface_replay (the C evaluator).
 * File: "DSG1", nchunks, plen, params | per chunk: category, cx, cz, clen, chunk blob, before u16[256*H], after u16[256*H], hm_after i32[256].
 * Arguments: seed, per-category quota, other quota, data file.
 */
public final class SurfaceGate {
    static final String[] CATS = {"plains", "desert", "badlands", "frozen_ocean", "mountains", "swamp", "deep_ocean", "other", "sulfur"};
    static final Map<String, Integer> CAT_OF = new LinkedHashMap<>();
    static {
        String[][] groups = {
            {"plains", "sunflower_plains", "meadow"},
            {"desert"},
            {"badlands", "eroded_badlands", "wooded_badlands"},
            {"frozen_ocean", "deep_frozen_ocean"},
            {"jagged_peaks", "frozen_peaks", "stony_peaks", "windswept_hills", "windswept_gravelly_hills", "windswept_forest", "snowy_slopes", "grove"},
            {"swamp", "mangrove_swamp"},
            {"deep_ocean", "deep_cold_ocean", "deep_lukewarm_ocean"},
        };
        for (int g = 0; g < groups.length; g++) for (String s : groups[g]) CAT_OF.put("minecraft:" + s, g);
    }

    static void putLE(ByteBuffer b, short[] v) { for (short s : v) b.putShort(s); }

    public static void main(String[] a) throws Exception {
        Boot.lookup();
        long seed = Long.parseLong(a[0]);
        int quota = Integer.parseInt(a[1]);
        int otherQuota = Integer.parseInt(a[2]);
        Path out = Path.of(a[3]);
        long t0 = System.nanoTime();
        SurfaceHarness h = new SurfaceHarness(seed, NoiseGeneratorSettings.OVERWORLD);
        WorldGenerationContext wgc = new WorldGenerationContext(h.generator, h.accessor);
        SurfaceTables tables = new SurfaceTables(h.lookup, h.settings, h.state, wgc, h.biomeManager);
        Boot.out(String.format("gate: seed %d, program %d nodes (%d 2D noise, %d 3D noise, %d veins), params %d bytes, %d biomes", seed, tables.nodeCount(),
            tables.n2d(), tables.n3d(), tables.veinCount(), tables.params().length, tables.biomes));

        StringBuilder ids = new StringBuilder("biome ids:");
        h.lookup.lookupOrThrow(net.minecraft.core.registries.Registries.BIOME).listElements().forEach(e -> ids.append(' ').append(tables.biomeId(e.key())).append('=').append(e.key().identifier().getPath()));
        Boot.out(ids.toString());

        // 1. choose chunks by sampling the climate at the chunk centre, sea level
        int[] have = new int[CATS.length];
        int[] want = {quota, quota, quota, quota, quota, quota, quota, otherQuota, 6};
        List<int[]> picks = new ArrayList<>();
        java.util.Set<Long> used = new java.util.HashSet<>();
        long rnd = seed * 6364136223846793005L + 1442695040888963407L;
        int tries = 0;
        int eroded = 0;
        int wantEroded = Math.max(2, quota / 6);
        int qy64 = (64 - 2) >> 2, qyDeep = (-40 - 2) >> 2;
        while (tries < 600000) {
            tries++;
            rnd = rnd * 6364136223846793005L + 1442695040888963407L;
            int cx = (int) ((rnd >>> 33) % 6001) - 3000;
            rnd = rnd * 6364136223846793005L + 1442695040888963407L;
            int cz = (int) ((rnd >>> 33) % 6001) - 3000;
            if (!used.add(((long) cx << 32) ^ (cz & 0xffffffffL))) continue;
            Holder<Biome> b = h.resolver.getNoiseBiome(cx * 4 + 2, qy64, cz * 4 + 2);
            String k = b.unwrapKey().get().identifier().toString();
            Integer cat = CAT_OF.get(k);
            int c;
            boolean isEroded = k.equals("minecraft:eroded_badlands");
            if (cat != null) c = cat;
            else {
                if (h.resolver.getNoiseBiome(cx * 4 + 2, qyDeep, cz * 4 + 2).unwrapKey().get().identifier().toString().equals("minecraft:sulfur_caves")) c = 8;
                else c = 7;
            }
            if (have[c] >= want[c]) continue;
            if (c == 2 && !isEroded && have[2] >= want[2] - (wantEroded - eroded)) continue; // keep room for eroded badlands
            have[c]++;
            if (isEroded) eroded++;
            picks.add(new int[] {cx, cz, c});
            boolean done = true;
            for (int i = 0; i < CATS.length; i++) done &= have[i] >= want[i];
            if (done) break;
        }
        StringBuilder sb = new StringBuilder("chosen after " + tries + " samples:");
        for (int i = 0; i < CATS.length; i++) sb.append(' ').append(CATS[i]).append('=').append(have[i]).append('/').append(want[i]);
        Boot.out(sb + " (eroded badlands centres " + eroded + ")");

        // 2. run the game and write the data
        int H = h.height();
        long compared = 0;
        int hmBad = 0, written = 0, changed = 0;
        long veinSamples = 0;
        int with3d = 0;
        long colsEroded = 0, colsFrozen = 0, hmChanged = 0, nsGrid = 0, nsCols = 0, ns3d = 0, nsVein = 0, nsAsm = 0;
        try (FileChannel ch = FileChannel.open(out, StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING)) {
            ByteBuffer head = ByteBuffer.allocate(64).order(ByteOrder.LITTLE_ENDIAN);
            head.putInt(0x31475344).putInt(picks.size()).putInt(tables.params().length).putInt(H).position(64);
            head.flip();
            ch.write(head);
            ch.write(ByteBuffer.wrap(tables.params()));
            long tChunks = System.nanoTime();
            long msTables = 0, msGame = 0, msFill = 0;
            for (int[] p : picks) {
                long s0 = System.nanoTime();
                try (SurfaceHarness.Fresh f = h.fill(p[0], p[1])) {
                    long s1 = System.nanoTime();
                    short[] before = toShort(h.snapshot(f.chunk));
                    SurfaceTables.Info info = new SurfaceTables.Info();
                    byte[] cb = tables.chunk(f.chunk, f.noise, h.resolver, h.possible, info);
                    long s2 = System.nanoTime();
                    h.surface(f);
                    long s3 = System.nanoTime();
                    short[] after = toShort(h.snapshot(f.chunk));
                    int[] hmAfter = h.heightmap(f.chunk);
                    for (int i = 0; i < before.length; i++) if (before[i] != after[i]) changed++;
                    msFill += s1 - s0; msTables += s2 - s1; msGame += s3 - s2;
                    ByteBuffer rec = ByteBuffer.allocate(16 + cb.length + 4 * before.length + 4 * 256).order(ByteOrder.LITTLE_ENDIAN);
                    rec.putInt(p[2]).putInt(p[0]).putInt(p[1]).putInt(cb.length).put(cb);
                    putLE(rec, before);
                    putLE(rec, after);
                    for (int v : hmAfter) rec.putInt(v);
                    rec.flip();
                    ch.write(rec);
                    written++;
                    veinSamples += info.veinPointSamples;
                    with3d += info.has3d ? 1 : 0;
                    nsGrid += info.nsGrid; nsCols += info.nsColumns; ns3d += info.nsThreeD; nsVein += info.nsVeins; nsAsm += info.nsAssemble;
                    colsEroded += info.columnsEroded;
                    colsFrozen += info.columnsFrozen;
                    for (int i = 0; i < 256; i++) hmChanged += info.hmGame[i] != hmAfter[i] ? 1 : 0;
                    if (written % 25 == 0) Boot.out(String.format("  %d chunks written, %.1f s since start", written, (System.nanoTime() - t0) / 1e9));
                }
            }
            Boot.out(String.format("host cost per chunk, ms: game doFill %.1f, tables (CHUNK block) %.1f, game buildSurface %.1f", msFill / 1e6 / written, msTables / 1e6 / written, msGame / 1e6 / written));
        }
        Boot.out(String.format("CHUNK block cost per chunk, ms: biome grid %.2f, column tables %.2f, 3D noise %.2f, veins %.2f, assemble %.2f", nsGrid / 1e6 / written, nsCols / 1e6 / written, ns3d / 1e6 / written, nsVein / 1e6 / written, nsAsm / 1e6 / written));
        Boot.out(String.format("columns whose first biome is eroded badlands %d, frozen ocean or deep frozen ocean %d; columns whose heightmap the game changed in buildSurface %d", colsEroded, colsFrozen, hmChanged));
        Boot.out(String.format("wrote %d chunks, %d blocks changed by the game's buildSurface over all chunks, %d chunks with 3D noise tables, %d vein point samples, file %s (%d bytes), %.1f s",
            written, changed, with3d, veinSamples, out, Files.size(out), (System.nanoTime() - t0) / 1e9));
        System.exit(0);
    }


    static short[] toShort(int[] v) {
        short[] s = new short[v.length];
        for (int i = 0; i < v.length; i++) {
            if (v[i] > 65535) throw new IllegalStateException("state id " + v[i]);
            s[i] = (short) v[i];
        }
        return s;
    }
}
