import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import io.github.lasimeri.phioffload.dp.flatten.SamplerTree;
import java.io.PrintWriter;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.lang.reflect.RecordComponent;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.function.Function;
import net.minecraft.util.CubicSpline;
import net.minecraft.util.Interval;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * The gate of the flattener. For every preset and router function: flatten the compiled sampler
 * tree, then evaluate the PROGRAM in Java, node by node in program order, each node by the game's
 * own sampler object for that node with its children replaced by stubs that return the registers
 * already computed, and compare the root register with the game's whole-tree sampleVolume, bit for
 * bit (Float.floatToRawIntBits), over chunk volumes and coarse volumes. The stubs also check that
 * the volume the game asks for is the volume the program's domain says.
 *
 * Also written for the C side (ftest.c): every block, the volumes of every domain per request
 * volume, and the liveness numbers of the Java simulation of dp_run.
 */
public final class Gate {
    static final String[] NAMES = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
    static final String[] FUNCS = {"temperature", "vegetation", "continents", "erosion", "depth", "ridges", "chunkSurfaceLevel", "finalDensity"};
    static PrintWriter idx;
    static PrintWriter vlog;
    static Path outDir;

    static void say(String s) {
        Boot.out(s);
    }

    // ------------------------------------------------------------------------------ rebuild

    static final class Opaque extends Exception {
        private static final long serialVersionUID = 1L;

        Opaque(String m) {
            super(m);
        }
    }

    static Object accessor(Object o, RecordComponent rc) throws ReflectiveOperationException {
        Method m = rc.getAccessor();
        m.setAccessible(true);
        return m.invoke(o);
    }

    static Object field(Object o, String name) throws ReflectiveOperationException {
        for (Field f : SamplerTree.fields(o.getClass())) {
            if (f.getName().equals(name)) {
                return f.get(o);
            }
        }
        throw new NoSuchFieldException(name);
    }

    static CubicSpline<?> findSpline(Object o, int depth) throws ReflectiveOperationException {
        if (o instanceof CubicSpline<?> cs) {
            return cs;
        }
        if (o == null || depth > 3) {
            return null;
        }
        for (Field f : SamplerTree.fields(o.getClass())) {
            if (!f.getType().isPrimitive()) {
                CubicSpline<?> r = findSpline(f.get(o), depth + 1);
                if (r != null) {
                    return r;
                }
            }
        }
        return null;
    }

    /** The game's sampler for one node with every child replaced; repl maps an original child to its stub. */
    static DensitySampler rebuild(DensitySampler orig, IdentityHashMap<Object, DensitySampler> repl) throws ReflectiveOperationException, Opaque {
        Class<?> c = orig.getClass();
        if (c.isRecord()) {
            RecordComponent[] rcs = c.getRecordComponents();
            Object[] args = new Object[rcs.length];
            Class<?>[] types = new Class<?>[rcs.length];
            for (int i = 0; i < rcs.length; i++) {
                types[i] = rcs[i].getType();
                Object v = accessor(orig, rcs[i]);
                if (v instanceof DensitySampler s) {
                    v = repl.get(s);
                    if (v == null) {
                        throw new Opaque("child of " + c.getSimpleName() + " not in the program");
                    }
                } else if (v instanceof DensitySampler[] arr) {
                    DensitySampler[] n = new DensitySampler[arr.length];
                    for (int k = 0; k < arr.length; k++) {
                        n[k] = repl.get(arr[k]);
                        if (n[k] == null) {
                            throw new Opaque("array child of " + c.getSimpleName() + " not in the program");
                        }
                    }
                    v = n;
                }
                args[i] = v;
            }
            Constructor<?> k = c.getDeclaredConstructor(types);
            k.setAccessible(true);
            return (DensitySampler) k.newInstance(args);
        }
        if (c.getName().contains("SplineFunction$Sampler")) {
            return rebuildSpline(orig, repl);
        }
        throw new Opaque(c.getName() + " is not a record");
    }

    /** The spline sampler rebuilt through its own constructor with proxy density functions whose compiled sampler is the stub. */
    static DensitySampler rebuildSpline(DensitySampler orig, IdentityHashMap<Object, DensitySampler> repl) throws ReflectiveOperationException, Opaque {
        CubicSpline<?> spline = findSpline(field(orig, "sampler"), 0);
        if (spline == null) {
            throw new Opaque("no spline in the spline sampler");
        }
        Class<?> coordClass = Class.forName("net.minecraft.world.level.levelgen.densityfunction.op.SplineFunction$Coordinate");
        Constructor<?> coordCtor = coordClass.getDeclaredConstructor(DensityFunction.class);
        coordCtor.setAccessible(true);
        IdentityHashMap<Object, Object> byIndex = new IdentityHashMap<>();
        java.util.HashMap<Integer, Object> proxies = new java.util.HashMap<>();
        Function<Object, Object> map = sc -> {
            try {
                int index = ((Number) field(sc, "index")).intValue();
                Object proxy = proxies.get(index);
                if (proxy == null) {
                    DensitySampler stub = repl.get(field(sc, "sampler"));
                    if (stub == null) {
                        throw new IllegalStateException("spline coordinate not in the program");
                    }
                    Interval range = (Interval) field(sc, "range");
                    InvocationHandler h = (p, m, a) -> switch (m.getName()) {
                        case "compileSampler" -> stub;
                        case "range" -> range;
                        case "hashCode" -> System.identityHashCode(p);
                        case "equals" -> p == a[0];
                        case "toString" -> "proxy#" + index;
                        default -> throw new UnsupportedOperationException(m.getName());
                    };
                    proxy = Proxy.newProxyInstance(DensityFunction.class.getClassLoader(), new Class<?>[] {DensityFunction.class}, h);
                    proxies.put(index, proxy);
                }
                return coordCtor.newInstance(proxy);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException(e);
            }
        };
        Method mc = CubicSpline.class.getMethod("mapCoordinates", Function.class);
        Object mapped = mc.invoke(spline, map);
        Constructor<?> k = orig.getClass().getDeclaredConstructor(DensityFunction.CompileContext.class, CubicSpline.class);
        k.setAccessible(true);
        byIndex.clear();
        return (DensitySampler) k.newInstance(null, mapped);
    }

    // ------------------------------------------------------------------------------ run the program in Java

    static long opaqueNodes;
    static String firstOpaque = "";

    static float[] evalNode(Flattener.Result r, int n, float[][] regs, DensityVolume[] vols) throws ReflectiveOperationException {
        DensityVolume v = vols[r.dom[n]];
        DensityBuffer buf = DensityBuffer.createUnpooled(v.size());
        DensitySampler use = r.sampler[n];
        if (r.op[n] != Flattener.OP_HOST && r.inputs[n].length > 0) {
            IdentityHashMap<Object, DensitySampler> repl = new IdentityHashMap<>();
            for (int k = 0; k < r.inputs[n].length; k++) {
                repl.put(r.inputSamplers[n][k], new Stub(regs[r.inputs[n][k]], vols[r.inDom[n]], SamplerTree.className(r.sampler[n]) + "#" + n + " in " + k));
            }
            try {
                use = rebuild(r.sampler[n], repl);
            } catch (Opaque e) {
                opaqueNodes++;
                if (firstOpaque.isEmpty()) {
                    firstOpaque = e.getMessage();
                }
            }
        }
        use.sampleVolume(SamplerContext.EMPTY_UNCACHED, buf, v);
        float[] out = new float[v.size()];
        for (int i = 0; i < out.length; i++) {
            out[i] = buf.get(i);
        }
        return out;
    }

    /** Runs the program node by node; the register of the root. perturb: node whose register gets +1.0f at element perturbAt after it is computed (or -1). */
    static float[] runProgram(Flattener.Result r, DensityVolume request, int perturb, int perturbAt) throws ReflectiveOperationException {
        DensityVolume[] vols = r.volumes(request);
        int nn = r.nodeCount;
        int[] lu = new int[nn];
        for (int n = 0; n < nn; n++) {
            lu[n] = n;
        }
        for (int n = 0; n < nn; n++) {
            for (int i : r.inputs[n]) {
                lu[i] = n;
            }
        }
        float[][] regs = new float[nn][];
        for (int n = 0; n < nn; n++) {
            regs[n] = evalNode(r, n, regs, vols);
            if (n == perturb) {
                regs[n][perturbAt % regs[n].length] += 1.0f;
            }
            for (int i : r.inputs[n]) {
                if (lu[i] == n && i != r.root) {
                    regs[i] = null;
                }
            }
        }
        return regs[r.root];
    }

    /** The liveness of dp_run, simulated: peak live registers and floats, in-place reuses, aliases. */
    static long[] simulate(Flattener.Result r, DensityVolume request) {
        DensityVolume[] vols = r.volumes(request);
        int nn = r.nodeCount;
        int[] lu = new int[nn];
        int[] rg = new int[nn];
        int[] ref = new int[nn];
        long[] rsz = new long[nn];
        boolean[] rhost = new boolean[nn];
        for (int n = 0; n < nn; n++) {
            lu[n] = n;
            rg[n] = -1;
        }
        for (int n = 0; n < nn; n++) {
            for (int i : r.inputs[n]) {
                lu[i] = n;
            }
        }
        lu[r.root] = Integer.MAX_VALUE;
        long nlive = 0;
        long flive = 0;
        long peakLive = 0;
        long peakFloats = 0;
        long inplace = 0;
        long aliases = 0;
        long hosts = 0;
        for (int n = 0; n < nn; n++) {
            int op = r.op[n];
            long size = pad16(vols[r.dom[n]]);
            int reg = -1;
            if (op == Flattener.OP_HOST) {
                reg = n;
                rhost[n] = true;
                rsz[n] = size;
                hosts++;
            } else if (op == Flattener.OP_CACHE || op == Flattener.OP_BLEND_DENSITY || op == Flattener.OP_CONTEXT) {
                reg = rg[r.inputs[n][0]];
                aliases++;
            } else {
                if (op >= Flattener.OP_ADD && op <= Flattener.OP_INTERVAL_SINGLE) {
                    for (int j = 0; j < r.inputs[n].length && reg < 0; j++) {
                        int i = r.inputs[n][j];
                        int c = rg[i];
                        if (lu[i] == n && ref[c] == 1 && !rhost[c] && rsz[c] == size) {
                            reg = c;
                        }
                    }
                    if (reg >= 0) {
                        inplace++;
                    }
                }
                if (reg < 0) {
                    reg = n;
                    rsz[n] = size;
                }
            }
            rg[n] = reg;
            if (ref[reg]++ == 0) {
                nlive++;
                flive += rsz[reg];
            }
            peakLive = Math.max(peakLive, nlive);
            peakFloats = Math.max(peakFloats, flive);
            int[] ins = r.inputs[n];
            for (int j = 0; j < ins.length; j++) {
                boolean dup = false;
                for (int k = 0; k < j; k++) {
                    dup |= ins[k] == ins[j];
                }
                if (dup || lu[ins[j]] != n) {
                    continue;
                }
                int c = rg[ins[j]];
                if (--ref[c] == 0) {
                    nlive--;
                    flive -= rsz[c];
                }
            }
            if (lu[n] == n && --ref[reg] == 0) {
                nlive--;
                flive -= rsz[reg];
            }
        }
        return new long[] {peakLive, peakFloats, inplace, aliases, hosts};
    }

    static long pad16(DensityVolume v) {
        return ((long) v.sizeX() * v.sizeY() * v.sizeZ() + 15) & ~15L;
    }

    // ------------------------------------------------------------------------------ params round trip

    static long paramsCompared;
    static long paramsDifferent;
    static String firstParamDiff = "";

    static void pcmp(String what, boolean ok) {
        paramsCompared++;
        if (!ok) {
            paramsDifferent++;
            if (firstParamDiff.isEmpty()) {
                firstParamDiff = what;
            }
        }
    }

    static float ff(Object o, String n) throws ReflectiveOperationException {
        return ((Number) field(o, n)).floatValue();
    }

    static boolean same(float a, float b) {
        return Float.floatToRawIntBits(a) == Float.floatToRawIntBits(b);
    }

    static void checkParams(Flattener.Result r, int n) throws ReflectiveOperationException {
        ByteBuffer b = ByteBuffer.wrap(r.block).order(ByteOrder.LITTLE_ENDIAN);
        int nodeAt = b.getInt(16) + 64 * n;
        int pa = b.getInt(24) + b.getInt(nodeAt + 16);
        Object s = r.sampler[n];
        String cn = SamplerTree.className(s) + "#" + n;
        int op = r.op[n];
        switch (op) {
            case Flattener.OP_CONSTANT -> pcmp(cn, same(b.getFloat(pa), ff(s, "value")));
            case Flattener.OP_CONST_ADD, Flattener.OP_CONST_SUB, Flattener.OP_CONST_MUL, Flattener.OP_CONST_DIV, Flattener.OP_CONST_MIN, Flattener.OP_CONST_MAX ->
                pcmp(cn, same(b.getFloat(pa), ff(s, field(s, "left") instanceof Number ? "left" : "right")));
            case Flattener.OP_MIN -> pcmp(cn, same(b.getFloat(pa), ff(s, "rightMinValue")));
            case Flattener.OP_MAX -> pcmp(cn, same(b.getFloat(pa), ff(s, "rightMaxValue")));
            case Flattener.OP_LEAKY_RELU -> pcmp(cn, same(b.getFloat(pa), ff(s, "negativeFactor")));
            case Flattener.OP_CLAMP -> pcmp(cn, same(b.getFloat(pa), ff(s, "min")) && same(b.getFloat(pa + 4), ff(s, "max")));
            case Flattener.OP_LERP_CONST_FIRST -> pcmp(cn, same(b.getFloat(pa), ff(s, "first")));
            case Flattener.OP_LERP_CONST_SECOND -> pcmp(cn, same(b.getFloat(pa), ff(s, "second")));
            case Flattener.OP_RANGE_CHOICE -> pcmp(cn, same(b.getFloat(pa), ff(s, "minInclusive")) && same(b.getFloat(pa + 4), ff(s, "maxExclusive")));
            case Flattener.OP_RANGE_CHOICE_CONST -> pcmp(cn, same(b.getFloat(pa), ff(s, "minInclusive")) && same(b.getFloat(pa + 4), ff(s, "maxExclusive"))
                && same(b.getFloat(pa + 8), ff(s, "whenInRange")) && same(b.getFloat(pa + 12), ff(s, "whenOutOfRange")));
            case Flattener.OP_INTERVAL_SINGLE -> pcmp(cn, same(b.getFloat(pa), ff(s, "threshold")));
            case Flattener.OP_INTERVAL_SELECT -> {
                float[] thr = (float[]) field(s, "thresholds");
                boolean ok = b.getInt(pa) == thr.length && b.getInt(pa + 4) == thr.length + 1;
                for (int i = 0; i < thr.length; i++) {
                    ok &= same(b.getFloat(pa + b.getInt(pa + 8) + 4 * i), thr[i]);
                }
                pcmp(cn, ok);
            }
            case Flattener.OP_NOISE, Flattener.OP_NOISE_SHIFTED_XZ, Flattener.OP_NOISE_SHIFTED_XYZ -> pcmp(cn, b.getInt(pa) == 0x53504E44 && b.getInt(pa + 8) >= 1
                && b.getDouble(pa + 16) == ((Number) field(s, "xzScale")).doubleValue() && b.getDouble(pa + 24) == ((Number) field(s, "yScale")).doubleValue()
                && b.getFloat(pa + 32) == 1.0f);
            case Flattener.OP_SHIFT_B -> pcmp(cn, b.getInt(pa) == 0x53504E44 && b.getInt(pa + 8) >= 1 && b.getDouble(pa + 16) == 0.25 && b.getDouble(pa + 24) == 0.25 && b.getFloat(pa + 32) == 4.0f);
            case Flattener.OP_GRADIENT_CLAMPED, Flattener.OP_GRADIENT_REPEAT, Flattener.OP_GRADIENT_MIRRORED -> pcmp(cn,
                b.getInt(pa) == op - Flattener.OP_GRADIENT_CLAMPED && b.getInt(pa + 4) == ((Enum<?>) field(s, "axis")).ordinal() && b.getInt(pa + 8) == ((Number) field(s, "fromCoordinate")).intValue()
                    && same(b.getFloat(pa + 20), ff(s, "fromValue")) && same(b.getFloat(pa + 24), ff(s, "coordinateFactor"))
                    && (op == Flattener.OP_GRADIENT_CLAMPED ? b.getInt(pa + 12) == ((Number) field(s, "minCoordinate")).intValue()
                        && b.getInt(pa + 16) == ((Number) field(s, "maxCoordinate")).intValue() : b.getInt(pa + 12) == ((Number) field(s, "coordinateRange")).intValue()));
            case Flattener.OP_ROUND, Flattener.OP_ROUND_INT_MULTIPLE -> pcmp(cn, b.getInt(pa) == ((Enum<?>) field(s, "type")).ordinal());
            case Flattener.OP_CACHE -> pcmp(cn, b.getInt(pa) == ((Number) field(s, "id")).intValue());
            case Flattener.OP_INTERPOLATED -> pcmp(cn, b.getInt(pa) == ((Number) field(s, "cellSizeXz")).intValue() && b.getInt(pa + 4) == ((Number) field(s, "cellSizeY")).intValue()
                && same(b.getFloat(pa + 8), ff(s, "cellSizeXzInv")) && same(b.getFloat(pa + 12), ff(s, "cellSizeYInv")));
            case Flattener.OP_SLICE_Y -> pcmp(cn, b.getInt(pa) == 1 && b.getInt(pa + 8) == ((Number) field(s, "y")).intValue());
            case Flattener.OP_SLICE_X -> pcmp(cn, b.getInt(pa) == 0 && b.getInt(pa + 4) == ((Number) field(s, "x")).intValue());
            case Flattener.OP_SLICE_Z -> pcmp(cn, b.getInt(pa) == 2 && b.getInt(pa + 12) == ((Number) field(s, "z")).intValue());
            case Flattener.OP_SLICE_XZ -> pcmp(cn, b.getInt(pa) == 3 && b.getInt(pa + 4) == ((Number) field(s, "x")).intValue() && b.getInt(pa + 12) == ((Number) field(s, "z")).intValue());
            case Flattener.OP_SPLINE -> {
                byte[] want;
                try {
                    want = io.github.lasimeri.phioffload.dp.spline.SplineFlattener.flatten(r.sampler[n]).params;
                } catch (io.github.lasimeri.phioffload.dp.spline.SplineFlattener.NotOffloadable e) {
                    want = new byte[0];
                }
                int len = b.getInt(nodeAt + 20);
                byte[] have = new byte[len];
                System.arraycopy(r.block, pa, have, 0, len);
                pcmp(cn, java.util.Arrays.equals(have, want) && b.getInt(pa) == 0x314C5053);
            }
            default -> {
            }
        }
    }


    // ------------------------------------------------------------------------------ volumes

    static List<DensityVolume> volumes(NoiseGeneratorSettings s) {
        List<DensityVolume> out = new ArrayList<>();
        int minY = s.noiseSettings().minY();
        int h = s.noiseSettings().height();
        out.add(Boot.chunkVolume(s, 3, -7));
        out.add(Boot.chunkVolume(s, 0, 0));
        out.add(Boot.chunkVolume(s, -1, -1));
        long x = 12345;
        for (int i = 3; i < 20; i++) {
            x = x * 6364136223846793005L + 1442695040888963407L;
            int cx = (int) ((x >>> 33) % 1201) - 600;
            x = x * 6364136223846793005L + 1442695040888963407L;
            int cz = (int) ((x >>> 33) % 1201) - 600;
            out.add(Boot.chunkVolume(s, cx, cz));
        }
        out.add(Boot.chunkVolume(s, 1875000, -1875000));
        for (int i = 0; i < 3; i++) {
            out.add(new DensityVolume(4, h / 4, 4, (i * 37 - 40) * 16, minY, (i * -53 + 11) * 16, 4, 4, 4));
        }
        for (int i = 0; i < 3; i++) {
            out.add(new DensityVolume(2, h / 8, 2, (i * 29 - 31) * 16, minY, (i * -71 + 5) * 16, 8, 8, 8));
        }
        out.add(new DensityVolume(7, 40, 9, 5, minY + 3, -13, 1, 1, 1));
        out.add(new DensityVolume(11, 17, 6, -22, minY + 1, 41, 2, 3, 5));
        return out;
    }

    static void writeVolumes(String name, Flattener.Result r, List<DensityVolume> vs) {
        for (int i = 0; i < vs.size(); i++) {
            DensityVolume[] dv = r.volumes(vs.get(i));
            for (int d = 0; d < dv.length; d++) {
                DensityVolume v = dv[d];
                vlog.println("V " + name + " " + i + " " + d + " " + v.sizeX() + " " + v.sizeY() + " " + v.sizeZ() + " " + v.minBlockX() + " " + v.minBlockY() + " "
                    + v.minBlockZ() + " " + v.stepBlockX() + " " + v.stepBlockY() + " " + v.stepBlockZ());
            }
        }
    }

    // ------------------------------------------------------------------------------ main

    static long grandCompared;
    static long grandDifferent;
    static long grandControlFail;
    static int combos;

    static void gateOne(String preset, NoiseGeneratorSettings settings, RandomState state, String fn, boolean fold) throws Exception {
        DensityFunction df = (DensityFunction) NoiseRouter.class.getMethod(fn).invoke(settings.noiseRouter());
        DensitySampler root = Boot.sampler(state, df);
        Flattener.Result r = Flattener.flatten(root, fold);
        String name = preset + "-" + fn + (fold ? "-fold" : "");
        Files.write(outDir.resolve(name + ".dpb"), r.block);
        List<DensityVolume> vs = volumes(settings);
        writeVolumes(name, r, vs);
        long[] sim = simulate(r, vs.get(0));
        idx.println("P " + name + " " + name + ".dpb " + r.nodeCount + " " + r.domCount + " " + r.hostCount + " " + sim[0] + " " + sim[1] + " " + sim[2] + " " + sim[3] + " " + sim[4]
            + " " + vs.size());
        for (int i = 0; i < vs.size(); i++) {
            DensityVolume v = vs.get(i);
            idx.println("Q " + name + " " + i + " " + v.sizeX() + " " + v.sizeY() + " " + v.sizeZ() + " " + v.minBlockX() + " " + v.minBlockY() + " " + v.minBlockZ() + " "
                + v.stepBlockX() + " " + v.stepBlockY() + " " + v.stepBlockZ());
        }
        paramsCompared = 0;
        paramsDifferent = 0;
        for (int n = 0; n < r.nodeCount; n++) {
            checkParams(r, n);
        }
        long compared = 0;
        long different = 0;
        long stubCallsBefore = Stub.calls;
        long mismBefore = Stub.mismatches;
        long opaqueBefore = opaqueNodes;
        int volsDone = 0;
        int gameThrew = 0;
        long t0 = System.nanoTime();
        for (int i = 0; i < vs.size(); i++) {
            DensityVolume v = vs.get(i);
            float[] whole;
            try {
                DensityBuffer buf = DensityBuffer.createUnpooled(v.size());
                root.sampleVolume(SamplerContext.EMPTY_UNCACHED, buf, v);
                whole = new float[v.size()];
                for (int k = 0; k < whole.length; k++) {
                    whole[k] = buf.get(k);
                }
            } catch (RuntimeException e) {
                gameThrew++;
                continue;
            }
            float[] got = runProgram(r, v, -1, 0);
            if (got.length != whole.length) {
                different += Math.max(got.length, whole.length);
                compared += Math.max(got.length, whole.length);
                continue;
            }
            for (int k = 0; k < whole.length; k++) {
                if (Float.floatToRawIntBits(whole[k]) != Float.floatToRawIntBits(got[k])) {
                    different++;
                }
            }
            compared += whole.length;
            volsDone++;
            if (i == 0) {
                // control a: the root register perturbed by one: exactly one float must differ
                float[] bad = got.clone();
                bad[bad.length / 2] += 1.0f;
                long d = 0;
                for (int k = 0; k < whole.length; k++) {
                    d += Float.floatToRawIntBits(whole[k]) != Float.floatToRawIntBits(bad[k]) ? 1 : 0;
                }
                // control b: node 0 (a leaf) perturbed inside the run: how many floats of the root change
                int pn = r.inputs[r.root].length > 0 ? r.inputs[r.root][0] : r.root;
                float[] prop = runProgram(r, v, pn, whole.length / 3);
                long dp = 0;
                for (int k = 0; k < whole.length; k++) {
                    dp += Float.floatToRawIntBits(whole[k]) != Float.floatToRawIntBits(prop[k]) ? 1 : 0;
                }
                boolean ok = d == 1;
                if (!ok) {
                    grandControlFail++;
                }
                say(String.format("   control %-30s root perturbed: %d of %d floats reported (must be 1) %s; root input node perturbed: %d floats of the root changed", name, d, whole.length,
                    ok ? "OK" : "FAILED", dp));
            }
        }
        long realCompared = 0;
        long realDifferent = 0;
        if (fold) {
            int[][] cs = {{3, -7}, {0, 0}, {-41, 23}};
            for (int[] c : cs) {
                try (NoiseChunk chunk = Boot.noiseChunk(settings, state, c[0], c[1])) {
                    DensityVolume cv = chunk.volume();
                    DensityBuffer rb = DensityBuffer.createUnpooled(cv.size());
                    chunk.cachingSamplers().get(df).sampleVolume(rb, cv);
                    float[] got = runProgram(r, cv, -1, 0);
                    for (int k = 0; k < cv.size(); k++) {
                        realDifferent += Float.floatToRawIntBits(rb.get(k)) != Float.floatToRawIntBits(got[k]) ? 1 : 0;
                    }
                    realCompared += cv.size();
                }
            }
            say(String.format("   real NoiseChunk context (beardifier empty, caches on, no blender), 3 chunks: compared %d different %d", realCompared, realDifferent));
        }
        double secs = (System.nanoTime() - t0) / 1e9;
        long mism = Stub.mismatches - mismBefore;
        int hostN = 0;
        StringBuilder reasons = new StringBuilder();
        for (int n = 0; n < r.nodeCount; n++) {
            if (r.op[n] == Flattener.OP_HOST) {
                hostN++;
                reasons.append(SamplerTree.className(r.sampler[n]).replace("Function", "")).append(' ');
            }
        }
        say(String.format("%-14s %-18s %-5s nodes %3d domains %2d host %2d | volumes %2d/%2d (game threw %d) compared %10d different %d | domain mismatches %d stub calls %d opaque %d | params compared %d different %d | %.1f s",
            preset, fn, fold ? "fold" : "host", r.nodeCount, r.domCount, hostN, volsDone, vs.size(), gameThrew, compared, different, mism, Stub.calls - stubCallsBefore, opaqueNodes - opaqueBefore,
            paramsCompared, paramsDifferent, secs));
        if (hostN > 0) {
            say("   host nodes: " + reasons);
        }
        if (mism > 0) {
            say("   first domain mismatch: " + Stub.firstMismatch);
        }
        if (paramsDifferent > 0) {
            say("   first params difference: " + firstParamDiff);
        }
        grandCompared += compared + realCompared;
        grandDifferent += realDifferent;
        grandDifferent += different + mism + (opaqueNodes - opaqueBefore) + paramsDifferent;
        combos++;
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        outDir = Path.of(args.length > 0 ? args[0] : "blocks");
        Files.createDirectories(outDir);
        idx = new PrintWriter(Files.newBufferedWriter(outDir.resolve("index.txt")));
        vlog = new PrintWriter(Files.newBufferedWriter(outDir.resolve("volumes.txt")));
        List<net.minecraft.resources.ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        String only = args.length > 1 ? args[1] : null;
        Thread t = new Thread(null, () -> {
            try {
                for (int k = 0; k < NAMES.length; k++) {
                    if (only != null && !only.equals(NAMES[k])) {
                        continue;
                    }
                    NoiseGeneratorSettings settings = Boot.settings(keys.get(k));
                    RandomState state = Boot.randomState(settings, 20261115L + 7 * k);
                    for (String fn : FUNCS) {
                        gateOne(NAMES[k], settings, state, fn, false);
                        gateOne(NAMES[k], settings, state, fn, true);
                    }
                }
            } catch (Exception e) {
                e.printStackTrace();
                System.exit(2);
            }
        }, "gate", 256L << 20);
        t.start();
        t.join();
        idx.close();
        vlog.close();
        say(String.format("GATE flatten-java: %d preset x function programs, compared %d floats (plus domain, opaque and params checks), different %d, control failures %d -> %s", combos,
            grandCompared, grandDifferent, grandControlFail, grandDifferent == 0 && grandControlFail == 0 ? "PASS" : "FAIL"));
        System.exit(grandDifferent == 0 && grandControlFail == 0 ? 0 : 1);
    }
}
