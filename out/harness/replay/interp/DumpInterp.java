import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.reflect.Constructor;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.SplittableRandom;
import net.minecraft.core.Direction;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.DistanceMetric;

/**
 * Writes out/harness/replay/interp/cases.bin: the cases of the interp gate (InterpGate.java: its Stub, its noise(), its volume
 * generator, its realCells, the game's own InterpolatedFunction, Slice, Gradient, DistanceToPoint and FindTopSurface samplers) with the
 * game's answer, for replay_interp.c. The driver loops are the gate's, with fewer repetitions.
 * Kernel numbers: 1 cell, 2 value, 3 slice, 4 gradient, 5 distance, 6 top, 7 sqrt, 8 cell_plan, 9 slice_vol, 10 top_plan.
 * Kernel 10 has no game answer (the gate compares the plan only through the kernel): its answer is the HOST build's, labelled golden.
 * Args: output path, libinterp_plan.so (host build of interp.c + glue.c, for the top plan only), [volumes per cell pair=12].
 */
@SuppressWarnings("restricted")
public final class DumpInterp {
    static ReplayFile file;
    static final long[] CASES = new long[11];
    static MethodHandle hTopPlan;
    static Arena arena = Arena.global();

    static int[] vi(DensityVolume v) {
        return InterpGate.vi(v);
    }

    static float[] padF(float[] a) {
        return java.util.Arrays.copyOf(a, (a.length + 15) & ~15);
    }

    static byte[] le(int words) {
        return new byte[4 * words];
    }

    static ByteBuffer buf(int bytes) {
        return ByteBuffer.allocate(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    static int pad64(int n) {
        return (n + 63) & ~63;
    }

    static void add(ReplayFile.Case c, int kernel) throws Exception {
        file.add(c);
        CASES[kernel]++;
    }

    static void gateCell(List<DensityVolume> vols, int cxz, int cy, int salt) throws Throwable {
        Constructor<?> k = null;
        Class<?> cls = Class.forName(InterpGate.P + "op.InterpolatedFunction$Sampler");
        for (Constructor<?> q : cls.getDeclaredConstructors()) {
            k = q;
        }
        k.setAccessible(true);
        for (DensityVolume v : vols) {
            InterpGate.Stub st = new InterpGate.Stub(InterpGate.noise(salt));
            DensitySampler s = (DensitySampler) k.newInstance(st, cxz, cy, 1.0f / (float) cxz, 1.0f / (float) cy);
            float[] g = InterpGate.game(s, v);
            if (st.calls != 1) {
                continue;
            }
            int[] cv = vi(st.lastVol);
            int n = v.size(), npad = (n + 15) & ~15;
            ByteBuffer p = buf(80);
            p.putInt(cxz).putInt(cy).putFloat(1.0f / (float) cxz).putFloat(1.0f / (float) cy).put(ReplayFile.volBytes(cv));
            add(new ReplayFile.Case(1).flags(ReplayFile.F_PADCHK).vol(vi(v)).params(p.array()).inFloats(padF(st.lastData)).outFloats(g, npad, ReplayFile.CMP_WORDS), 1);
            // the plan: the volume the game asked its input for
            add(new ReplayFile.Case(8).vol(vi(v)).arg(0, cxz).arg(1, cy).outInts(cv, 16, ReplayFile.CMP_WORDS), 8);
        }
    }

    static void gateValue(List<DensityVolume> vols, int cxz, int cy, int salt) throws Throwable {
        Class<?> cls = Class.forName(InterpGate.P + "op.InterpolatedFunction$Sampler");
        Constructor<?> k = cls.getDeclaredConstructors()[0];
        k.setAccessible(true);
        InterpGate.F3 fn = InterpGate.noise(salt);
        for (DensityVolume v : vols) {
            if (v.size() > 4000) {
                continue;
            }
            DensitySampler s = (DensitySampler) k.newInstance(new InterpGate.Stub(fn), cxz, cy, 1.0f / cxz, 1.0f / cy);
            int n = v.size(), npad = (n + 15) & ~15;
            float[] g = new float[n];
            float[][] in8 = new float[8][npad];
            for (int z = 0; z < v.sizeZ(); z++) {
                for (int x = 0; x < v.sizeX(); x++) {
                    for (int y = 0; y < v.sizeY(); y++) {
                        int i = v.indexUnchecked(x, y, z);
                        int bx = v.blockX(x), by = v.blockY(y), bz = v.blockZ(z);
                        g[i] = s.sampleValue(InterpGate.CTX, bx, by, bz);
                        int bx0 = bx - Math.floorMod(bx, cxz), by0 = by - Math.floorMod(by, cy), bz0 = bz - Math.floorMod(bz, cxz);
                        for (int q = 0; q < 8; q++) {
                            in8[q][i] = fn.f(bx0 + (q & 1) * cxz, by0 + ((q >> 1) & 1) * cy, bz0 + ((q >> 2) & 1) * cxz);
                        }
                    }
                }
            }
            int psz = pad64(16 + 4 * (cxz + cy));
            ByteBuffer p = buf(psz);
            p.putInt(cxz).putInt(cy).putInt(16).putInt(16 + 4 * cxz);
            for (int m = 0; m < cxz; m++) {
                p.putFloat((float) m / (float) cxz);
            }
            for (int m = 0; m < cy; m++) {
                p.putFloat((float) m / (float) cy);
            }
            ReplayFile.Case c = new ReplayFile.Case(2).vol(vi(v)).params(p.array());
            for (int q = 0; q < 8; q++) {
                c.inFloats(in8[q]);
            }
            add(c.outFloats(g, npad, ReplayFile.CMP_WORDS), 2);
        }
    }

    static void gateSlice(SplittableRandom r, int count) throws Throwable {
        String[] names = {"op.SliceFunction$XSampler", "op.SliceFunction$YSampler", "op.SliceFunction$ZSampler", "op.SliceFunction$XzSampler"};
        for (int i = 0; i < count; i++) {
            int mode = i % 4;
            DensityVolume v = InterpGate.volumes(r, 1, 4, 8).get(0);
            if (r.nextInt(3) == 0) {
                v = InterpGate.vol(1 + r.nextInt(6), 1 + r.nextInt(70), 1 + r.nextInt(6), r.nextInt(40) - 20, r.nextInt(40) - 20, r.nextInt(40) - 20, 1 + r.nextInt(3), 1 + r.nextInt(3), 1 + r.nextInt(3));
            }
            int ca, cb = 0;
            boolean passthrough = r.nextInt(5) == 0;
            switch (mode) {
                case 0 -> ca = passthrough ? v.minBlockX() : r.nextInt(60) - 30;
                case 1 -> ca = passthrough ? v.minBlockY() : r.nextInt(60) - 30;
                case 2 -> ca = passthrough ? v.minBlockZ() : r.nextInt(60) - 30;
                default -> {
                    ca = passthrough ? v.minBlockX() : r.nextInt(60) - 30;
                    cb = passthrough ? v.minBlockZ() : r.nextInt(60) - 30;
                }
            }
            if (passthrough) {
                int sx = v.sizeX(), sy = v.sizeY(), sz = v.sizeZ();
                if (mode == 0 || mode == 3) {
                    sx = 1;
                }
                if (mode == 1) {
                    sy = 1;
                }
                if (mode == 2 || mode == 3) {
                    sz = 1;
                }
                v = InterpGate.vol(sx, sy, sz, v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ());
            }
            InterpGate.Stub st = new InterpGate.Stub(InterpGate.noise(1000 + i));
            DensitySampler s = (DensitySampler) (mode == 3 ? InterpGate.make(names[mode], st, ca, cb) : InterpGate.make(names[mode], st, ca));
            float[] g = InterpGate.game(s, v);
            int npad = (v.size() + 15) & ~15;
            ByteBuffer p = buf(16);
            p.putInt(mode);
            add(new ReplayFile.Case(3).flags(ReplayFile.F_PADCHK).vol(vi(v)).params(p.array()).inFloats(padF(st.lastData)).outFloats(g, npad, ReplayFile.CMP_WORDS), 3);
            add(new ReplayFile.Case(9).vol(vi(v)).arg(0, mode).arg(1, ca).arg(2, cb).outInts(vi(st.lastVol), 16, ReplayFile.CMP_WORDS), 9);
        }
    }

    static void gateGradient(SplittableRandom r, int count, List<DensityVolume> fixed) throws Throwable {
        for (int i = 0; i < count; i++) {
            DensityVolume v = i < fixed.size() ? fixed.get(i) : InterpGate.volumes(r, 1, 4, 8).get(0);
            int mode = i % 3, axis = (i / 3) % 3;
            int from = r.nextInt(400) - 200, to = from;
            while (to == from) {
                to = r.nextInt(r.nextInt(4) == 0 ? 6 : 400) - (r.nextInt(2) == 0 ? 3 : 200);
            }
            if (r.nextInt(8) == 0) {
                from = r.nextInt(100) - 50;
                to = from + (r.nextBoolean() ? 1 : -1) * (1 + r.nextInt(3));
            }
            float fromValue = (r.nextFloat() - 0.5f) * 200.0f, toValue = (r.nextFloat() - 0.5f) * 200.0f;
            float factor = (toValue - fromValue) / (float) (to - from);
            int range = to - from;
            Direction.Axis ax = Direction.Axis.values()[axis];
            DensitySampler s;
            int pa, pb = 0;
            if (mode == 0) {
                int mn = Math.min(from, to), mx = Math.max(from, to);
                s = (DensitySampler) InterpGate.make("generator.GradientFunction$ClampedSampler", ax, from, mn, mx, fromValue, factor);
                pa = mn;
                pb = mx;
            } else if (mode == 1) {
                s = (DensitySampler) InterpGate.make("generator.GradientFunction$RepeatSampler", ax, from, range, fromValue, factor);
                pa = range;
            } else {
                s = (DensitySampler) InterpGate.make("generator.GradientFunction$MirroredRepeatSampler", ax, from, range, fromValue, factor);
                pa = range;
            }
            float[] g = InterpGate.game(s, v);
            int npad = (v.size() + 15) & ~15;
            ByteBuffer p = buf(32);
            p.putInt(mode).putInt(axis).putInt(from).putInt(pa).putInt(pb).putFloat(fromValue).putFloat(factor).putInt(0);
            add(new ReplayFile.Case(4).flags(ReplayFile.F_PADCHK).vol(vi(v)).params(p.array()).outFloats(g, npad, ReplayFile.CMP_WORDS), 4);
        }
    }

    static void gateDistance(SplittableRandom r, int count, List<DensityVolume> fixed) throws Throwable {
        for (int i = 0; i < count; i++) {
            DensityVolume v = i < fixed.size() ? fixed.get(i) : InterpGate.volumes(r, 1, 4, 8).get(0);
            int metric = i % 4;
            int x = r.nextInt(400) - 200 + (r.nextInt(5) == 0 ? 1 << 24 : 0), y = r.nextInt(400) - 200, z = r.nextInt(400) - 200;
            if (r.nextInt(7) == 0) {
                x = v.minBlockX();
                y = v.minBlockY();
                z = v.minBlockZ();
            }
            DensitySampler s = (DensitySampler) InterpGate.make("generator.DistanceToPointFunction$Sampler", x, y, z, DistanceMetric.values()[metric]);
            float[] g = InterpGate.game(s, v);
            int npad = (v.size() + 15) & ~15;
            ByteBuffer p = buf(16);
            p.putInt(x).putInt(y).putInt(z).putInt(metric);
            add(new ReplayFile.Case(5).vol(vi(v)).params(p.array()).outFloats(g, npad, ReplayFile.CMP_WORDS), 5);
        }
    }

    /** the host plan (golden, from the host build of interp.c): returns 13 ints (levels volume, params) or null when the plan refuses */
    static int[] topPlan(DensityVolume v, int lower, int ch, int ytop) throws Throwable {
        MemorySegment vs = arena.allocate(36, 64), o = arena.allocate(64, 64);
        int[] vv = vi(v);
        for (int i = 0; i < 9; i++) {
            vs.set(ValueLayout.JAVA_INT, 4L * i, vv[i]);
        }
        int rc = (int) hTopPlan.invoke(vs, lower, ch, ytop, o);
        if (rc != 0) {
            return null;
        }
        int[] po = new int[13];
        MemorySegment.copy(o, ValueLayout.JAVA_INT, 0, po, 0, 13);
        return po;
    }

    static void gateTop(SplittableRandom r, int count) throws Throwable {
        int[] chs = {1, 3, 4, 5, 7, 8, 16, 4096 / 64};
        for (int i = 0; i < count; i++) {
            int ch = chs[r.nextInt(chs.length)];
            int lower = r.nextInt(130) - 100;
            int sx = 1 + r.nextInt(12), sz = 1 + r.nextInt(12);
            DensityVolume v = InterpGate.vol(sx, 1, sz, r.nextInt(80) - 40, r.nextInt(30) - 15, r.nextInt(80) - 40, 1 + r.nextInt(3), 1 + r.nextInt(3), 1 + r.nextInt(3));
            int usalt = 5000 + i, dsalt = 9000 + i, dmod = 2 + r.nextInt(6);
            InterpGate.F3 uf = (x, y, z) -> {
                int hh = InterpGate.hash(usalt, x, 0, z);
                float u = 60.0f + 200.0f * (Float.intBitsToFloat(((hh >>> 9) & 0x7FFFFF) | 0x3F800000) - 1.5f);
                int sel = (hh >>> 3) & 15;
                if (sel == 0) {
                    return Math.nextUp((float) (Math.floorDiv((int) u, ch) * ch));
                }
                if (sel == 1) {
                    return Math.nextDown((float) (Math.floorDiv((int) u, ch) * ch));
                }
                if (sel == 2) {
                    return (float) (Math.floorDiv((int) u, ch) * ch);
                }
                if (sel == 3) {
                    return -0.0f;
                }
                return u;
            };
            InterpGate.F3 df = (x, y, z) -> {
                int hh = InterpGate.hash(dsalt, x, y, z);
                int m = (hh >>> 4) & 63;
                if (m == 0) {
                    return Float.NaN;
                }
                if (m == 1) {
                    return 0.0f;
                }
                if (m == 2) {
                    return -0.0f;
                }
                if (m == 3) {
                    return Float.MIN_VALUE;
                }
                if (m == 4) {
                    return Float.POSITIVE_INFINITY;
                }
                float mag = Float.intBitsToFloat(((hh >>> 9) & 0x7FFFFF) | 0x3F800000) - 0.5f;
                return Math.floorMod(hh >>> 12, dmod) == 0 ? mag : -mag;
            };
            InterpGate.Stub up = new InterpGate.Stub(uf), de = new InterpGate.Stub(df);
            DensitySampler s = (DensitySampler) InterpGate.make("op.FindTopSurfaceFunction$Sampler", de, up, lower, ch);
            float[] g = InterpGate.game(s, v);
            int ymax = lower;
            for (float u : up.lastData) {
                ymax = Math.max(ymax, InterpGate.startOf(u, ch));
            }
            for (int pass = 0; pass < 2; pass++) {
                int ytop = pass == 0 ? ymax : ymax - 2 * ch;
                int[] po = topPlan(v, lower, ch, ytop);
                if (po == null) {
                    continue;
                }
                int[] lv = java.util.Arrays.copyOfRange(po, 0, 9);
                int[] pp = java.util.Arrays.copyOfRange(po, 9, 13);
                DensityVolume levels = InterpGate.vol(lv[0], lv[1], lv[2], lv[3], lv[4], lv[5], lv[6], lv[7], lv[8]);
                InterpGate.Stub dd = new InterpGate.Stub(df);
                dd.sampleVolume(InterpGate.CTX, DensityBuffer.createUnpooled(levels.size()), levels);
                int n = v.size(), npad = (n + 15) & ~15;
                ByteBuffer p = buf(16);
                p.putInt(pp[0]).putInt(pp[1]).putInt(pp[2]).putInt(pp[3]);
                ReplayFile.Case c = new ReplayFile.Case(6).vol(vi(v)).params(p.array()).inFloats(padF(up.lastData)).inFloats(padF(dd.lastData));
                if (pass == 0) {
                    add(c.outFloats(g, npad, ReplayFile.CMP_WORDS), 6);
                    // the plan itself: golden from the host build (the game has no answer for it)
                    ByteBuffer pl = buf(52);
                    for (int q = 0; q < 13; q++) {
                        pl.putInt(po[q]);
                    }
                    add(new ReplayFile.Case(10).vol(vi(v)).arg(0, lower).arg(1, ch).arg(2, ytop).outInts(lv, 16, ReplayFile.CMP_WORDS).outInts(pp, 4, ReplayFile.CMP_WORDS), 10);
                } else {
                    // too few levels: a column whose search starts above the register must give NaN, every other must equal the game
                    float[] want = new float[g.length];
                    for (int q = 0; q < g.length; q++) {
                        int st = InterpGate.startOf(up.lastData[q], ch);
                        boolean needsMore = st > lower && st > pp[2] + (pp[3] - 1) * ch;
                        want[q] = needsMore ? Float.NaN : g[q];
                    }
                    add(c.outFloats(want, npad, ReplayFile.CMP_FLOAT), 6);
                }
            }
        }
    }

    static void gateSqrt(SplittableRandom r, int n) throws Throwable {
        float[] in = new float[n];
        for (int i = 0; i < n; i++) {
            int b = r.nextInt();
            in[i] = switch (i % 4) {
                case 0 -> Float.intBitsToFloat(b & 0x7FFFFFFF);
                case 1 -> (float) (r.nextInt(1 << 20) * (double) r.nextInt(1 << 20));
                case 2 -> (float) r.nextInt(1 << 30);
                default -> Float.intBitsToFloat(b & 0x007FFFFF);
            };
        }
        float[] g = new float[n];
        for (int i = 0; i < n; i++) {
            g[i] = (float) Math.sqrt((double) in[i]);
        }
        int np = (n + 15) & ~15;
        add(new ReplayFile.Case(7).arg(0, np).inFloats(padF(in)).outFloats(g, np, ReplayFile.CMP_FLOAT), 7);
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        Linker linker = Linker.nativeLinker();
        SymbolLookup lib = SymbolLookup.libraryLookup(Path.of(args[1]), arena);
        ValueLayout.OfInt I = ValueLayout.JAVA_INT;
        hTopPlan = linker.downcallHandle(lib.find("glue_top_plan").orElseThrow(), FunctionDescriptor.of(I, ValueLayout.ADDRESS, I, I, I, ValueLayout.ADDRESS));
        int perCell = args.length > 2 ? Integer.parseInt(args[2]) : 12;
        long seed = 20261115L;
        try (ReplayFile f = new ReplayFile(args[0], 3)) {
            file = f;
            gateSqrt(new SplittableRandom(seed), 1 << 17);
            NoiseGeneratorSettings[] presets = {Boot.settings(NoiseGeneratorSettings.OVERWORLD), Boot.settings(NoiseGeneratorSettings.NETHER), Boot.settings(NoiseGeneratorSettings.END)};
            int[][] cells = {{4, 8}, {2, 4}, {1, 1}, {3, 5}, {16, 16}, {4, 4}, {8, 2}, {16, 1}};
            SplittableRandom rr = new SplittableRandom(seed);
            for (int[] cc : cells) {
                List<DensityVolume> all = InterpGate.volumes(rr, perCell, cc[0], cc[1]);
                List<DensityVolume> vols = new ArrayList<>();
                for (DensityVolume v : all) {
                    if (v.size() <= 12000) {
                        vols.add(v);
                    }
                }
                gateCell(vols, cc[0], cc[1], 31 + cc[0] * 7 + cc[1]);
            }
            for (NoiseGeneratorSettings st : presets) {
                for (int[] cc : InterpGate.realCells(st)) {
                    int cxz = cc[0], cy = cc[1];
                    List<DensityVolume> cv = new ArrayList<>();
                    cv.add(Boot.chunkVolume(st, 3, -7));
                    cv.add(Boot.chunkVolume(st, -5, -1));
                    cv.add(InterpGate.vol(16 / cxz + 1, st.noiseSettings().height() / cy + 1, 16 / cxz + 1, 48, st.noiseSettings().minY(), -112, cxz, cy, cxz));
                    cv.add(InterpGate.vol(16 / cxz, st.noiseSettings().height() / cy, 16 / cxz, 48, st.noiseSettings().minY(), -112, cxz, cy, cxz));
                    gateCell(cv, cxz, cy, 555);
                }
            }
            for (int[] cc : cells) {
                gateValue(InterpGate.volumes(rr, perCell / 2, cc[0], cc[1]), cc[0], cc[1], 61 + cc[0]);
            }
            gateSlice(rr, 160);
            List<DensityVolume> fixed = new ArrayList<>();
            for (NoiseGeneratorSettings st : presets) {
                fixed.add(Boot.chunkVolume(st, 3, -7));
            }
            gateGradient(rr, 240, fixed);
            gateDistance(rr, 160, fixed);
            gateTop(rr, 100);
            Boot.out("DumpInterp: " + f.cases() + " cases, " + f.bytes() + " bytes; by kernel " + java.util.Arrays.toString(CASES));
        }
        System.exit(0);
    }
}
