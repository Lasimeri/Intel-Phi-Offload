import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.reflect.Constructor;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.SplittableRandom;
import net.minecraft.core.Direction;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.CachingDensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.DistanceMetric;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * The gate of the interp front: the game's own samplers (InterpolatedFunction$Sampler, SliceFunction$X/Y/Z/XzSampler,
 * GradientFunction$Clamped/Repeat/MirroredRepeatSampler, DistanceToPointFunction$Sampler, FindTopSurfaceFunction$Sampler)
 * against the kernels of src/card/dp/interp.c (the host build, loaded as out/harness/interp/libinterp.so). The children of
 * the samplers are Stubs: a pure function of the block position, so the volume form and the value form answer
 * consistently; a Stub records the volume it was asked for and the floats it gave, which are then the kernel's input
 * register. Every comparison is on raw float bits. Each operation prints: count compared, count different, control.
 */
@SuppressWarnings("restricted")
public final class InterpGate {
    static final String P = "net.minecraft.world.level.levelgen.densityfunction.";
    static final SamplerContext CTX = SamplerContext.EMPTY_UNCACHED;
    static final int SENTINEL = 0x7FC0DEAD;
    static Linker linker;
    static SymbolLookup lib;
    static Arena arena;

    interface F3 {
        float f(int x, int y, int z);
    }

    /** A DensitySampler that is a pure function of the block position; records what it was asked. */
    static final class Stub implements DensitySampler {
        final F3 fn;
        DensityVolume lastVol;
        float[] lastData;
        int calls;

        Stub(F3 fn) {
            this.fn = fn;
        }

        public void sampleVolume(SamplerContext c, DensityBuffer b, DensityVolume v) {
            lastVol = v;
            calls++;
            float[] d = new float[v.size()];
            for (int z = 0; z < v.sizeZ(); z++) {
                for (int x = 0; x < v.sizeX(); x++) {
                    for (int y = 0; y < v.sizeY(); y++) {
                        int i = v.indexUnchecked(x, y, z);
                        d[i] = fn.f(v.blockX(x), v.blockY(y), v.blockZ(z));
                        b.set(i, d[i]);
                    }
                }
            }
            lastData = d;
        }

        public float sampleValue(SamplerContext c, int x, int y, int z) {
            return fn.f(x, y, z);
        }
    }

    static int mix(int h) {
        h ^= h >>> 16;
        h *= 0x7feb352d;
        h ^= h >>> 15;
        h *= 0x846ca68b;
        h ^= h >>> 16;
        return h;
    }

    static int hash(int salt, int x, int y, int z) {
        return mix(salt + mix(x * 73856093 ^ mix(y * 19349663 ^ mix(z * 83492791))));
    }

    /** Full-mantissa random floats about 37 * [-0.5, 0.5), with the odd -0.0 and 0.0 (the lerp must keep their signs). */
    static F3 noise(int salt) {
        return (x, y, z) -> {
            int h = hash(salt, x, y, z);
            if ((h & 127) == 0) {
                return -0.0f;
            }
            if (((h >>> 8) & 127) == 0) {
                return 0.0f;
            }
            return (Float.intBitsToFloat(((h >>> 9) & 0x7FFFFF) | 0x3F800000) - 1.5f) * 37.0f;
        };
    }

    static final class Cmp {
        final String name;
        long compared;
        long different;
        long cases;
        String firstBad;

        Cmp(String name) {
            this.name = name;
        }

        void add(float[] game, float[] kern, String what) {
            cases++;
            for (int i = 0; i < game.length; i++) {
                compared++;
                if (Float.floatToRawIntBits(game[i]) != Float.floatToRawIntBits(kern[i])) {
                    different++;
                    if (firstBad == null) {
                        firstBad = what + " index " + i + " game " + Float.floatToRawIntBits(game[i]) + " (" + game[i] + ") kernel "
                            + Float.floatToRawIntBits(kern[i]) + " (" + kern[i] + ")";
                    }
                }
            }
        }

        void note(boolean ok, String what) {
            compared++;
            if (!ok) {
                different++;
                if (firstBad == null) {
                    firstBad = what;
                }
            }
        }
    }

    static int[] vi(DensityVolume v) {
        return new int[] {v.sizeX(), v.sizeY(), v.sizeZ(), v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ()};
    }

    static MemorySegment seg(int[] a) {
        MemorySegment s = arena.allocate(4L * Math.max(a.length, 1), 64);
        MemorySegment.copy(a, 0, s, ValueLayout.JAVA_INT, 0, a.length);
        return s;
    }

    static MemorySegment seg(float[] a) {
        MemorySegment s = arena.allocate(4L * Math.max(a.length, 1), 64);
        MemorySegment.copy(a, 0, s, ValueLayout.JAVA_FLOAT, 0, a.length);
        return s;
    }

    static float[] out(MemorySegment s, int n) {
        float[] r = new float[n];
        MemorySegment.copy(s, ValueLayout.JAVA_FLOAT, 0, r, 0, n);
        return r;
    }

    static MethodHandle h(String name, FunctionDescriptor fd) {
        return linker.downcallHandle(lib.find(name).orElseThrow(), fd);
    }

    static final ValueLayout.OfInt I = ValueLayout.JAVA_INT;
    static final ValueLayout.OfFloat F = ValueLayout.JAVA_FLOAT;
    static final java.lang.foreign.AddressLayout A = ValueLayout.ADDRESS;
    static MethodHandle hCellPlan, hCell, hValue, hSlice, hSliceVol, hGrad, hDist, hTopPlan, hTop, hSqrt;

    static void bind() {
        hCellPlan = h("glue_cell_plan", FunctionDescriptor.of(I, A, I, I, A));
        hCell = h("glue_cell", FunctionDescriptor.of(I, A, I, I, F, F, A, A, A));
        hValue = h("glue_value", FunctionDescriptor.of(I, A, I, I, A, A));
        hSlice = h("glue_slice", FunctionDescriptor.of(I, A, I, A, I, A));
        hSliceVol = h("glue_slice_vol", FunctionDescriptor.of(I, A, I, I, I, A));
        hGrad = h("glue_gradient", FunctionDescriptor.of(I, A, I, I, I, I, I, F, F, A));
        hDist = h("glue_distance", FunctionDescriptor.of(I, A, I, I, I, I, A));
        hTopPlan = h("glue_top_plan", FunctionDescriptor.of(I, A, I, I, I, A));
        hTop = h("glue_top", FunctionDescriptor.of(I, A, A, A, A, I, A));
        hSqrt = h("glue_sqrt", FunctionDescriptor.of(I, A, A, I));
    }

    static Object make(String cls, Object... args) throws Exception {
        Class<?> c = Class.forName(P + cls);
        Constructor<?> best = null;
        for (Constructor<?> k : c.getDeclaredConstructors()) {
            if (k.getParameterCount() == args.length) {
                best = k;
            }
        }
        best.setAccessible(true);
        return best.newInstance(args);
    }

    static float[] game(DensitySampler s, DensityVolume v) {
        DensityBuffer b = DensityBuffer.createUnpooled(v.size());
        b.fill(Float.intBitsToFloat(SENTINEL));
        s.sampleVolume(CTX, b, v);
        float[] r = new float[v.size()];
        for (int i = 0; i < r.length; i++) {
            r[i] = b.get(i);
        }
        return r;
    }

    // ------------------------------------------------------------------------------------------------ volumes
    static DensityVolume vol(int sx, int sy, int sz, int x0, int y0, int z0, int tx, int ty, int tz) {
        return new DensityVolume(sx, sy, sz, x0, y0, z0, tx, ty, tz);
    }

    static List<DensityVolume> volumes(SplittableRandom r, int count, int cxz, int cy) {
        List<DensityVolume> l = new ArrayList<>();
        int[] steps = {1, 1, 1, 2, 3, 4, 8};
        int[] big = {0, 0, 0, 0, 1000, -1000, 1 << 20, -(1 << 20), 1 << 27, -(1 << 27)};
        for (int i = 0; i < count; i++) {
            int tx = steps[r.nextInt(steps.length)], ty = steps[r.nextInt(steps.length)], tz = steps[r.nextInt(steps.length)];
            if (r.nextInt(6) == 0) { // the cell grid itself, aligned or not
                tx = cxz;
                ty = cy;
                tz = cxz;
            }
            int sx = 1 + r.nextInt(r.nextInt(5) == 0 ? 1 : 19), sy = 1 + r.nextInt(r.nextInt(5) == 0 ? 1 : 40), sz = 1 + r.nextInt(r.nextInt(5) == 0 ? 1 : 19);
            int x0 = r.nextInt(150) - 75 + big[r.nextInt(big.length)], y0 = r.nextInt(150) - 75 + big[r.nextInt(big.length)], z0 = r.nextInt(150) - 75 + big[r.nextInt(big.length)];
            if (r.nextInt(4) == 0) { // aligned minimum
                x0 = Math.floorDiv(x0, cxz) * cxz;
                y0 = Math.floorDiv(y0, cy) * cy;
                z0 = Math.floorDiv(z0, cxz) * cxz;
            }
            l.add(vol(sx, sy, sz, x0, y0, z0, tx, ty, tz));
        }
        l.add(vol(1, 1, 1, 0, 0, 0, 1, 1, 1));
        l.add(vol(1, 1, 1, 1, 1, 1, 1, 1, 1));
        l.add(vol(1, 1, 1, -1, -1, -1, 1, 1, 1));
        l.add(vol(1, 1, 1, -cxz, -cy, -cxz, 1, 1, 1));
        l.add(vol(1, 1, 1, cxz - 1, cy - 1, cxz - 1, 8, 8, 8));
        l.add(vol(2, 2, 2, -3, -3, -3, 1, 1, 1));
        l.add(vol(17, 33, 17, -9, -17, -9, 1, 1, 1));
        l.add(vol(5, 9, 5, -64, -64, -64, cxz, cy, cxz));
        l.add(vol(5, 9, 5, -63, -63, -63, cxz, cy, cxz));
        l.add(vol(16, 1, 16, 48, 5, -112, 1, 1, 1));
        l.add(vol(1, 40, 1, 7, -64, 9, 1, 1, 1));
        return l;
    }

    /** The (cellSizeXz, cellSizeY) pairs of every InterpolatedFunction in a preset's noise router, read from the records' toString. */
    static List<int[]> realCells(NoiseGeneratorSettings st) throws Exception {
        java.util.TreeSet<String> seen = new java.util.TreeSet<>();
        java.util.regex.Pattern pat = java.util.regex.Pattern.compile("InterpolatedFunction\\[input=.*?cellSizeXz=(\\d+), cellSizeY=(\\d+)\\]");
        Object router = st.noiseRouter();
        for (java.lang.reflect.RecordComponent rc : router.getClass().getRecordComponents()) {
            Object o = rc.getAccessor().invoke(router);
            String t = String.valueOf(o);
            java.util.regex.Matcher m = java.util.regex.Pattern.compile("cellSizeXz=(\\d+), cellSizeY=(\\d+)").matcher(t);
            while (m.find()) {
                seen.add(m.group(1) + "," + m.group(2));
            }
        }
        List<int[]> l = new ArrayList<>();
        for (String s : seen) {
            String[] p = s.split(",");
            l.add(new int[] {Integer.parseInt(p[0]), Integer.parseInt(p[1])});
        }
        if (l.isEmpty()) {
            l.add(new int[] {4, 8});
        }
        return l;
    }

    // ------------------------------------------------------------------------------------------------ interpolation
    static void gateCell(Cmp c, Cmp plan, List<DensityVolume> vols, int cxz, int cy, int salt) throws Throwable {
        Constructor<?> k = null;
        Class<?> cls = Class.forName(P + "op.InterpolatedFunction$Sampler");
        for (Constructor<?> q : cls.getDeclaredConstructors()) {
            k = q;
        }
        k.setAccessible(true);
        for (DensityVolume v : vols) {
            Stub st = new Stub(noise(salt));
            DensitySampler s = (DensitySampler) k.newInstance(st, cxz, cy, 1.0f / (float) cxz, 1.0f / (float) cy);
            float[] g = game(s, v);
            int[] cv = vi(st.lastVol);
            try (Arena a = Arena.ofConfined()) {
                Arena old = arena;
                arena = a;
                MemorySegment o = arena.allocate(40, 64);
                int pass = (int) hCellPlan.invoke(seg(vi(v)), cxz, cy, o);
                if (pass == 1) { pathPass++; } else if (v.stepBlockX() == 1 && v.stepBlockY() == 1 && v.stepBlockZ() == 1) { pathBlock++; } else { pathNon++; }
                if (v.size() == 1) { pathSingle++; }
                int[] po = new int[10];
                MemorySegment.copy(o, ValueLayout.JAVA_INT, 0, po, 0, 10);
                boolean planOk = st.calls == 1 && (pass == 1 ? java.util.Arrays.equals(cv, vi(v)) : pass == 0 && java.util.Arrays.equals(java.util.Arrays.copyOfRange(po, 1, 10), cv));
                plan.note(planOk, "plan " + v + " cell " + cxz + "," + cy + " game asked " + st.lastVol + " plan " + java.util.Arrays.toString(po));
                MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
                int rc = (int) hCell.invoke(seg(vi(v)), cxz, cy, 1.0f / (float) cxz, 1.0f / (float) cy, seg(cv), seg(st.lastData), out);
                if (rc != 0) {
                    c.note(false, "rc " + rc + " " + v);
                }
                c.add(g, out(out, v.size()), v + " cell " + cxz + "," + cy);
                arena = old;
            }
        }
    }

    static void controlCell() throws Throwable {
        // a corner perturbed by one in the input register must show in the output
        DensityVolume v = vol(16, 40, 16, 3, -61, 5, 1, 1, 1);
        int cxz = 4, cy = 8;
        Stub st = new Stub(noise(77));
        Class<?> cls = Class.forName(P + "op.InterpolatedFunction$Sampler");
        Constructor<?> k = cls.getDeclaredConstructors()[0];
        k.setAccessible(true);
        DensitySampler s = (DensitySampler) k.newInstance(st, cxz, cy, 1.0f / cxz, 1.0f / cy);
        float[] g = game(s, v);
        float[] in = st.lastData.clone();
        in[in.length / 2] += 1.0f;
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
            int rc = (int) hCell.invoke(seg(vi(v)), cxz, cy, 1.0f / cxz, 1.0f / cy, seg(vi(st.lastVol)), seg(in), out);
            float[] r = out(out, v.size());
            long d = 0;
            for (int i = 0; i < r.length; i++) {
                d += Float.floatToRawIntBits(r[i]) != Float.floatToRawIntBits(g[i]) ? 1 : 0;
            }
            Boot.out("  control (one corner value + 1.0, rc " + rc + "): " + d + " of " + r.length + " outputs reported different " + (d > 0 ? "(as required)" : "(GATE BLIND)"));
            ctlFail |= d == 0;
        }
    }

    static boolean ctlFail;
    static int dbg;
    static int pathPass, pathBlock, pathNon, pathSingle;

    // ------------------------------------------------------------------------------------------------ the point form
    static void gateValue(Cmp c, List<DensityVolume> vols, int cxz, int cy, int salt) throws Throwable {
        Class<?> cls = Class.forName(P + "op.InterpolatedFunction$Sampler");
        Constructor<?> k = cls.getDeclaredConstructors()[0];
        k.setAccessible(true);
        F3 fn = noise(salt);
        for (DensityVolume v : vols) {
            if (v.size() > 4000) {
                continue;
            }
            DensitySampler s = (DensitySampler) k.newInstance(new Stub(fn), cxz, cy, 1.0f / cxz, 1.0f / cy);
            int n = v.size();
            float[] g = new float[n];
            float[] in8 = new float[8 * n];
            for (int z = 0; z < v.sizeZ(); z++) {
                for (int x = 0; x < v.sizeX(); x++) {
                    for (int y = 0; y < v.sizeY(); y++) {
                        int i = v.indexUnchecked(x, y, z);
                        int bx = v.blockX(x), by = v.blockY(y), bz = v.blockZ(z);
                        g[i] = s.sampleValue(CTX, bx, by, bz);
                        int bx0 = bx - Math.floorMod(bx, cxz), by0 = by - Math.floorMod(by, cy), bz0 = bz - Math.floorMod(bz, cxz);
                        for (int q = 0; q < 8; q++) {
                            in8[q * n + i] = fn.f(bx0 + (q & 1) * cxz, by0 + ((q >> 1) & 1) * cy, bz0 + ((q >> 2) & 1) * cxz);
                        }
                    }
                }
            }
            try (Arena a = Arena.ofConfined()) {
                arena = a;
                MemorySegment out = arena.allocate(4L * n + 64, 64);
                int rc = (int) hValue.invoke(seg(vi(v)), cxz, cy, seg(in8), out);
                if (rc != 0) {
                    c.note(false, "rc " + rc);
                }
                c.add(g, out(out, n), v + " value cell " + cxz + "," + cy);
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ slices
    static void gateSlice(Cmp c, Cmp plan, SplittableRandom r, int count) throws Throwable {
        String[] names = {"op.SliceFunction$XSampler", "op.SliceFunction$YSampler", "op.SliceFunction$ZSampler", "op.SliceFunction$XzSampler"};
        for (int i = 0; i < count; i++) {
            int mode = i % 4;
            DensityVolume v = volumes(r, 1, 4, 8).get(0);
            if (r.nextInt(3) == 0) {
                v = vol(1 + r.nextInt(6), 1 + r.nextInt(70), 1 + r.nextInt(6), r.nextInt(40) - 20, r.nextInt(40) - 20, r.nextInt(40) - 20, 1 + r.nextInt(3), 1 + r.nextInt(3), 1 + r.nextInt(3));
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
            if (passthrough) { // make the passthrough case real: the sliced axes at size 1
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
                v = vol(sx, sy, sz, v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ());
            }
            Stub st = new Stub(noise(1000 + i));
            DensitySampler s = (DensitySampler) (mode == 3 ? make(names[mode], st, ca, cb) : make(names[mode], st, ca));
            float[] g = game(s, v);
            try (Arena a = Arena.ofConfined()) {
                arena = a;
                MemorySegment o = arena.allocate(40, 64);
                int rc = (int) hSliceVol.invoke(seg(vi(v)), mode, ca, cb, o);
                int[] po = new int[9];
                MemorySegment.copy(o, ValueLayout.JAVA_INT, 0, po, 0, 9);
                plan.note(java.util.Arrays.equals(po, vi(st.lastVol)), "slice vol " + v + " mode " + mode + " game " + st.lastVol);
                MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
                rc = (int) hSlice.invoke(seg(vi(v)), mode, seg(st.lastData), st.lastData.length, out);
                if (rc != 0) {
                    c.note(false, "rc " + rc);
                }
                c.add(g, out(out, v.size()), v + " slice mode " + mode);
            }
        }
    }

    static void controlSlice() throws Throwable {
        DensityVolume v = vol(4, 20, 4, 0, 0, 0, 1, 1, 1);
        Stub st = new Stub(noise(5));
        DensitySampler s = (DensitySampler) make("op.SliceFunction$XSampler", st, 3);
        float[] g = game(s, v);
        float[] in = st.lastData.clone();
        in[7] += 1.0f;
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
            int rc = (int) hSlice.invoke(seg(vi(v)), 0, seg(in), in.length, out);
            float[] r = out(out, v.size());
            long d = 0;
            for (int i = 0; i < r.length; i++) {
                d += Float.floatToRawIntBits(r[i]) != Float.floatToRawIntBits(g[i]) ? 1 : 0;
            }
            Boot.out("  control (one slice value + 1.0, rc " + rc + "): " + d + " of " + r.length + " outputs reported different " + (d > 0 ? "(as required)" : "(GATE BLIND)"));
            ctlFail |= d == 0;
        }
    }

    // ------------------------------------------------------------------------------------------------ gradients
    static void gateGradient(Cmp c, SplittableRandom r, int count, List<DensityVolume> fixed) throws Throwable {
        for (int i = 0; i < count; i++) {
            DensityVolume v = i < fixed.size() ? fixed.get(i) : volumes(r, 1, 4, 8).get(0);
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
                s = (DensitySampler) make("generator.GradientFunction$ClampedSampler", ax, from, mn, mx, fromValue, factor);
                pa = mn;
                pb = mx;
            } else if (mode == 1) {
                s = (DensitySampler) make("generator.GradientFunction$RepeatSampler", ax, from, range, fromValue, factor);
                pa = range;
            } else {
                s = (DensitySampler) make("generator.GradientFunction$MirroredRepeatSampler", ax, from, range, fromValue, factor);
                pa = range;
            }
            float[] g = game(s, v);
            try (Arena a = Arena.ofConfined()) {
                arena = a;
                MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
                int rc = (int) hGrad.invoke(seg(vi(v)), mode, axis, from, pa, pb, fromValue, factor, out);
                if (rc != 0) {
                    c.note(false, "rc " + rc);
                }
                c.add(g, out(out, v.size()), v + " gradient mode " + mode + " axis " + axis + " from " + from + " to " + to);
            }
        }
    }

    static void controlGradient() throws Throwable {
        DensityVolume v = vol(3, 17, 3, 0, 0, 0, 1, 1, 1);
        float fromValue = 0.25f, factor = 0.1f;
        DensitySampler s = (DensitySampler) make("generator.GradientFunction$ClampedSampler", Direction.Axis.Y, 0, 0, 100, fromValue, factor);
        float[] g = game(s, v);
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
            int rc = (int) hGrad.invoke(seg(vi(v)), 0, 1, 0, 0, 100, Math.nextUp(fromValue), factor, out);
            float[] r = out(out, v.size());
            long d = 0;
            for (int i = 0; i < r.length; i++) {
                d += Float.floatToRawIntBits(r[i]) != Float.floatToRawIntBits(g[i]) ? 1 : 0;
            }
            Boot.out("  control (fromValue + 1 ulp in the params, rc " + rc + "): " + d + " of " + r.length + " outputs reported different " + (d > 0 ? "(as required)" : "(GATE BLIND)"));
            ctlFail |= d == 0;
        }
    }

    // ------------------------------------------------------------------------------------------------ distance
    static void gateDistance(Cmp c, SplittableRandom r, int count, List<DensityVolume> fixed) throws Throwable {
        for (int i = 0; i < count; i++) {
            DensityVolume v = i < fixed.size() ? fixed.get(i) : volumes(r, 1, 4, 8).get(0);
            int metric = i % 4;
            int x = r.nextInt(400) - 200 + (r.nextInt(5) == 0 ? 1 << 24 : 0), y = r.nextInt(400) - 200, z = r.nextInt(400) - 200;
            if (r.nextInt(7) == 0) {
                x = v.minBlockX();
                y = v.minBlockY();
                z = v.minBlockZ();
            }
            DensitySampler s = (DensitySampler) make("generator.DistanceToPointFunction$Sampler", x, y, z, DistanceMetric.values()[metric]);
            float[] g = game(s, v);
            try (Arena a = Arena.ofConfined()) {
                arena = a;
                MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
                int rc = (int) hDist.invoke(seg(vi(v)), x, y, z, metric, out);
                if (rc != 0) {
                    c.note(false, "rc " + rc);
                }
                c.add(g, out(out, v.size()), v + " distance metric " + DistanceMetric.values()[metric] + " point " + x + "," + y + "," + z);
            }
        }
    }

    static void controlDistance() throws Throwable {
        DensityVolume v = vol(4, 9, 4, 0, 0, 0, 1, 1, 1);
        DensitySampler s = (DensitySampler) make("generator.DistanceToPointFunction$Sampler", 10, 10, 10, DistanceMetric.EUCLIDEAN);
        float[] g = game(s, v);
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
            int rc = (int) hDist.invoke(seg(vi(v)), 11, 10, 10, 0, out);
            float[] r = out(out, v.size());
            long d = 0;
            for (int i = 0; i < r.length; i++) {
                d += Float.floatToRawIntBits(r[i]) != Float.floatToRawIntBits(g[i]) ? 1 : 0;
            }
            Boot.out("  control (point x + 1, rc " + rc + "): " + d + " of " + r.length + " outputs reported different " + (d > 0 ? "(as required)" : "(GATE BLIND)"));
            ctlFail |= d == 0;
        }
    }

    // ------------------------------------------------------------------------------------------------ the top surface
    static int startOf(float u, int ch) {
        return (int) Math.floor((double) (u / (float) ch)) * ch;
    }

    static void gateTop(Cmp c, Cmp neg, SplittableRandom r, int count) throws Throwable {
        int[] chs = {1, 3, 4, 5, 7, 8, 16, 4096 / 64};
        for (int i = 0; i < count; i++) {
            int ch = chs[r.nextInt(chs.length)];
            int lower = r.nextInt(130) - 100;
            int sx = 1 + r.nextInt(12), sz = 1 + r.nextInt(12);
            DensityVolume v = vol(sx, 1, sz, r.nextInt(80) - 40, r.nextInt(30) - 15, r.nextInt(80) - 40, 1 + r.nextInt(3), 1 + r.nextInt(3), 1 + r.nextInt(3));
            int usalt = 5000 + i, dsalt = 9000 + i, dmod = 2 + r.nextInt(6);
            F3 uf = (x, y, z) -> {
                int hh = hash(usalt, x, 0, z);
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
            F3 df = (x, y, z) -> {
                int hh = hash(dsalt, x, y, z);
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
            Stub up = new Stub(uf), de = new Stub(df);
            DensitySampler s = (DensitySampler) make("op.FindTopSurfaceFunction$Sampler", de, up, lower, ch);
            float[] g = game(s, v);
            int ymax = lower;
            for (float u : up.lastData) {
                ymax = Math.max(ymax, startOf(u, ch));
            }
            for (int pass = 0; pass < 2; pass++) {
                int ytop = pass == 0 ? ymax : ymax - 2 * ch;
                try (Arena a = Arena.ofConfined()) {
                    arena = a;
                    MemorySegment o = arena.allocate(64, 64);
                    int rc = (int) hTopPlan.invoke(seg(vi(v)), lower, ch, ytop, o);
                    if (rc != 0) {
                        c.note(false, "plan rc " + rc);
                        continue;
                    }
                    int[] po = new int[13];
                    MemorySegment.copy(o, ValueLayout.JAVA_INT, 0, po, 0, 13);
                    int[] lv = java.util.Arrays.copyOfRange(po, 0, 9);
                    int[] pp = java.util.Arrays.copyOfRange(po, 9, 13);
                    DensityVolume levels = vol(lv[0], lv[1], lv[2], lv[3], lv[4], lv[5], lv[6], lv[7], lv[8]);
                    Stub dd = new Stub(df);
                    dd.sampleVolume(CTX, DensityBuffer.createUnpooled(levels.size()), levels);
                    MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
                    rc = (int) hTop.invoke(seg(vi(v)), seg(pp), seg(up.lastData), seg(dd.lastData), dd.lastData.length, out);
                    if (rc != 0) {
                        c.note(false, "top rc " + rc);
                    }
                    float[] k = out(out, v.size());
                    if (pass == 0) {
                        c.add(g, k, v + " top ch " + ch + " lower " + lower);
                        for (int q = 0; q < g.length && dbg < 6; q++) {
                            if (Float.floatToRawIntBits(g[q]) != Float.floatToRawIntBits(k[q])) {
                                dbg++;
                                Boot.out("  TOPDBG ch " + ch + " lower " + lower + " u " + up.lastData[q] + " (bits " + Integer.toHexString(Float.floatToRawIntBits(up.lastData[q])) + ") start " + startOf(up.lastData[q], ch) + " game " + g[q] + " kernel " + k[q] + " nlevels " + pp[3] + " first " + pp[2]);
                            }
                        }
                    } else { // too few levels: a column whose search starts above the register must give NaN, every other must equal the game
                        for (int q = 0; q < g.length; q++) {
                            int st = startOf(up.lastData[q], ch);
                            boolean needsMore = st > lower && st > pp[2] + (pp[3] - 1) * ch;
                            boolean ok = needsMore ? Float.isNaN(k[q]) : Float.floatToRawIntBits(k[q]) == Float.floatToRawIntBits(g[q]);
                            neg.note(ok, v + " short register ch " + ch + " column " + q + " game " + g[q] + " kernel " + k[q] + " needsMore " + needsMore);
                        }
                    }
                }
            }
        }
    }

    static void controlTop() throws Throwable {
        DensityVolume v = vol(6, 1, 6, 0, 0, 0, 1, 1, 1);
        int ch = 8, lower = -16;
        F3 uf = (x, y, z) -> 100.0f + x + z;
        F3 df = (x, y, z) -> (y % 24 == 0) ? 1.0f : -1.0f;
        Stub up = new Stub(uf), de = new Stub(df);
        DensitySampler s = (DensitySampler) make("op.FindTopSurfaceFunction$Sampler", de, up, lower, ch);
        float[] g = game(s, v);
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment o = arena.allocate(64, 64);
            int rc = (int) hTopPlan.invoke(seg(vi(v)), lower, ch, 120, o);
            int[] po = new int[13];
            MemorySegment.copy(o, ValueLayout.JAVA_INT, 0, po, 0, 13);
            DensityVolume levels = vol(po[0], po[1], po[2], po[3], po[4], po[5], po[6], po[7], po[8]);
            Stub dd = new Stub((x, y, z) -> (y % 24 == 0) ? -1.0f : -1.0f); // the surface removed: perturbed input
            dd.sampleVolume(CTX, DensityBuffer.createUnpooled(levels.size()), levels);
            MemorySegment out = arena.allocate(4L * v.size() + 64, 64);
            rc = (int) hTop.invoke(seg(vi(v)), seg(java.util.Arrays.copyOfRange(po, 9, 13)), seg(up.lastData), seg(dd.lastData), dd.lastData.length, out);
            float[] r = out(out, v.size());
            long d = 0;
            for (int i = 0; i < r.length; i++) {
                d += Float.floatToRawIntBits(r[i]) != Float.floatToRawIntBits(g[i]) ? 1 : 0;
            }
            Boot.out("  control (density register with the surface removed, rc " + rc + "): " + d + " of " + r.length + " outputs reported different " + (d > 0 ? "(as required)" : "(GATE BLIND)"));
            ctlFail |= d == 0;
        }
    }

    // ------------------------------------------------------------------------------------------------ sqrt through the game's own expression
    static void gateSqrt(Cmp c, SplittableRandom r, int n) throws Throwable {
        float[] in = new float[n];
        for (int i = 0; i < n; i++) {
            int b = r.nextInt();
            in[i] = switch (i % 4) {
                case 0 -> Float.intBitsToFloat(b & 0x7FFFFFFF); // every positive pattern
                case 1 -> (float) (r.nextInt(1 << 20) * (double) r.nextInt(1 << 20)); // sums of squares of integers
                case 2 -> (float) r.nextInt(1 << 30);
                default -> Float.intBitsToFloat(b & 0x007FFFFF); // subnormals
            };
        }
        float[] g = new float[n];
        for (int i = 0; i < n; i++) {
            g[i] = (float) Math.sqrt((double) in[i]); // Mth.sqrt
        }
        try (Arena a = Arena.ofConfined()) {
            arena = a;
            MemorySegment out = arena.allocate(4L * n + 64, 64);
            int rc = (int) hSqrt.invoke(seg(in), out, n);
            c.note(rc == 0, "rc");
            float[] k = out(out, n);
            for (int i = 0; i < n; i++) {
                boolean ok = Float.floatToRawIntBits(g[i]) == Float.floatToRawIntBits(k[i]) || (Float.isNaN(g[i]) && Float.isNaN(k[i]));
                c.note(ok, "sqrt of " + in[i] + " game " + g[i] + " kernel " + k[i]);
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ facts for the notes: bounds and caches
    static void probes(NoiseGeneratorSettings settings) throws Throwable {
        Class<?> cls = Class.forName(P + "op.InterpolatedFunction$Sampler");
        Constructor<?> k = cls.getDeclaredConstructors()[0];
        k.setAccessible(true);
        Stub st = new Stub(noise(4242));
        DensitySampler s = (DensitySampler) k.newInstance(st, 4, 8, 0.25f, 0.125f);
        // (1) does the value at a block depend on the bounds of the volume that was asked? big volume versus nested smaller ones
        DensityVolume big = vol(32, 120, 32, 48, -61, 32, 1, 1, 1);
        float[] fb = game(s, big);
        long same = 0, diff = 0, diffOutside = 0;
        SplittableRandom r = new SplittableRandom(99);
        int[][] subs = {{4, 30, 4}, {8, 60, 8}, {1, 1, 1}};
        for (int t = 0; t < 400; t++) {
            int[] sz = subs[t % 3];
            int sx = sz[0], sy = sz[1], sz2 = sz[2];
            int x0 = 48 + r.nextInt(32 - sx + 1), y0 = -61 + r.nextInt(120 - sy + 1), z0 = 32 + r.nextInt(32 - sz2 + 1);
            DensityVolume sub = vol(sx, sy, sz2, x0, y0, z0, 1, 1, 1);
            float[] fs = game(s, sub);
            for (int z = 0; z < sz2; z++) {
                for (int x = 0; x < sx; x++) {
                    for (int y = 0; y < sy; y++) {
                        float a = fs[sub.indexUnchecked(x, y, z)];
                        float b = fb[big.indexUnchecked(x0 + x - 48, y0 + y + 61, z0 + z - 32)];
                        if (Float.floatToRawIntBits(a) == Float.floatToRawIntBits(b)) {
                            same++;
                        } else {
                            diff++;
                            int by = y0 + y;
                            int endSub = (y0 % 8 == 0) ? y0 : (Math.floorDiv(y0, 8) + 1) * 8, endBig = (-61 % 8 == 0) ? -61 : (Math.floorDiv(-61, 8) + 1) * 8;
                            if (by >= endSub && by >= endBig) {
                                diffOutside++;
                                Boot.out("  PROBE outlier: block (" + (x0 + x) + "," + by + "," + (z0 + z) + ") nested " + a + " (bits " + Integer.toHexString(Float.floatToRawIntBits(a)) + ") large " + b + " (bits " + Integer.toHexString(Float.floatToRawIntBits(b)) + ")");
                            }
                        }
                    }
                }
            }
        }
        Boot.out("PROBE bounds: Interpolated value of a block asked in a nested smaller volume versus the large one (minY -61, cellY 8): equal " + same + ", different " + diff
            + "; of the different ones " + diffOutside + " lie outside the first partial y cell of both volumes (a result over a larger volume " + (diff == 0 ? "may" : "may NOT") + " be reused for a smaller one)");
        // (1b) the same with both volumes starting on a cell boundary in y
        DensityVolume bigA = vol(32, 128, 32, 48, -64, 32, 1, 1, 1);
        float[] fa = game(s, bigA);
        same = 0;
        diff = 0;
        for (int t = 0; t < 400; t++) {
            int sx = 4, sy = 24, sz2 = 4;
            int x0 = 48 + r.nextInt(28), y0 = -64 + 8 * r.nextInt(13), z0 = 32 + r.nextInt(28);
            DensityVolume sub = vol(sx, sy, sz2, x0, y0, z0, 1, 1, 1);
            float[] fs = game(s, sub);
            for (int z = 0; z < sz2; z++) {
                for (int x = 0; x < sx; x++) {
                    for (int y = 0; y < sy; y++) {
                        float a = fs[sub.indexUnchecked(x, y, z)];
                        float b = fa[bigA.indexUnchecked(x0 + x - 48, y0 + y + 64, z0 + z - 32)];
                        if (Float.floatToRawIntBits(a) == Float.floatToRawIntBits(b)) {
                            same++;
                        } else {
                            diff++;
                        }
                    }
                }
            }
        }
        Boot.out("PROBE bounds: same with the nested volume's y minimum on a cell boundary (any x, z offset): equal " + same + ", different " + diff);
        // (2) the cached value form against a fresh evaluation
        SamplerContext cached = SamplerContext.builder().enableCaches().build();
        CachingDensitySampler cs = new CachingDensitySampler(0, s);
        DensityVolume cv = vol(16, 40, 16, 48, -64, 32, 1, 1, 1);
        DensityBuffer cb = DensityBuffer.createUnpooled(cv.size());
        cs.sampleVolume(cached, cb, cv);
        long eq = 0, ne = 0;
        float[] volData = new float[cv.size()];
        for (int i = 0; i < volData.length; i++) {
            volData[i] = cb.get(i);
        }
        // sampleVolumeCached must equal a fresh sampleVolume over the same volume
        float[] fresh = game(s, cv);
        long volDiff = 0;
        for (int i = 0; i < volData.length; i++) {
            volDiff += Float.floatToRawIntBits(volData[i]) != Float.floatToRawIntBits(fresh[i]) ? 1 : 0;
        }
        Boot.out("PROBE cache: sampleVolume through the cache versus fresh over the same volume: " + volData.length + " compared, " + volDiff + " different");
        for (int z = 0; z < 16; z++) {
            for (int x = 0; x < 16; x++) {
                for (int y = 0; y < 40; y++) {
                    int bx = cv.blockX(x), by = cv.blockY(y), bz = cv.blockZ(z);
                    float viaCache = cs.sampleValue(cached, bx, by, bz);
                    float freshV = s.sampleValue(CTX, bx, by, bz);
                    if (Float.floatToRawIntBits(viaCache) == Float.floatToRawIntBits(freshV)) {
                        eq++;
                    } else {
                        ne++;
                    }
                }
            }
        }
        Boot.out("PROBE cache: sampleValue through a cache holding the volume versus a fresh sampleValue (Interpolated child, lattice points): equal " + eq + ", different " + ne);
        // (3) the key: BlockPos.asLong packs y into 12 bits and x, z into 26
        SamplerContext c2 = SamplerContext.builder().enableCaches().build();
        CachingDensitySampler cs2 = new CachingDensitySampler(1, new Stub(noise(1)));
        float v1 = cs2.sampleValue(c2, 5, 10, 7);
        float v2 = cs2.sampleValue(c2, 5, 10 + 4096, 7);
        float fresh2 = new Stub(noise(1)).sampleValue(CTX, 5, 10 + 4096, 7);
        Boot.out("PROBE cache key: y and y + 4096 share a key: value at y " + v1 + ", cached answer for y + 4096 " + v2 + ", fresh value at y + 4096 " + fresh2
            + (Float.floatToRawIntBits(v2) != Float.floatToRawIntBits(fresh2) ? " (the cache returned a WRONG value)" : " (equal)"));
        float v3 = cs2.sampleValue(c2, 5 + (1 << 26), 10, 7);
        Boot.out("PROBE cache key: x and x + 2^26 share a key: cached answer " + v3 + " versus fresh " + new Stub(noise(1)).sampleValue(CTX, 5 + (1 << 26), 10, 7));
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        arena = Arena.global();
        linker = Linker.nativeLinker();
        lib = SymbolLookup.libraryLookup(Path.of(args.length > 0 ? args[0] : "../libinterp.so"), arena);
        bind();
        long seed = 20261115L;
        List<Cmp> all = new ArrayList<>();
        Cmp sq = new Cmp("sqrt (Mth.sqrt expression, 4 pattern families)");
        gateSqrt(sq, new SplittableRandom(seed), 1 << 22);
        all.add(sq);

        NoiseGeneratorSettings[] presets = {Boot.settings(NoiseGeneratorSettings.OVERWORLD), Boot.settings(NoiseGeneratorSettings.NETHER), Boot.settings(NoiseGeneratorSettings.END)};
        Cmp cell = new Cmp("interpolation sampleVolume"), cplan = new Cmp("interpolation corner-volume plan (game's asked volume = plan)");
        int[][] cells = {{4, 8}, {2, 4}, {1, 1}, {3, 5}, {16, 16}, {4, 4}, {8, 2}, {16, 1}};
        SplittableRandom rr = new SplittableRandom(seed);
        for (int[] cc : cells) {
            List<DensityVolume> vols = volumes(rr, 250, cc[0], cc[1]);
            gateCell(cell, cplan, vols, cc[0], cc[1], 31 + cc[0] * 7 + cc[1]);
        }
        // the real chunk volumes of three presets, with the real cell sizes
        for (NoiseGeneratorSettings st : presets) {
            for (int[] cc : realCells(st)) {
            int cxz = cc[0], cy = cc[1];
            Boot.out("  chunk volumes: height " + st.noiseSettings().height() + " minY " + st.noiseSettings().minY() + " cell (from the real router) " + cxz + " x " + cy);
            List<DensityVolume> cv = new ArrayList<>();
            for (int i = 0; i < 6; i++) {
                cv.add(Boot.chunkVolume(st, 3 + 40 * i, -7 - 11 * i));
            }
            cv.add(Boot.chunkVolume(st, -5, -1));
            cv.add(Boot.chunkVolume(st, 0, 0));
            cv.add(vol(16 / cxz + 1, st.noiseSettings().height() / cy + 1, 16 / cxz + 1, 48, st.noiseSettings().minY(), -112, cxz, cy, cxz));
            cv.add(vol(16 / cxz, st.noiseSettings().height() / cy, 16 / cxz, 48, st.noiseSettings().minY(), -112, cxz, cy, cxz));
            gateCell(cell, cplan, cv, cxz, cy, 555);
            }
        }
        all.add(cell);
        all.add(cplan);
        controlCell();

        Cmp val = new Cmp("interpolation sampleValue (lerp3, point form)");
        for (int[] cc : cells) {
            gateValue(val, volumes(rr, 80, cc[0], cc[1]), cc[0], cc[1], 61 + cc[0]);
        }
        all.add(val);

        Cmp sl = new Cmp("slices X, Y, Z, XZ"), slp = new Cmp("slice volume plan");
        gateSlice(sl, slp, rr, 800);
        all.add(sl);
        all.add(slp);
        controlSlice();

        Cmp gr = new Cmp("gradients clamped, repeat, mirrored (3 axes)");
        List<DensityVolume> fixed = new ArrayList<>();
        for (NoiseGeneratorSettings st : presets) {
            fixed.add(Boot.chunkVolume(st, 3, -7));
        }
        gateGradient(gr, rr, 1500, fixed);
        all.add(gr);
        controlGradient();

        Cmp di = new Cmp("distance to point (4 metrics)");
        gateDistance(di, rr, 800, fixed);
        all.add(di);
        controlDistance();

        Cmp tp = new Cmp("find top surface"), tn = new Cmp("find top surface, register too short (NaN where a level is missing)");
        gateTop(tp, tn, rr, 400);
        all.add(tp);
        all.add(tn);
        controlTop();

        boolean fail = ctlFail;
        for (Cmp c : all) {
            Boot.out(String.format("%-82s cases %6d  compared %10d  different %d%s", c.name, c.cases, c.compared, c.different, c.different == 0 ? "" : "   FIRST: " + c.firstBad));
            fail |= c.different != 0;
        }
        Boot.out("interpolation paths exercised: passthrough " + pathPass + ", block step " + pathBlock + ", non block step " + pathNon + ", single point volumes " + pathSingle);
        probes(presets[0]);
        Boot.out(fail ? "InterpGate: FAIL" : "InterpGate: PASS");
        System.exit(fail ? 1 : 0);
    }
}
