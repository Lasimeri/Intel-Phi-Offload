import io.github.lasimeri.phioffload.dp.aquifer.AquiferLayout;
import io.github.lasimeri.phioffload.dp.aquifer.AquiferTables;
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
import java.util.ArrayList;
import java.util.List;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * Gate of the aquifer front: for every preset and a spread of chunks, the byte (class and fluid-update flag) of every block
 * from the C reference (dp_aquifer_chunk_ref) and from the kernel (dp_aquifer_chunk) against the game's own
 * Aquifer.computeSubstance and shouldScheduleFluidUpdate, visited in doFill's order (z, x, y descending). Also: the
 * centres the C hash gives against the game's random factory, the order independence of the game's answer (a second pass in
 * the reverse order on a fresh NoiseChunk), and a control (one perturbed table entry must be reported).
 * Args: libPath [chunksPerPreset] [seed].
 */
public final class Gate {
    private static MethodHandle hCheck, hPrepare, hChunk, hRef, hCenter;

    private static final Arena ARENA = Arena.global();

    static void link(String lib) {
        Linker l = Linker.nativeLinker();
        SymbolLookup s = SymbolLookup.libraryLookup(Path.of(lib), ARENA);
        hCheck = l.downcallHandle(s.find("dp_aquifer_check").orElseThrow(), FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.JAVA_LONG));
        hPrepare = l.downcallHandle(s.find("dp_aquifer_prepare").orElseThrow(), FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS));
        hChunk = l.downcallHandle(s.find("dp_aquifer_chunk").orElseThrow(), FunctionDescriptor.ofVoid(ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        hRef = l.downcallHandle(s.find("dp_aquifer_chunk_ref").orElseThrow(), FunctionDescriptor.ofVoid(ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        hCenter = l.downcallHandle(s.find("dp_aquifer_center").orElseThrow(), FunctionDescriptor.ofVoid(ValueLayout.ADDRESS, ValueLayout.JAVA_INT, ValueLayout.JAVA_INT,
            ValueLayout.JAVA_INT, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
    }

    static int classOf(BlockState s) {
        if (s == null) {
            return 0;
        }
        if (s.is(Blocks.WATER)) {
            return 2;
        }
        if (s.is(Blocks.LAVA)) {
            return 3;
        }
        if (s.isAir()) {
            return 1;
        }
        return 9;
    }

    /** The game's answer for every block, indexed like the density; order 0 = doFill's, 1 = reverse. */
    static byte[] game(NoiseChunk chunk, float[] d, int order, long[] other) {
        DensityVolume v = chunk.volume();
        Aquifer a = chunk.aquifer();
        byte[] out = new byte[d.length];
        int sx = v.sizeX(), sy = v.sizeY(), sz = v.sizeZ();
        for (int zi = 0; zi < sz; zi++) {
            int z = order == 0 ? zi : sz - 1 - zi;
            for (int xi = 0; xi < sx; xi++) {
                int x = order == 0 ? xi : sx - 1 - xi;
                for (int yi = 0; yi < sy; yi++) {
                    int y = order == 0 ? sy - 1 - yi : yi;
                    int i = v.indexUnchecked(x, y, z);
                    BlockState s = a.computeSubstance(v.blockX(x), v.blockY(y), v.blockZ(z), d[i]);
                    int c = classOf(s);
                    if (c == 9) {
                        other[0]++;
                        c = 0;
                    }
                    out[i] = (byte) (c | (a.shouldScheduleFluidUpdate() ? 0x80 : 0));
                }
            }
        }
        return out;
    }

    static MemorySegment nativeCopy(ByteBuffer b) {
        MemorySegment seg = ARENA.allocate(b.limit(), 64);
        for (int i = 0; i < b.limit(); i++) {
            seg.set(ValueLayout.JAVA_BYTE, i, b.get(i));
        }
        return seg;
    }

    static MemorySegment floats(float[] d) {
        int n = (d.length + 15) & ~15;
        MemorySegment seg = ARENA.allocate(n * 4L, 64);
        for (int i = 0; i < d.length; i++) {
            seg.set(ValueLayout.JAVA_FLOAT, 4L * i, d[i]);
        }
        return seg;
    }

    record Run(int diffRef, int diffKernel, int unresolved) {}

    static byte[] runOne(MethodHandle h, MemorySegment params, MemorySegment dens, int n) throws Throwable {
        MemorySegment out = ARENA.allocate((n + 63L) & ~63L, 64);
        h.invoke(params, dens, out);
        byte[] r = new byte[n];
        MemorySegment.copy(out, ValueLayout.JAVA_BYTE, 0, r, 0, n);
        return r;
    }

    static int diff(byte[] a, byte[] b) {
        int n = 0;
        for (int i = 0; i < a.length; i++) {
            if (a[i] != b[i]) {
                n++;
            }
        }
        return n;
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        link(args[0]);
        int perPreset = args.length > 1 ? Integer.parseInt(args[1]) : 240;
        long seed = args.length > 2 ? Long.parseLong(args[2]) : 20261115L;
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES, NoiseGeneratorSettings.AMPLIFIED,
            NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        List<int[]> chunks = chunkList(perPreset);
        boolean allPass = hashGate(seed);
        Boot.out("aquifer gate: seed " + seed + ", " + chunks.size() + " chunks a preset, library " + args[0]);
        for (int k = 0; k < names.length; k++) {
            NoiseGeneratorSettings settings = Boot.settings(keys.get(k));
            RandomState state = Boot.randomState(settings, seed);
            DensityFunction density = settings.noiseRouter().finalDensity();
            boolean aq = settings.aquifers().isPresent();
            long barCmp = 0, barDiff = 0; long compared = 0, dRef = 0, dKer = 0, unres = 0, other = 0, dCenter = 0, centers = 0, orderDiff = 0, orderCompared = 0, prepFail = 0, checkFail = 0, dBarrier = 0;
            long[] cls = new long[4];
            long flags = 0, kerFlags = 0;
            long t0 = System.nanoTime();
            List<Cand> cands = new ArrayList<>();
            long[] oth = new long[1];
            int ci = 0;
            for (int[] c : chunks) {
                try (NoiseChunk chunk = Boot.noiseChunk(settings, state, c[0], c[1])) {
                    DensityVolume vol = chunk.volume();
                    float[] d = Boot.sample(state, density, vol);
                    byte[] g = game(chunk, d, 0, oth);
                    if (ci % 4 == 0) {
                        try (NoiseChunk chunk2 = Boot.noiseChunk(settings, state, c[0], c[1])) {
                            byte[] g2 = game(chunk2, d, 1, oth);
                            orderCompared += g.length;
                            orderDiff += diff(g, g2);
                        }
                    }
                    int sy = vol.sizeY();
                    AquiferTables.Built built = AquiferTables.build(settings, state, chunk);
                    MemorySegment params = nativeCopy(built.block());
                    int rc = (int) hCheck.invoke(params, (long) built.block().limit());
                    if (rc != 0) {
                        checkFail++;
                        Boot.out("  check FAILED chunk " + c[0] + " " + c[1]);
                        ci++;
                        continue;
                    }
                    rc = (int) hPrepare.invoke(params);
                    if (rc != 0) {
                        prepFail++;
                        ci++;
                        continue;
                    }
                    /* centres: the C hash against the game's random factory */
                    if (aq) {
                        int ncell = built.cells();
                        MemorySegment cx = ARENA.allocate(12, 4);
                        int[] jc = built.centers();
                        int mingx = params.get(ValueLayout.JAVA_INT, AquiferLayout.min_gx), mingy = params.get(ValueLayout.JAVA_INT, AquiferLayout.min_gy), mingz = params.get(ValueLayout.JAVA_INT, AquiferLayout.min_gz);
                        int gsx = params.get(ValueLayout.JAVA_INT, AquiferLayout.gsx), gsz = params.get(ValueLayout.JAVA_INT, AquiferLayout.gsz);
                        int offCx = params.get(ValueLayout.JAVA_INT, AquiferLayout.off_cx), offCy = params.get(ValueLayout.JAVA_INT, AquiferLayout.off_cy), offCz = params.get(ValueLayout.JAVA_INT, AquiferLayout.off_cz);
                        for (int i = 0; i < ncell; i++) {
                            int gx = i % gsx, gz = (i / gsx) % gsz, gy = i / (gsx * gsz);
                            hCenter.invoke(params, mingx + gx, mingy + gy, mingz + gz, cx, cx.asSlice(4), cx.asSlice(8));
                            centers++;
                            boolean same = cx.get(ValueLayout.JAVA_INT, 0) == jc[3 * i] && cx.get(ValueLayout.JAVA_INT, 4) == jc[3 * i + 1] && cx.get(ValueLayout.JAVA_INT, 8) == jc[3 * i + 2]
                                && params.get(ValueLayout.JAVA_INT, offCx + 4L * i) == jc[3 * i] && params.get(ValueLayout.JAVA_INT, offCy + 4L * i) == jc[3 * i + 1]
                                && params.get(ValueLayout.JAVA_INT, offCz + 4L * i) == jc[3 * i + 2];
                            if (!same) {
                                dCenter++;
                            }
                        }
                        var barrierBound = chunk.cachingSamplers().get(settings.aquifers().get().barrierNoise());
                        int offBarT = params.get(ValueLayout.JAVA_INT, AquiferLayout.off_barrier);
                        int skipAbove = params.get(ValueLayout.JAVA_INT, AquiferLayout.skip_above_y);
                        for (int i = 0; i < d.length; i += 53) {
                            int xi = (i / vol.sizeY()) % vol.sizeX(), zi = (i / vol.sizeY()) / vol.sizeX(), yi = i % vol.sizeY();
                            if (vol.blockY(yi) > skipAbove) {
                                continue; /* the table holds 0.0 above skipSamplingAboveY: the decision returns before it reads the barrier there */
                            }
                            float point = barrierBound.sampleValue(vol.blockX(xi), vol.blockY(yi), vol.blockZ(zi));
                            barCmp++;
                            if (Float.floatToRawIntBits(point) != params.get(ValueLayout.JAVA_INT, offBarT + 4L * i)) {
                                barDiff++;
                            }
                        }
                    }
                    MemorySegment dens = floats(d);
                    byte[] ref = runOne(hRef, params, dens, d.length);
                    byte[] ker = runOne(hChunk, params, dens, d.length);
                    compared += d.length;
                    int dr = diff(g, ref), dk = diff(g, ker);
                    dRef += dr;
                    dKer += dk;
                    int score = 0;
                    for (int i = 0; i < d.length; i++) {
                        cls[g[i] & 3]++;
                        if ((g[i] & 0x80) != 0) {
                            flags++;
                        }
                        if ((ker[i] & 0x80) != 0) {
                            kerFlags++;
                        }
                        if ((ker[i] & 0x40) != 0) {
                            unres++;
                        }
                        if ((g[i] & 0x80) != 0 || (!(d[i] > 0.0f) && (g[i] & 3) == 0)) {
                            score++;
                        }
                    }
                    if (dr != 0 || dk != 0) {
                        Boot.out("  DIFF chunk " + c[0] + " " + c[1] + ": ref " + dr + " kernel " + dk);
                    }
                    if (aq && (cands.size() < CANDS || score > cands.get(cands.size() - 1).score())) {
                        byte[] blk = new byte[built.block().limit()];
                        built.block().get(0, blk);
                        offer(cands, new Cand(score, blk, g, d, c));
                    }
                }
                ci++;
            }
            long ms = (System.nanoTime() - t0) / 1_000_000L;
            boolean pass = barDiff == 0 && dRef == 0 && dKer == 0 && unres == 0 && dCenter == 0 && orderDiff == 0 && prepFail == 0 && checkFail == 0 && oth[0] == 0 && compared > 0;
            Boot.out(String.format("%-17s aquifer=%-5s chunks %d blocks compared %d; different: reference %d, kernel %d; unresolved %d; classes (default/air/water/lava) %d/%d/%d/%d; "
                + "game fluid-update flags %d, kernel flags %d; barrier table (volume) against sampleValue (point) compared %d different %d; centres compared %d different %d; game order check %d blocks %d different; other states %d; check fail %d prepare fail %d; %d ms; %s",
                names[k], aq, chunks.size(), compared, dRef, dKer, unres, cls[0], cls[1], cls[2], cls[3], flags, kerFlags, barCmp, barDiff, centers, dCenter, orderCompared, orderDiff, oth[0], checkFail, prepFail, ms,
                pass ? "PASS" : "FAIL"));
            allPass &= pass;
            if (aq && !cands.isEmpty()) {
                allPass &= control(names[k], cands);
            } else if (!aq) {
                Boot.out("  control (" + names[k] + "): disabled aquifer: control by perturbing the density of one block");
                allPass &= controlDisabled(settings, state, density);
            }
        }
        Boot.out(allPass ? "aquifer gate: PASS" : "aquifer gate: FAIL");
        System.exit(allPass ? 0 : 1);
    }

    static int getI(MemorySegment s, long off) {
        return s.get(ValueLayout.JAVA_INT, off);
    }

    /** A chunk the controls may act on: its params block, the game's bytes, its density, its position and its score. */
    record Cand(int score, byte[] block, byte[] game, float[] dens, int[] pos) {}

    /** Keeps the best CANDS candidates by score (descending). */
    static final int CANDS = 12;

    static void offer(List<Cand> l, Cand c) {
        int at = l.size();
        while (at > 0 && l.get(at - 1).score() < c.score()) {
            at--;
        }
        if (at < CANDS) {
            l.add(at, c);
            if (l.size() > CANDS) {
                l.remove(l.size() - 1);
            }
        }
    }

    /**
     * Controls: one perturbed table entry must produce reported differences, in the reference and in the kernel. The block is perturbed
     * in place and restored after each trial. A control searches the candidate chunks (best first) until it finds a perturbation that acts
     * (changes the output of the reference or of the kernel against the game's unperturbed bytes). The gate fails when a perturbation acted
     * and was not reported by BOTH bodies, or when no candidate chunk offers a cell-sample perturbation that acts; a barrier entry that acts
     * in no candidate is printed as CANNOT ACT and is not a failure (there is nothing to report).
     */
    static boolean control(String name, List<Cand> cands) throws Throwable {
        String found = null, found2 = null;
        int dr = 0, dk = 0, dr2 = 0, dk2 = 0, tried = 0;
        int[] at1 = null, at2 = null;
        boolean unreported = false;
        for (Cand cd : cands) {
            if (found != null && found2 != null) {
                break;
            }
            tried++;
            byte[] game = cd.game();
            float[] d = cd.dens();
            int n = d.length;
            MemorySegment params = nativeCopy(ByteBuffer.wrap(cd.block()).order(ByteOrder.LITTLE_ENDIAN));
            hPrepare.invoke(params);
            int ncell = getI(params, AquiferLayout.ncells);
            long offCells = getI(params, AquiferLayout.off_cells), offBar = getI(params, AquiferLayout.off_barrier);
            MemorySegment dens = floats(d);
            /* trial 1: a cell sample moved, scanning cells and variants until the output changes */
            for (int cell = 0; cell < ncell && found == null; cell++) {
                for (int variant = 0; variant < 3 && found == null; variant++) {
                    long o = offCells + (long) cell * AquiferLayout.CELL_SIZE;
                    long at = variant == 0 ? o + AquiferLayout.CELL_flood : variant == 1 ? o + AquiferLayout.CELL_surf : o + AquiferLayout.CELL_excl;
                    int old = getI(params, at);
                    int old2 = getI(params, at + 4);
                    if (variant == 0) {
                        params.set(ValueLayout.JAVA_FLOAT, at, Float.intBitsToFloat(old) + 0.7f);
                    } else if (variant == 1) {
                        params.set(ValueLayout.JAVA_INT, at, old - 40);
                        params.set(ValueLayout.JAVA_INT, at + 4, old2 - 40);
                    } else {
                        params.set(ValueLayout.JAVA_FLOAT, at, 1.0f);
                    }
                    hPrepare.invoke(params);
                    dr = diff(game, runOne(hRef, params, dens, n));
                    dk = diff(game, runOne(hChunk, params, dens, n));
                    if (dr > 0 || dk > 0) {
                        if (dr > 0 && dk > 0) {
                            found = "cell " + cell + " variant " + (variant == 0 ? "flood+0.7" : variant == 1 ? "surf-40" : "excl=1");
                            at1 = cd.pos();
                        } else {
                            unreported = true;
                            found = "cell " + cell + " (acted, reported by one body only)";
                            at1 = cd.pos();
                        }
                    }
                    params.set(ValueLayout.JAVA_INT, at, old);
                    params.set(ValueLayout.JAVA_INT, at + 4, old2);
                }
            }
            hPrepare.invoke(params);
            /* trial 2: one barrier entry, flagged blocks first (they sit between unlike cells), then the rest; bounded per candidate */
            int tries = 0;
            for (int pass = 0; pass < 3 && found2 == null; pass++) {
                for (int i = 0; i < n && found2 == null && tries < 2000; i++) {
                    boolean flagged = (game[i] & 0x80) != 0;
                    int cat = (!(d[i] > 0.0f) && (game[i] & 3) == 0) ? 0 : flagged ? 1 : 2;
                    if (cat != pass) {
                        continue;
                    }
                    tries++;
                    int old = getI(params, offBar + 4L * i);
                    for (int sgn = 0; sgn < 2 && found2 == null; sgn++) {
                        params.set(ValueLayout.JAVA_FLOAT, offBar + 4L * i, sgn == 0 ? 500.0f : -500.0f);
                        dr2 = diff(game, runOne(hRef, params, dens, n));
                        dk2 = diff(game, runOne(hChunk, params, dens, n));
                        if (dr2 > 0 || dk2 > 0) {
                            if (dr2 == 0 || dk2 == 0) {
                                unreported = true;
                            }
                            found2 = "barrier entry " + i + (sgn == 0 ? " = +500.0" : " = -500.0");
                            at2 = cd.pos();
                        }
                    }
                    params.set(ValueLayout.JAVA_INT, offBar + 4L * i, old);
                }
            }
        }
        boolean ok = found != null && !unreported;
        String barrier = found2 != null ? found2 + " (chunk " + at2[0] + " " + at2[1] + ") -> reference " + dr2 + ", kernel " + dk2
            : "barrier entry: CANNOT ACT in any of " + cands.size() + " candidate chunks";
        Boot.out("  control (" + name + ", " + tried + " candidate chunks searched): " + found + (at1 != null ? " (chunk " + at1[0] + " " + at1[1] + ")" : "")
            + " -> reference reports " + dr + " different, kernel " + dk + "; " + barrier + "; " + (ok ? (found2 != null ? "REPORTED" : "REPORTED (cell control only)") : "NOT REPORTED"));
        return ok;
    }


    static boolean controlDisabled(NoiseGeneratorSettings settings, RandomState state, DensityFunction density) throws Throwable {
        try (NoiseChunk chunk = Boot.noiseChunk(settings, state, 3, -7)) {
            float[] d = Boot.sample(state, density, chunk.volume());
            AquiferTables.Built built = AquiferTables.build(settings, state, chunk);
            long[] o = new long[1];
            byte[] g = game(chunk, d, 0, o);
            MemorySegment params = nativeCopy(built.block());
            hPrepare.invoke(params);
            MemorySegment dens = floats(d);
            int base = diff(g, runOne(hRef, params, dens, d.length)) + diff(g, runOne(hChunk, params, dens, d.length));
            /* perturb the global fluid: sea level + 40 and the other fluid, so every free block below the new level changes class */
            params.set(ValueLayout.JAVA_INT, AquiferLayout.sea_level, getI(params, AquiferLayout.sea_level) + 400);
            params.set(ValueLayout.JAVA_INT, AquiferLayout.sea_type, getI(params, AquiferLayout.sea_type) == 2 ? 3 : 2);
            int dr = diff(g, runOne(hRef, params, dens, d.length)), dk = diff(g, runOne(hChunk, params, dens, d.length));
            Boot.out("  control (disabled, chunk 3 -7): unperturbed differences " + base + "; sea_level + 400 and the other fluid -> reference " + dr + " different, kernel " + dk
                + "; " + (base == 0 && dr > 0 && dk > 0 ? "REPORTED" : "NOT REPORTED"));
            return base == 0 && dr > 0 && dk > 0;
        }
    }

    /** The position hash alone: dp_aquifer_center against the game's positional random factories, both sources, many positions. */
    static boolean hashGate(long seed) throws Throwable {
        long compared = 0, different = 0;
        for (int mode = 0; mode < 2; mode++) {
            net.minecraft.util.RandomSource src = mode == 0 ? new net.minecraft.world.level.levelgen.XoroshiroRandomSource(seed) : new net.minecraft.world.level.levelgen.LegacyRandomSource(seed);
            net.minecraft.world.level.levelgen.PositionalRandomFactory f = src.forkPositional();
            MemorySegment p = ARENA.allocate(AquiferLayout.HEAD, 64);
            p.set(ValueLayout.JAVA_INT, AquiferLayout.rand_mode, mode);
            java.lang.reflect.Field flo = f.getClass().getDeclaredField(mode == 0 ? "seedLo" : "seed");
            flo.setAccessible(true);
            p.set(ValueLayout.JAVA_LONG, AquiferLayout.seed_lo, flo.getLong(f));
            if (mode == 0) {
                java.lang.reflect.Field fhi = f.getClass().getDeclaredField("seedHi");
                fhi.setAccessible(true);
                p.set(ValueLayout.JAVA_LONG, AquiferLayout.seed_hi, fhi.getLong(f));
            }
            MemorySegment o = ARENA.allocate(12, 4);
            long s = 0x1234567L + mode;
            for (int i = 0; i < 400000; i++) {
                s = s * 6364136223846793005L + 1442695040888963407L;
                int range = i < 100000 ? 40 : i < 200000 ? 4000 : i < 300000 ? 2000000 : 2100000000;
                int gx = (int) ((s >>> 40) % (2L * range)) - range, gy = (int) ((s >>> 20) % 700L) - 350, gz = (int) ((s >>> 8) % (2L * range)) - range;
                if (range > 2000000) {
                    gx = (int) (s >>> 32) >> 4;
                    gz = (int) s >> 4;
                }
                hCenter.invoke(p, gx, gy, gz, o, o.asSlice(4), o.asSlice(8));
                net.minecraft.util.RandomSource r = f.at(gx, gy, gz);
                int cx = (gx << 4) + r.nextInt(10), cy = gy * 12 + r.nextInt(9), cz = (gz << 4) + r.nextInt(10);
                /* BlockPos.asLong round trip: 26 bit x and z, 12 bit y */
                long packed = net.minecraft.core.BlockPos.asLong(cx, cy, cz);
                cx = net.minecraft.core.BlockPos.getX(packed);
                cy = net.minecraft.core.BlockPos.getY(packed);
                cz = net.minecraft.core.BlockPos.getZ(packed);
                compared++;
                if (o.get(ValueLayout.JAVA_INT, 0) != cx || o.get(ValueLayout.JAVA_INT, 4) != cy || o.get(ValueLayout.JAVA_INT, 8) != cz) {
                    different++;
                }
            }
        }
        Boot.out("hash gate (dp_aquifer_center against PositionalRandomFactory.at + nextInt, xoroshiro and legacy, 800000 positions up to +-2.1e9 grid): compared " + compared + " different " + different
            + (different == 0 ? " PASS" : " FAIL"));
        return different == 0;
    }

    static List<int[]> chunkList(int total) {
        List<int[]> l = new ArrayList<>();
        long s = 0x9E3779B97F4A7C15L;
        int nearN = Math.min(64, total / 4);
        for (int i = 0; i < nearN; i++) {
            l.add(new int[] {(i % 8) - 4, (i / 8) - 4});
        }
        int[][] plan = {{40, 100, 100}, {50, 1000, 1800000}, {40, 60000, 60000}, {0, 0, 0}};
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
                l.add(new int[] {cx, cz});
            }
        }
        return l;
    }
}
