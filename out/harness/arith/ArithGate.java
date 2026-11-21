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
import java.util.Random;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * Host gate of the arith front: the game's own sampler classes (reflection on the canonical
 * constructor, children replaced by stubs that fill the buffer from a prepared float array) against
 * the kernels of src/card/dp/arith.c (host build, libarith.so, called through java.lang.foreign),
 * bit for bit. Per operation: the count compared, the count different, the NaN lanes that differ only
 * in payload (counted equal, reported), and a control (one perturbed input must be seen).
 *
 * Args: libarith.so path, passes multiplier. Run from out/harness/arith/run (the game makes a logs dir).
 */
@SuppressWarnings("restricted")
public final class ArithGate {
    static final String P = "net.minecraft.world.level.levelgen.densityfunction.";
    static final Linker LINKER = Linker.nativeLinker();
    static SymbolLookup lib;
    static Arena arena;
    static MemorySegment estMode;
    static double scale = 1;
    static boolean failed;

    /** A child whose sampleVolume writes a prepared array. */
    static final class Stub implements DensitySampler {
        float[] data = new float[0];

        @Override
        public void sampleVolume(SamplerContext ctx, DensityBuffer buffer, DensityVolume volume) {
            for (int i = 0, n = volume.size(); i < n; i++) {
                buffer.set(i, data[i]);
            }
        }

        @Override
        public float sampleValue(SamplerContext ctx, int x, int y, int z) {
            throw new UnsupportedOperationException();
        }
    }

    interface Make { DensitySampler make(DensitySampler[] ch, Object[] pr) throws ReflectiveOperationException; }
    interface Draw { Object[] draw(Random r); }
    interface Put { void put(MemorySegment seg, Object[] pr); }

    /** One operation under test. */
    record Op(String name, int nin, String kernel, long paramBytes, boolean useEst, long minCompared, Draw draw, Make make, Put put) {}

    // ------------------------------------------------------------------ values
    static final float[] SPECIAL = {
        0f, -0f, Float.POSITIVE_INFINITY, Float.NEGATIVE_INFINITY, Float.NaN, Float.intBitsToFloat(0xFFC00000),
        Float.MIN_VALUE, -Float.MIN_VALUE, Float.MIN_NORMAL, -Float.MIN_NORMAL, Float.MAX_VALUE, -Float.MAX_VALUE,
        1f, -1f, 2f, -2f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, -2.5f, 3f, 24f, 0.25f, 8388608f, 8388607.5f, -8388608f,
        2147483648f, -2147483648f, 4294967296f, 1e10f, -1e10f, 0.49999997f, 0.5000001f, Float.intBitsToFloat(0x007FFFFF),
        Float.intBitsToFloat(0x00400000), Float.intBitsToFloat(0x3F7FFFFF), Float.intBitsToFloat(0x3F800001)
    };

    static float rbits(Random r) { return Float.intBitsToFloat(r.nextInt()); }

    static float normal(Random r, int lo, int hi) {
        int e = 127 + lo + r.nextInt(hi - lo + 1);
        return Float.intBitsToFloat((r.nextInt() & 0x807FFFFF) | (e << 23));
    }

    static float neighbour(Random r, float x) {
        return Float.intBitsToFloat(Float.floatToRawIntBits(x) + r.nextInt(5) - 2);
    }

    /** A float of the gate's mixture; pool holds values the operation compares against. */
    static float draw(Random r, float[] pool) {
        int k = r.nextInt(100);
        if (k < 14) return rbits(r);
        if (k < 24) return SPECIAL[r.nextInt(SPECIAL.length)];
        if (k < 30) return Float.intBitsToFloat(r.nextInt() & 0x807FFFFF); // denormal or zero
        if (k < 40) return (float) (r.nextInt(2001) - 1000) / (1 << r.nextInt(4)); // integers, halves, quarters
        if (k < 52 && pool.length > 0) return neighbour(r, pool[r.nextInt(pool.length)]);
        if (k < 60) return normal(r, -126, 126);
        return normal(r, -12, 12);
    }

    static float[] input(Random r, int n, float[] pool) {
        float[] a = new float[n];
        for (int i = 0; i < n; i++) a[i] = draw(r, pool);
        return a;
    }

    static float pfloat(Random r) { return draw(r, new float[0]); }

    static float[] floats(Object[] pr) {
        List<Float> l = new ArrayList<>();
        for (Object o : pr) if (o instanceof Float f) l.add(f);
        float[] a = new float[l.size()];
        for (int i = 0; i < a.length; i++) a[i] = l.get(i);
        return a;
    }

    // ------------------------------------------------------------------ the operations
    static Constructor<?> ctor(String cls) throws ClassNotFoundException {
        Constructor<?>[] cs = Class.forName(P + cls).getDeclaredConstructors();
        Constructor<?> best = cs[0];
        for (Constructor<?> c : cs) if (c.getParameterCount() > best.getParameterCount()) best = c;
        best.setAccessible(true);
        return best;
    }

    static DensitySampler inst(String cls, Object... args) throws ReflectiveOperationException {
        return (DensitySampler) ctor(cls).newInstance(args);
    }

    static Object roundType(int ordinal) throws ReflectiveOperationException {
        Class<?> t = Class.forName(P + "op.RoundFunction$Type");
        return t.getEnumConstants()[ordinal];
    }

    static final Draw NONE = r -> new Object[0];
    static final Put NOPUT = (s, p) -> s.set(ValueLayout.JAVA_INT, 0, 0);

    static Put floatsPut() {
        return (s, p) -> { for (int i = 0; i < p.length; i++) s.set(ValueLayout.JAVA_FLOAT, 4L * i, (Float) p[i]); };
    }

    static List<Op> ops() {
        List<Op> o = new ArrayList<>();
        long big = 10_000_000L, mid = 4_000_000L;
        String B = "op.BinaryFunction$", U = "op.UnaryFunction$";
        String[][] bin = { {"add", "AddSampler"}, {"sub", "SubSampler"}, {"mul", "MulSampler"}, {"div", "DivSampler"} };
        for (String[] b : bin) {
            o.add(new Op(b[0], 2, "dp_arith_" + b[0], 4, b[0].equals("div"), b[0].equals("div") ? big : mid, NONE,
                (c, p) -> inst(B + b[1], c[0], c[1]), NOPUT));
        }
        o.add(new Op("min", 2, "dp_arith_min", 4, false, mid, NONE,
            (c, p) -> inst(B + "MinSampler", c[0], c[1], Float.NEGATIVE_INFINITY), NOPUT));
        o.add(new Op("max", 2, "dp_arith_max", 4, false, mid, NONE,
            (c, p) -> inst(B + "MaxSampler", c[0], c[1], Float.POSITIVE_INFINITY), NOPUT));
        Draw one = r -> new Object[] { pfloat(r) };
        String[][] cst = { {"const_add", "ConstAddSampler", "L"}, {"const_sub", "ConstSubSampler", "R"}, {"const_mul", "ConstMulSampler", "L"},
            {"const_div", "ConstDivSampler", "R"}, {"const_min", "ConstMinSampler", "L"}, {"const_max", "ConstMaxSampler", "L"} };
        for (String[] c : cst) {
            boolean left = c[2].equals("L");
            o.add(new Op(c[0], 1, "dp_arith_" + c[0], 4, c[0].equals("const_div"), c[0].equals("const_div") ? big : mid, one,
                (ch, p) -> left ? inst(B + c[1], ch[0], p[0]) : inst(B + c[1], p[0], ch[0]), floatsPut()));
        }
        String[][] un = { {"abs", "AbsSampler"}, {"square", "SquareSampler"}, {"cube", "CubeSampler"}, {"negate", "NegateSampler"},
            {"reciprocal", "ReciprocalSampler"}, {"sign", "SignSampler"}, {"sqrt", "SqrtSampler"}, {"squeeze", "SqueezeSampler"} };
        for (String[] u : un) {
            boolean est = u[0].equals("reciprocal") || u[0].equals("sqrt") || u[0].equals("squeeze");
            o.add(new Op(u[0], 1, "dp_arith_" + u[0], 4, est, est ? big : mid, NONE, (c, p) -> inst(U + u[1], c[0]), NOPUT));
        }
        o.add(new Op("leakyrelu", 1, "dp_arith_leakyrelu", 4, false, mid, one,
            (c, p) -> inst(U + "LeakyReLUSampler", c[0], p[0]), floatsPut()));
        o.add(new Op("clamp", 1, "dp_arith_clamp", 8, false, mid, r -> new Object[] { pfloat(r), pfloat(r) },
            (c, p) -> inst("op.ClampFunction$Sampler", c[0], p[0], p[1]), floatsPut()));
        o.add(new Op("lerp", 3, "dp_arith_lerp", 4, false, mid, NONE,
            (c, p) -> inst("op.LerpFunction$Sampler", c[0], c[1], c[2]), NOPUT));
        o.add(new Op("lerp_cfirst", 2, "dp_arith_lerp_cfirst", 4, false, mid, one,
            (c, p) -> inst("op.LerpFunction$ConstFirstSampler", c[0], p[0], c[1]), floatsPut()));
        o.add(new Op("lerp_csecond", 2, "dp_arith_lerp_csecond", 4, false, mid, one,
            (c, p) -> inst("op.LerpFunction$ConstSecondSampler", c[0], c[1], p[0]), floatsPut()));
        o.add(new Op("rangechoice", 3, "dp_arith_rangechoice", 8, false, mid, r -> new Object[] { pfloat(r), pfloat(r) },
            (c, p) -> inst("op.RangeChoiceFunction$Sampler", c[0], p[0], p[1], c[1], c[2]), floatsPut()));
        o.add(new Op("rangechoice_const", 1, "dp_arith_rangechoice_const", 16, false, mid,
            r -> new Object[] { pfloat(r), pfloat(r), pfloat(r), pfloat(r) },
            (c, p) -> inst("op.RangeChoiceFunction$ConstSampler", c[0], p[0], p[1], p[2], p[3]), floatsPut()));
        o.add(new Op("singlethreshold", 3, "dp_arith_singlethreshold", 4, false, mid, one,
            (c, p) -> inst("op.IntervalSelectFunction$SingleThresholdSampler", c[0], p[0], c[1], c[2]), floatsPut()));
        o.add(new Op("constant", 0, "dp_arith_constant", 4, false, mid, one,
            (c, p) -> inst("generator.ConstantFunction$Sampler", p[0]), floatsPut()));
        for (int t = 0; t < 4; t++) {
            final int type = t;
            String nm = new String[] { "floor", "round", "ceil", "truncate" }[t];
            o.add(new Op("intmult_" + nm, 1, "dp_arith_intmult", 4, false, mid, r -> new Object[] { type },
                (c, p) -> inst("op.RoundFunction$IntegerMultipleSampler", roundType(type), c[0]),
                (s, p) -> s.set(ValueLayout.JAVA_INT, 0, type)));
            o.add(new Op("round_" + nm, 2, "dp_arith_round", 4, true, big, r -> new Object[] { type },
                (c, p) -> inst("op.RoundFunction$Sampler", roundType(type), c[0], c[1]),
                (s, p) -> s.set(ValueLayout.JAVA_INT, 0, type)));
        }
        // IntervalSelectFunction$Sampler: nthr thresholds, nsamp = nthr + 1 or nthr + 2 samplers
        for (int extra = 1; extra <= 2; extra++) {
            final int ex = extra;
            o.add(new Op("intervalselect_" + ex, -1, "dp_arith_intervalselect", 16 + 4 * 8, false, mid,
                r -> {
                    int nthr = 1 + r.nextInt(6);
                    Object[] pr = new Object[1 + nthr];
                    pr[0] = nthr;
                    for (int i = 0; i < nthr; i++) pr[1 + i] = pfloat(r);
                    return pr;
                },
                (c, p) -> {
                    int nthr = (Integer) p[0];
                    float[] thr = new float[nthr];
                    for (int i = 0; i < nthr; i++) thr[i] = (Float) p[1 + i];
                    DensitySampler[] s = new DensitySampler[nthr + ex];
                    System.arraycopy(c, 1, s, 0, s.length);
                    return inst("op.IntervalSelectFunction$Sampler", c[0], thr, s);
                },
                (s, p) -> {
                    int nthr = (Integer) p[0];
                    s.set(ValueLayout.JAVA_INT, 0, nthr);
                    s.set(ValueLayout.JAVA_INT, 4, nthr + ex);
                    s.set(ValueLayout.JAVA_INT, 8, 16);
                    s.set(ValueLayout.JAVA_INT, 12, 0);
                    for (int i = 0; i < nthr; i++) s.set(ValueLayout.JAVA_FLOAT, 16 + 4L * i, (Float) p[1 + i]);
                }));
        }
        return o;
    }

    // ------------------------------------------------------------------ running
    static int ninOf(Op op, Object[] pr) {
        if (op.nin() >= 0) return op.nin();
        int nthr = (Integer) pr[0];
        return 1 + nthr + (op.name().endsWith("_2") ? 2 : 1);
    }

    static MethodHandle handle(String sym) {
        return LINKER.downcallHandle(lib.find(sym).orElseThrow(), FunctionDescriptor.ofVoid(
            ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
    }

    static MemorySegment alloc(long bytes) { return arena.allocate(bytes, 64); }

    static float[] game(Op op, Object[] pr, float[][] ins, DensityVolume vol) throws ReflectiveOperationException {
        DensitySampler[] ch = new DensitySampler[ins.length];
        for (int i = 0; i < ins.length; i++) {
            Stub s = new Stub();
            s.data = ins[i];
            ch[i] = s;
        }
        DensitySampler g = op.make().make(ch, pr);
        DensityBuffer buf = DensityBuffer.createUnpooled(vol.size());
        g.sampleVolume(SamplerContext.EMPTY_UNCACHED, buf, vol);
        float[] out = new float[vol.size()];
        for (int i = 0; i < out.length; i++) out[i] = buf.get(i);
        return out;
    }

    static float[] kernel(MethodHandle h, Op op, Object[] pr, float[][] ins, DensityVolume vol, boolean alias, Random r) throws Throwable {
        int n = vol.size(), npad = (n + 15) & ~15;
        MemorySegment v = alloc(64);
        int[] f = { vol.sizeX(), vol.sizeY(), vol.sizeZ(), 0, 0, 0, 1, 1, 1, n, npad };
        for (int i = 0; i < f.length; i++) v.set(ValueLayout.JAVA_INT, 4L * i, f[i]);
        MemorySegment params = alloc(Math.max(64, op.paramBytes()));
        op.put().put(params, pr);
        MemorySegment ptrs = alloc(8L * Math.max(1, ins.length));
        MemorySegment[] regs = new MemorySegment[ins.length];
        for (int i = 0; i < ins.length; i++) {
            regs[i] = alloc(4L * npad);
            MemorySegment.copy(ins[i], 0, regs[i], ValueLayout.JAVA_FLOAT, 0, n);
            for (int j = n; j < npad; j++) regs[i].set(ValueLayout.JAVA_FLOAT, 4L * j, draw(r, new float[0]));
            ptrs.set(ValueLayout.ADDRESS, 8L * i, regs[i]);
        }
        MemorySegment out = alias && ins.length > 0 ? regs[0] : alloc(4L * npad);
        h.invokeExact(v, params, ptrs, out);
        float[] res = new float[n];
        MemorySegment.copy(out, ValueLayout.JAVA_FLOAT, 0, res, 0, n);
        return res;
    }

    static long compare(String tag, float[] k, float[] g, long[] nanOnly, float[][] ins, Object[] pr) {
        long diff = 0;
        for (int i = 0; i < k.length; i++) {
            int a = Float.floatToRawIntBits(k[i]), b = Float.floatToRawIntBits(g[i]);
            if (a == b) continue;
            if (Float.isNaN(k[i]) && Float.isNaN(g[i])) { nanOnly[0]++; continue; }
            if (diff++ < 3 && !tag.startsWith("control")) {
                StringBuilder sb = new StringBuilder("  DIFF " + tag + " lane " + i + " kernel " + Integer.toHexString(a) + " game " + Integer.toHexString(b) + " in");
                for (float[] in : ins) sb.append(' ').append(Integer.toHexString(Float.floatToRawIntBits(in[i])));
                sb.append(" params ").append(java.util.Arrays.toString(pr));
                out(sb.toString());
            }
        }
        return diff;
    }

    static void out(String s) { net.minecraft.server.Bootstrap.realStdoutPrintln(s); }

    static DensityVolume volume(Random r, boolean big) {
        int sx = 1 + r.nextInt(big ? 90 : 40), sy = 1 + r.nextInt(big ? 90 : 40), sz = 1 + r.nextInt(big ? 90 : 40);
        if (r.nextInt(3) == 0) { sx = 16; sy = 64 + r.nextInt(300); sz = 16; }
        return new DensityVolume(sx, sy, sz, -5 + r.nextInt(30), 3, 7, 1, 1, 1);
    }

    static void runOp(Op op, int mode) throws Throwable {
        MethodHandle h = handle(op.kernel());
        Random r = new Random(0xA417L * 31 + op.name().hashCode() * 17L + mode);
        long compared = 0, different = 0, aliasCompared = 0, aliasDifferent = 0, passes = 0;
        long[] nanOnly = new long[1];
        long target = (long) (op.minCompared() * scale) / (op.useEst() && mode != 0 ? 4 : 1);
        while (compared < target) {
            DensityVolume vol = volume(r, true);
            Object[] pr = op.draw().draw(r);
            int nin = ninOf(op, pr);
            float[] pool = floats(pr);
            float[][] ins = new float[nin][];
            for (int i = 0; i < nin; i++) ins[i] = input(r, vol.size(), pool);
            float[] g = game(op, pr, ins, vol);
            float[] k = kernel(h, op, pr, ins, vol, false, r);
            different += compare(op.name() + " m" + mode, k, g, nanOnly, ins, pr);
            compared += vol.size();
            if (passes % 4 == 0 && nin > 0) {
                float[] ka = kernel(h, op, pr, ins, vol, true, r);
                aliasDifferent += compare(op.name() + " alias", ka, g, nanOnly, ins, pr);
                aliasCompared += vol.size();
            }
            passes++;
        }
        // control: one input lane (or the constant) perturbed must be reported
        long seen = control(h, op, r);
        boolean bad = different != 0 || aliasDifferent != 0 || seen < 1;
        if (bad) failed = true;
        String m = op.useEst() ? " est-mode " + mode : "";
        out(String.format("%-20s%s compared %10d different %d | alias compared %9d different %d | NaN payload only %d | control differences seen %d (want >= 1)%s",
            op.name(), m, compared, different, aliasCompared, aliasDifferent, nanOnly[0], seen, bad ? "  FAIL" : ""));
    }


    /**
     * The control: one input lane (or, for an operation without inputs, the constant) is perturbed,
     * the kernel runs on it, and the answer is compared with the game's answer for the UNperturbed
     * input. The number of lanes reported must be at least 1; fresh parameters and inputs are drawn
     * until a perturbation changes the answer (a perturbed lane can leave a compare unchanged).
     */
    static long control(MethodHandle h, Op op, Random r) throws Throwable {
        float[] cand = { 123.5f, -7.25f, 0.37f, 1e9f, -0.0f, 3f, -1e-3f };
        for (int attempt = 0; attempt < 200; attempt++) {
            DensityVolume vol = volume(r, false);
            Object[] pr = op.draw().draw(r);
            int nin = ninOf(op, pr);
            float[] pool = floats(pr);
            float[][] ins = new float[nin][];
            for (int i = 0; i < nin; i++) ins[i] = input(r, vol.size(), pool);
            float[] g = game(op, pr, ins, vol);
            if (nin == 0) {
                Object[] pp = pr.clone();
                pp[0] = ((Float) pr[0]) + 1f;
                long d = compare("control", kernel(h, op, pp, ins, vol, false, r), g, new long[1], ins, pr);
                if (d > 0) return d;
                continue;
            }
            for (int lane = 0; lane < vol.size(); lane += 1 + vol.size() / 40) {
                float keep = ins[0][lane];
                for (float c : cand) {
                    ins[0][lane] = c;
                    float[] k2 = kernel(h, op, pr, ins, vol, false, r);
                    ins[0][lane] = keep;
                    long d = compare("control", k2, g, new long[1], ins, pr);
                    if (d > 0) return d;
                }
            }
        }
        return 0;
    }

    public static void main(String[] args) throws Throwable {
        net.minecraft.SharedConstants.tryDetectVersion();
        Boot.lookup();
        arena = Arena.global();
        lib = SymbolLookup.libraryLookup(Path.of(args[0]), arena);
        scale = args.length > 1 ? Double.parseDouble(args[1]) : 1;
        estMode = lib.find("arith_est_mode").orElseThrow().reinterpret(4);
        out("arith gate: " + args[0] + ", scale " + scale + ", game " + net.minecraft.SharedConstants.getCurrentVersion().name());
        for (Op op : ops()) {
            if (op.useEst()) {
                for (int mode = 0; mode <= 6; mode++) {
                    estMode.set(ValueLayout.JAVA_INT, 0, mode);
                    runOp(op, mode);
                }
                estMode.set(ValueLayout.JAVA_INT, 0, 0);
            } else {
                runOp(op, 0);
            }
        }
        out(failed ? "RESULT FAIL" : "RESULT PASS");
        System.exit(failed ? 1 : 0);
    }
}
