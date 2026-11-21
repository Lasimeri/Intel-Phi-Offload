import io.github.lasimeri.phioffload.dp.noise.NoiseBlock;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.SplittableRandom;
import java.util.TreeMap;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.NoiseStack;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * Gate of the noise kernels (src/card/dp/noise.c, built for the host as out/harness/noise/libnoisegate.so) against the game's own code,
 * bit for bit: the real compiled samplers of all seven presets, real chunk volumes, coarse volumes, an odd volume, single points,
 * and the raw Perlin points. Every comparison compares Float.floatToRawIntBits of the game's result with the kernel's.
 * Per form the tally prints: compared, different, and a control (one permutation entry of the block perturbed: it must differ).
 */
@SuppressWarnings({"deprecation", "restricted"}) // the game marks SmearedPerlinNoise deprecated and still builds every blended noise from it
public final class NoiseGate {
    static final Linker LINKER = Linker.nativeLinker();
    static SymbolLookup lib;
    static final Arena ARENA = Arena.global();
    static final SamplerContext CTX = SamplerContext.EMPTY_UNCACHED;
    static final Map<String, long[]> TALLY = new TreeMap<>();
    static final Map<String, long[]> CONTROL = new TreeMap<>();
    static final Map<String, String> FIRST = new TreeMap<>();
    static MethodHandle hSampler, hShiftB, hShiftedXz, hShiftedXyz, hPoints, hStackPoints, hSamplerPoints, hShiftBPoints, hShiftedPoints, hCheck, hDiv;
    static final ValueLayout.OfInt I = ValueLayout.JAVA_INT;
    static final ValueLayout.OfFloat F = ValueLayout.JAVA_FLOAT;
    static final ValueLayout.OfDouble D = ValueLayout.JAVA_DOUBLE;
    static final ValueLayout A = ValueLayout.ADDRESS;

    static MethodHandle h(String name, FunctionDescriptor fd) {
        return LINKER.downcallHandle(lib.find(name).orElseThrow(), fd);
    }

    static void bind(String so) {
        lib = SymbolLookup.libraryLookup(Path.of(so), ARENA);
        FunctionDescriptor vol = FunctionDescriptor.ofVoid(A, A, A, A);
        hSampler = h("dp_noise_sampler", vol);
        hShiftB = h("dp_noise_shiftb", vol);
        hShiftedXz = h("dp_noise_shifted_xz", vol);
        hShiftedXyz = h("dp_noise_shifted_xyz", vol);
        hPoints = h("dp_noise_points", FunctionDescriptor.ofVoid(A, I, I, A, A, A, A));
        hStackPoints = h("dp_noise_stack_points", FunctionDescriptor.ofVoid(A, I, A, A, A, A));
        hSamplerPoints = h("dp_noise_sampler_points", FunctionDescriptor.ofVoid(A, I, A, A, A, A));
        hShiftBPoints = h("dp_noise_shiftb_points", FunctionDescriptor.ofVoid(A, I, A, A, A));
        hShiftedPoints = h("dp_noise_shifted_points", FunctionDescriptor.ofVoid(A, I, I, A, A, A, A, A, A, A));
        hCheck = h("dp_noise_check", FunctionDescriptor.of(I, A, ValueLayout.JAVA_LONG));
        hDiv = h("gate_div", FunctionDescriptor.of(ValueLayout.JAVA_LONG, A, A, A, I, A));
    }

    // ------------------------------------------------------------------------------------------------ native memory helpers
    static MemorySegment alloc(Arena a, long bytes) {
        return a.allocate((bytes + 63) & ~63L, 64);
    }

    static MemorySegment ofBytes(Arena a, byte[] b) {
        MemorySegment s = alloc(a, b.length);
        MemorySegment.copy(MemorySegment.ofArray(b), 0, s, 0, b.length);
        return s;
    }

    static MemorySegment ofFloats(Arena a, float[] v, int padded) {
        MemorySegment s = alloc(a, 4L * padded);
        MemorySegment.copy(v, 0, s, F, 0, v.length);
        return s;
    }

    static MemorySegment ofDoubles(Arena a, double[] v, int padded) {
        MemorySegment s = alloc(a, 8L * padded);
        MemorySegment.copy(v, 0, s, D, 0, v.length);
        return s;
    }

    static MemorySegment ofInts(Arena a, int[] v, int padded) {
        MemorySegment s = alloc(a, 4L * padded);
        MemorySegment.copy(v, 0, s, I, 0, v.length);
        return s;
    }

    static float[] floats(MemorySegment s, int n) {
        float[] r = new float[n];
        MemorySegment.copy(s, F, 0, r, 0, n);
        return r;
    }

    static int pad16(int n) {
        return (n + 15) & ~15;
    }

    static MemorySegment volSeg(Arena a, DensityVolume v) {
        MemorySegment s = alloc(a, 64);
        int n = v.size();
        int[] f = {v.sizeX(), v.sizeY(), v.sizeZ(), v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ(), n, pad16(n)};
        for (int i = 0; i < f.length; i++) {
            s.set(I, 4L * i, f[i]);
        }
        return s;
    }

    // ------------------------------------------------------------------------------------------------ the game's side
    static float[] gameVolume(DensitySampler s, DensityVolume v) {
        DensityBuffer b = DensityBuffer.createUnpooled(v.size());
        s.sampleVolume(CTX, b, v);
        float[] r = new float[v.size()];
        for (int i = 0; i < r.length; i++) {
            r[i] = b.get(i);
        }
        return r;
    }

    static Field field(Class<?> c, String name) throws Exception {
        for (Class<?> k = c; k != null; k = k.getSuperclass()) {
            try {
                Field f = k.getDeclaredField(name);
                f.setAccessible(true);
                return f;
            } catch (NoSuchFieldException e) {
                // next superclass
            }
        }
        throw new NoSuchFieldException(name);
    }

    static Object call(Object o, String method) throws Exception {
        Method m = o.getClass().getMethod(method);
        m.setAccessible(true);
        return m.invoke(o);
    }

    /** The params block of a noise stack, read out of the game's objects. */
    static NoiseBlock block(Noise noise, double xz, double y, float amp, Map<String, Integer> census) throws Exception {
        if (!(noise instanceof NoiseStack)) {
            throw new IllegalStateException("not a NoiseStack: " + noise.getClass());
        }
        census.merge(noise.getClass().getSimpleName(), 1, Integer::sum);
        Object[] layers = (Object[]) field(NoiseStack.class, "layers").get(noise);
        NoiseBlock b = new NoiseBlock(xz, y, amp);
        for (Object layer : layers) {
            Noise n = (Noise) call(layer, "noise");
            double freq = (Double) call(layer, "frequency");
            float a = (Float) call(layer, "amplitude");
            byte[] perms = (byte[]) field(GradientNoise.class, "perms").get(n);
            double ox = field(GradientNoise.class, "offsetX").getDouble(n);
            double oy = field(GradientNoise.class, "offsetY").getDouble(n);
            double oz = field(GradientNoise.class, "offsetZ").getDouble(n);
            boolean smeared = n.getClass() == SmearedPerlinNoise.class;
            if (!smeared && n.getClass() != PerlinNoise.class) {
                throw new IllegalStateException("layer noise " + n.getClass());
            }
            double fudge = smeared ? field(SmearedPerlinNoise.class, "fudgeYScale").getDouble(n) : 0.0;
            census.merge(smeared ? "layer:Smeared" : "layer:Perlin", 1, Integer::sum);
            b.layer(perms, ox, oy, oz, smeared, fudge, freq, a);
        }
        return b;
    }

    // ------------------------------------------------------------------------------------------------ tallies
    static void tally(String key, float[] game, float[] kernel, int n, String where) {
        long[] t = TALLY.computeIfAbsent(key, k -> new long[2]);
        for (int i = 0; i < n; i++) {
            t[0]++;
            if (Float.floatToRawIntBits(game[i]) != Float.floatToRawIntBits(kernel[i])) {
                t[1]++;
                FIRST.putIfAbsent(key, where + " index " + i + " game " + game[i] + " (" + Integer.toHexString(Float.floatToRawIntBits(game[i])) + ") kernel "
                    + kernel[i] + " (" + Integer.toHexString(Float.floatToRawIntBits(kernel[i])) + ")");
            }
        }
    }

    static void control(String key, float[] game, float[] kernel, int n) {
        long[] t = CONTROL.computeIfAbsent(key, k -> new long[2]);
        for (int i = 0; i < n; i++) {
            t[0]++;
            if (Float.floatToRawIntBits(game[i]) != Float.floatToRawIntBits(kernel[i])) {
                t[1]++;
            }
        }
    }

    /** The first layer's permutation table reversed: a block that must disagree with the game. */
    static byte[] perturbed(byte[] block, int layers) {
        byte[] r = block.clone();
        int perm0 = java.nio.ByteBuffer.wrap(r).order(java.nio.ByteOrder.LITTLE_ENDIAN).getInt(NoiseBlock.HEAD);
        // reverse the first layer's table (entry i with entry 255 - i): every lookup of that layer changes
        for (int i = 0; i < 128; i++) {
            for (int k = 0; k < 4; k++) {
                byte t = r[perm0 + 4 * i + k];
                r[perm0 + 4 * i + k] = r[perm0 + 4 * (255 - i) + k];
                r[perm0 + 4 * (255 - i) + k] = t;
            }
        }
        return r;
    }

    // ------------------------------------------------------------------------------------------------ one sampler
    static final class Ctx {
        String preset;
        int height, minY;
        SplittableRandom rnd;
    }

    static List<DensityVolume> volumes(Ctx c) {
        int h = c.height, m = c.minY;
        List<DensityVolume> v = new ArrayList<>();
        v.add(new DensityVolume(16, h, 16, 3 * 16, m, -7 * 16));
        v.add(new DensityVolume(16, h, 16, 1874990 * 16, m, -1874990 * 16));
        v.add(new DensityVolume(5, h / 4 + 1, 5, -5 * 16, m, 9 * 16, 4, 4, 4));
        v.add(new DensityVolume(3, h / 8 + 1, 3, 12 * 16, m, -3 * 16, 8, 8, 8));
        v.add(new DensityVolume(7, 37, 5, -123, -61, 77, 3, 2, 5));
        return v;
    }

    interface Kernel {
        void run(MemorySegment vol, MemorySegment params, MemorySegment in, MemorySegment out) throws Throwable;
    }

    /** A volume kernel against the game's volume of the same sampler, with the control. */
    static void volumeCase(String key, Ctx c, DensitySampler game, byte[] block, MethodHandle kernel, DensityVolume v, float[][] inputs, String where) throws Throwable {
        float[] expect = gameVolume(game, v);
        try (Arena a = Arena.ofConfined()) {
            MemorySegment vol = volSeg(a, v), out = alloc(a, 4L * (pad16(v.size()) + 16));
            for (long i = 0; i < out.byteSize(); i += 4) {
                out.set(F, i, Float.intBitsToFloat(0x7fc0dead));
            }
            MemorySegment in = alloc(a, 8L * 4);
            for (int i = 0; i < inputs.length; i++) {
                in.set(ValueLayout.ADDRESS, 8L * i, ofFloats(a, inputs[i], pad16(v.size()) + 16));
            }
            MemorySegment params = ofBytes(a, block);
            if ((int) hCheck.invokeExact(params, (long) block.length) != 0) {
                throw new IllegalStateException("dp_noise_check refused the block of " + key);
            }
            kernel.invokeExact(vol, params, in, out);
            float[] got = floats(out, v.size());
            tally(key, expect, got, v.size(), where);
            // nothing may be written past the n valid floats
            int stray = 0;
            for (int i = v.size(); i < pad16(v.size()) + 16; i++) {
                if (Float.floatToRawIntBits(out.get(F, 4L * i)) != 0x7fc0dead) {
                    stray++;
                }
            }
            long[] t = TALLY.computeIfAbsent(key + " stray writes", k -> new long[2]);
            t[0]++;
            t[1] += stray;
            if (v.sizeX() == 16 && v.stepBlockX() == 1 && v.minBlockX() == 48) {
                MemorySegment bad = ofBytes(a, perturbed(block, 0));
                MemorySegment out2 = alloc(a, 4L * (pad16(v.size()) + 16));
                kernel.invokeExact(vol, bad, in, out2);
                control(key, expect, floats(out2, v.size()), v.size());
            }
        }
    }

    static int[][] pointCoords(Ctx c, int n) {
        int[][] p = new int[3][n];
        for (int i = 0; i < n; i++) {
            boolean far = (i & 1) == 0;
            int span = far ? 30_000_000 : 1500;
            p[0][i] = c.rnd.nextInt(-span, span + 1);
            p[2][i] = c.rnd.nextInt(-span, span + 1);
            p[1][i] = c.rnd.nextInt(c.minY - 32, c.minY + c.height + 33);
        }
        return p;
    }

    static final int NPOINTS = 3000;

    static void samplerCase(Ctx c, DensitySampler s, Noise noise, double xz, double y, Map<String, Integer> census) throws Throwable {
        String key = "NoiseFunction$Sampler";
        NoiseBlock nb = block(noise, xz, y, 1.0f, census);
        byte[] bytes = nb.toBytes();
        for (DensityVolume v : volumes(c)) {
            volumeCase(key + " sampleVolume", c, s, bytes, hSampler, v, new float[0][], c.preset + " " + v);
        }
        int[][] p = pointCoords(c, NPOINTS);
        float[] expect = new float[NPOINTS];
        for (int i = 0; i < NPOINTS; i++) {
            expect[i] = s.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
        }
        try (Arena a = Arena.ofConfined()) {
            int np = pad16(NPOINTS);
            MemorySegment params = ofBytes(a, bytes), out = alloc(a, 4L * np);
            hSamplerPoints.invokeExact(params, NPOINTS, ofInts(a, p[0], np), ofInts(a, p[1], np), ofInts(a, p[2], np), out);
            tally(key + " sampleValue", expect, floats(out, NPOINTS), NPOINTS, c.preset);
            MemorySegment out2 = alloc(a, 4L * np);
            hSamplerPoints.invokeExact(ofBytes(a, perturbed(bytes, 0)), NPOINTS, ofInts(a, p[0], np), ofInts(a, p[1], np), ofInts(a, p[2], np), out2);
            control(key + " sampleValue", expect, floats(out2, NPOINTS), NPOINTS);
        }
    }

    static void shiftBCase(Ctx c, DensitySampler s, Noise noise, Map<String, Integer> census) throws Throwable {
        String key = "ShiftNoiseFunction$ShiftB$1";
        NoiseBlock nb = block(noise, 0.25, 0.25, 4.0f, census);
        byte[] bytes = nb.toBytes();
        for (DensityVolume v : volumes(c)) {
            volumeCase(key + " sampleVolume", c, s, bytes, hShiftB, v, new float[0][], c.preset + " " + v);
        }
        int[][] p = pointCoords(c, NPOINTS);
        float[] expect = new float[NPOINTS];
        for (int i = 0; i < NPOINTS; i++) {
            expect[i] = s.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
        }
        try (Arena a = Arena.ofConfined()) {
            int np = pad16(NPOINTS);
            MemorySegment out = alloc(a, 4L * np);
            hShiftBPoints.invokeExact(ofBytes(a, bytes), NPOINTS, ofInts(a, p[0], np), ofInts(a, p[2], np), out);
            tally(key + " sampleValue", expect, floats(out, NPOINTS), NPOINTS, c.preset);
            MemorySegment out2 = alloc(a, 4L * np);
            hShiftBPoints.invokeExact(ofBytes(a, perturbed(bytes, 0)), NPOINTS, ofInts(a, p[0], np), ofInts(a, p[2], np), out2);
            control(key + " sampleValue", expect, floats(out2, NPOINTS), NPOINTS);
        }
    }

    static void shiftedCase(Ctx c, String key, DensitySampler s, DensitySampler sx, DensitySampler sy, DensitySampler sz, Noise noise, double xz, double y,
        Map<String, Integer> census) throws Throwable {
        boolean xyz = sy != null;
        NoiseBlock nb = block(noise, xz, y, 1.0f, census);
        byte[] bytes = nb.toBytes();
        for (DensityVolume v : volumes(c)) {
            float[] ax = gameVolume(sx, v), az = gameVolume(sz, v);
            float[][] in = xyz ? new float[][] {ax, gameVolume(sy, v), az} : new float[][] {ax, az};
            volumeCase(key + " sampleVolume", c, s, bytes, xyz ? hShiftedXyz : hShiftedXz, v, in, c.preset + " " + v);
        }
        int[][] p = pointCoords(c, NPOINTS);
        float[] expect = new float[NPOINTS], fx = new float[NPOINTS], fy = new float[NPOINTS], fz = new float[NPOINTS];
        for (int i = 0; i < NPOINTS; i++) {
            expect[i] = s.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
            fx[i] = sx.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
            fz[i] = sz.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
            if (xyz) {
                fy[i] = sy.sampleValue(CTX, p[0][i], p[1][i], p[2][i]);
            }
        }
        try (Arena a = Arena.ofConfined()) {
            int np = pad16(NPOINTS);
            MemorySegment out = alloc(a, 4L * np), out2 = alloc(a, 4L * np);
            MemorySegment ix = ofInts(a, p[0], np), iy = ofInts(a, p[1], np), iz = ofInts(a, p[2], np);
            MemorySegment gx = ofFloats(a, fx, np), gy = ofFloats(a, fy, np), gz = ofFloats(a, fz, np);
            int mode = xyz ? 1 : 0;
            hShiftedPoints.invokeExact(ofBytes(a, bytes), mode, NPOINTS, ix, iy, iz, gx, gy, gz, out);
            tally(key + " sampleValue", expect, floats(out, NPOINTS), NPOINTS, c.preset);
            hShiftedPoints.invokeExact(ofBytes(a, perturbed(bytes, 0)), mode, NPOINTS, ix, iy, iz, gx, gy, gz, out2);
            control(key + " sampleValue", expect, floats(out2, NPOINTS), NPOINTS);
        }
    }

    // ------------------------------------------------------------------------------------------------ raw points: PerlinNoise.get and NoiseStack.get
    static double randCoord(SplittableRandom r, boolean y) {
        switch (r.nextInt(6)) {
            case 0: return r.nextDouble(-3e11, 3e11);
            case 1: return r.nextDouble(-2000.0, 2000.0);
            case 2: return (double) (r.nextInt(-3, 4)) * 33554432.0 + r.nextDouble(-2.0, 2.0);
            case 3: return 16777216.0 + r.nextDouble(-1.0, 1.0) * (r.nextBoolean() ? 1e-6 : 3.0);
            case 4: return y ? r.nextDouble(-0.5, 1.5) : r.nextDouble(-1e7, 1e7);
            default: return r.nextDouble(-60000.0, 60000.0);
        }
    }

    static void rawPoints(Ctx c, Noise stack, NoiseBlock nb, String preset) throws Throwable {
        int n = 2048, np = pad16(n);
        double[] x = new double[n], y = new double[n], z = new double[n];
        for (int i = 0; i < n; i++) {
            x[i] = randCoord(c.rnd, false);
            y[i] = randCoord(c.rnd, true);
            z[i] = randCoord(c.rnd, false);
        }
        Object[] layers = (Object[]) field(NoiseStack.class, "layers").get(stack);
        byte[] bytes = nb.toBytes();
        try (Arena a = Arena.ofConfined()) {
            MemorySegment params = ofBytes(a, bytes), px = ofDoubles(a, x, np), py = ofDoubles(a, y, np), pz = ofDoubles(a, z, np), out = alloc(a, 4L * np);
            for (int l = 0; l < layers.length; l++) {
                Noise ln = (Noise) call(layers[l], "noise");
                String key = ln.getClass() == SmearedPerlinNoise.class ? "SmearedPerlinNoise.get(x,y,z)" : "PerlinNoise.get(x,y,z)";
                float[] expect = new float[n];
                for (int i = 0; i < n; i++) {
                    expect[i] = ln.get(x[i], y[i], z[i]);
                }
                hPoints.invokeExact(params, l, n, px, py, pz, out);
                tally(key, expect, floats(out, n), n, preset + " layer " + l);
                if (l == 0) {
                    MemorySegment out2 = alloc(a, 4L * np);
                    hPoints.invokeExact(ofBytes(a, perturbed(bytes, 0)), l, n, px, py, pz, out2);
                    control(key, expect, floats(out2, n), n);
                }
            }
            float[] expect = new float[n];
            for (int i = 0; i < n; i++) {
                expect[i] = stack.get(x[i], y[i], z[i]);
            }
            hStackPoints.invokeExact(params, n, px, py, pz, out);
            tally("NoiseStack.get(x,y,z)", expect, floats(out, n), n, preset);
            MemorySegment out2 = alloc(a, 4L * np);
            hStackPoints.invokeExact(ofBytes(a, perturbed(bytes, 0)), n, px, py, pz, out2);
            control("NoiseStack.get(x,y,z)", expect, floats(out2, n), n);
        }
    }

    // ------------------------------------------------------------------------------------------------ discovery
    record IdKey(Object o) {
        @Override
        public boolean equals(Object x) {
            return x instanceof IdKey k && k.o == o;
        }

        @Override
        public int hashCode() {
            return System.identityHashCode(o);
        }
    }

    static void walk(Object o, Set<IdKey> seen, List<DensitySampler> found, int depth) throws Exception {
        if (o == null || depth > 300) {
            return;
        }
        Class<?> c = o.getClass();
        if (o instanceof String || o instanceof Number || o instanceof Boolean || o instanceof Enum) {
            return;
        }
        if (!seen.add(new IdKey(o))) {
            return;
        }
        if (o instanceof DensitySampler s) {
            found.add(s);
        }
        if (c.isArray()) {
            if (!c.getComponentType().isPrimitive()) {
                for (Object e : (Object[]) o) {
                    walk(e, seen, found, depth + 1);
                }
            }
            return;
        }
        if (o instanceof Iterable<?> it) {
            for (Object e : it) {
                walk(e, seen, found, depth + 1);
            }
            return;
        }
        if (o instanceof Map<?, ?> m) {
            for (Object e : m.values()) {
                walk(e, seen, found, depth + 1);
            }
            return;
        }
        if (!c.getName().startsWith("net.minecraft.world.level.levelgen.densityfunction")) {
            return;
        }
        for (Class<?> k = c; k != null && k != Object.class; k = k.getSuperclass()) {
            for (Field f : k.getDeclaredFields()) {
                if (Modifier.isStatic(f.getModifiers()) || f.getType().isPrimitive()) {
                    continue;
                }
                f.setAccessible(true);
                walk(f.get(o), seen, found, depth + 1);
            }
        }
    }

    static void divisionSelfTest() throws Throwable {
        SplittableRandom r = new SplittableRandom(7);
        int n = 4_000_000;
        double[] t = new double[n], b = new double[n], rb = new double[n];
        for (int i = 0; i < n; i++) {
            t[i] = r.nextBoolean() ? r.nextDouble() : Double.longBitsToDouble(0x3FF0000000000000L | r.nextLong(0, 1L << 52)) - 1.0;
            b[i] = r.nextBoolean() ? r.nextDouble(1e-3, 4000.0) : Math.scalb(r.nextDouble(1.0, 2.0), r.nextInt(-40, 40));
            rb[i] = 1.0 / b[i];
        }
        // the layers' real fudge scales too
        try (Arena a = Arena.ofConfined()) {
            MemorySegment st = ofDoubles(a, t, n), sb = ofDoubles(a, b, n), sr = ofDoubles(a, rb, n), so = alloc(a, 8L * n);
            long bad = (long) hDiv.invokeExact(st, sb, sr, n, so);
            long[] tt = TALLY.computeIfAbsent("division t / fudge by fma (host twin of div_fudge)", k -> new long[2]);
            tt[0] = n;
            tt[1] = bad;
            // the same pairs with one reciprocal perturbed: the test must see it
            sr.set(D, 8L * 5, rb[5] * 1.01);
            long[] cc = CONTROL.computeIfAbsent("division t / fudge by fma (host twin of div_fudge)", k -> new long[2]);
            cc[0] = 1;
            cc[1] = (long) hDiv.invokeExact(st, sb, sr, 8, so);
        }
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        bind(args[0]);
        long seed = args.length > 1 ? Long.parseLong(args[1]) : 20261115L;
        int onlyPreset = args.length > 2 ? Integer.parseInt(args[2]) : -1;
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        long t0 = System.nanoTime();
        Map<String, Integer> census = new TreeMap<>();
        Map<String, Integer> classes = new TreeMap<>();
        Constructor<?> xyzCtor = Class.forName("net.minecraft.world.level.levelgen.densityfunction.generator.NoiseFunction$ShiftedXyzSampler").getConstructors()[0];
        for (int pi = 0; pi < names.length; pi++) {
            if (onlyPreset >= 0 && pi != onlyPreset) {
                continue;
            }
            NoiseGeneratorSettings st = Boot.settings(keys.get(pi));
            RandomState state = Boot.randomState(st, seed);
            Ctx c = new Ctx();
            c.preset = names[pi];
            c.height = st.noiseSettings().height();
            c.minY = st.noiseSettings().minY();
            c.rnd = new SplittableRandom(seed ^ (pi * 0x9E3779B97F4A7C15L));
            List<DensitySampler> found = new ArrayList<>();
            Set<IdKey> seen = new HashSet<>();
            NoiseRouter router = st.noiseRouter();
            for (var rc : NoiseRouter.class.getRecordComponents()) {
                Object v = rc.getAccessor().invoke(router);
                if (v instanceof DensityFunction df) {
                    walk(state.getSampler(df), seen, found, 0);
                }
            }
            int samplers = 0, shifted = 0, shiftb = 0, xyzSynth = 0, endIsland = 0;
            IdentityHashMap<Noise, Boolean> rawDone = new IdentityHashMap<>();
            for (DensitySampler s : found) {
                String cn = s.getClass().getName();
                classes.merge(cn.substring(cn.lastIndexOf('.') + 1), 1, Integer::sum);
                if (cn.endsWith("generator.NoiseFunction$Sampler")) {
                    Noise noise = (Noise) call(s, "noise");
                    double xz = (Double) call(s, "xzScale"), y = (Double) call(s, "yScale");
                    samplerCase(c, s, noise, xz, y, census);
                    samplers++;
                    if (rawDone.put(noise, true) == null) {
                        rawPoints(c, noise, block(noise, xz, y, 1.0f, new TreeMap<>()), c.preset);
                    }
                } else if (cn.endsWith("NoiseFunction$ShiftedXzSampler")) {
                    DensitySampler sx = (DensitySampler) call(s, "shiftX"), sz = (DensitySampler) call(s, "shiftZ");
                    Noise noise = (Noise) call(s, "noise");
                    double xz = (Double) call(s, "xzScale"), y = (Double) call(s, "yScale");
                    shiftedCase(c, "NoiseFunction$ShiftedXzSampler", s, sx, null, sz, noise, xz, y, census);
                    shifted++;
                    // the Xyz form is never reached by a preset: build one from the same real parts (shiftY = the shiftZ sampler)
                    DensitySampler xyz = (DensitySampler) xyzCtor.newInstance(sx, sz, sz, noise, xz, y);
                    shiftedCase(c, "NoiseFunction$ShiftedXyzSampler (built from real parts)", xyz, sx, sz, sz, noise, xz, y, census);
                    xyzSynth++;
                    if (rawDone.put(noise, true) == null) {
                        rawPoints(c, noise, block(noise, xz, y, 1.0f, new TreeMap<>()), c.preset);
                    }
                } else if (cn.endsWith("ShiftNoiseFunction$ShiftB$1")) {
                    Noise noise = (Noise) field(s.getClass(), "val$noise").get(s);
                    shiftBCase(c, s, noise, census);
                    shiftb++;
                } else if (cn.endsWith("EndIslandFunction$Sampler")) {
                    endIsland++;
                }
            }
            Boot.out(String.format("preset %-16s samplers found %d: NoiseFunction$Sampler %d, ShiftedXz %d (+%d Xyz built), ShiftB$1 %d, EndIsland %d (not built)",
                c.preset, found.size(), samplers, shifted, xyzSynth, shiftb, endIsland));
        }
        divisionSelfTest();
        Boot.out("noise stack census over all gated samplers: " + census);
        Boot.out("sampler classes seen in the compiled routers (all presets): " + classes);
        long cmp = 0, diff = 0;
        boolean ok = true;
        for (var e : TALLY.entrySet()) {
            long[] ct = CONTROL.get(e.getKey());
            String control = ct == null ? "-" : "control compared " + ct[0] + " different " + ct[1] + (ct[1] > 0 ? " (seen)" : " (NOT SEEN)");
            if (ct != null && ct[1] == 0) {
                ok = false;
            }
            Boot.out(String.format("%-72s compared %10d different %6d  %s", e.getKey(), e.getValue()[0], e.getValue()[1], control));
            if (!e.getKey().endsWith("stray writes")) {
                cmp += e.getValue()[0];
            }
            diff += e.getValue()[1];
            if (e.getValue()[1] != 0) {
                ok = false;
                Boot.out("    first difference: " + FIRST.get(e.getKey()));
            }
        }
        Boot.out(String.format("TOTAL compared %d (excluding the stray-write counters), different (including stray writes) %d, %.1f s", cmp, diff, (System.nanoTime() - t0) / 1e9));
        Boot.out(ok ? "noise gate: PASS" : "noise gate: FAIL");
        System.exit(ok ? 0 : 1);
    }
}
