package io.github.lasimeri.phioffload.dp.flatten;

import io.github.lasimeri.phioffload.dp.link.NoiseReader;
import io.github.lasimeri.phioffload.dp.spline.SplineFlattener;
import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * The flattener: the game's compiled sampler tree (rooted at one DensitySampler) to the program
 * block of src/card/dp/flatten.h. Plain Java, no mixins, no game state: it reads the sampler
 * objects by reflection (SamplerTree) and writes bytes.
 *
 * What it does, in order of the structure it builds:
 *  - Domains. Slice and interpolated samplers evaluate their input on a volume of their own; the
 *    flattener gives each such volume a domain record (parent, kind, constants) and a node lives in
 *    the domain its volume belongs to. deriveVolume mirrors dp_vol_derive of flatten.c.
 *  - Nodes. One node per (sampler object, domain): identity dedup, so a sampler reached through
 *    several parents is emitted once; the order is post-order, so every input precedes its user.
 *  - Params. Per class, raw little-endian bytes at 64-byte aligned offsets of the params area. The
 *    params of a node are exactly the params struct its kernel reads (docs/fronts/link.md has the table):
 *    arith, interp, spline (SplineFlattener) and noise (NoiseBlock through NoiseReader, the whole
 *    block with its permutation tables, one copy for equal blocks). Equal params blocks of different
 *    nodes share one offset.
 *  - Host nodes. A ContextBoundSampler, FindTopSurface (it samples point by point at a data
 *    dependent height), a class with no opcode and a node with more than 8 inputs become DP_OP_HOST
 *    with no inputs: the host fills that register.
 *
 * The program is valid for the empty SamplerContext (no structures, no blender).
 */
public final class Flattener {
    private Flattener() {}

    public static final int MAGIC = 0x50444850;
    public static final int VERSION = 1;
    public static final int MAX_NODES = 1024;
    public static final int MAX_DOMS = 64;
    public static final int MAX_IN = 8;

    public static final int OP_HOST = 0, OP_CACHE = 1, OP_CONSTANT = 2, OP_NOISE = 3, OP_NOISE_SHIFTED_XZ = 4, OP_NOISE_SHIFTED_XYZ = 5, OP_SHIFT_B = 6,
        OP_END_ISLAND = 7, OP_DISTANCE_TO_POINT = 8, OP_GRADIENT_CLAMPED = 9, OP_GRADIENT_REPEAT = 10, OP_GRADIENT_MIRRORED = 11, OP_ADD = 16, OP_SUB = 17,
        OP_MUL = 18, OP_DIV = 19, OP_MIN = 20, OP_MAX = 21, OP_CONST_ADD = 22, OP_CONST_SUB = 23, OP_CONST_MUL = 24, OP_CONST_DIV = 25, OP_CONST_MIN = 26,
        OP_CONST_MAX = 27, OP_ABS = 32, OP_SQUARE = 33, OP_CUBE = 34, OP_SQRT = 35, OP_NEGATE = 36, OP_RECIPROCAL = 37, OP_SQUEEZE = 38, OP_LOG = 39,
        OP_SIGN = 40, OP_LEAKY_RELU = 41, OP_CLAMP = 48, OP_LERP = 49, OP_LERP_CONST_FIRST = 50, OP_LERP_CONST_SECOND = 51, OP_POW = 52,
        OP_POW_CONST_BASE = 53, OP_POW_CONST_EXP = 54, OP_RANGE_CHOICE = 55, OP_RANGE_CHOICE_CONST = 56, OP_ROUND = 57, OP_ROUND_INT_MULTIPLE = 58,
        OP_INTERVAL_SELECT = 59, OP_INTERVAL_SINGLE = 60, OP_SPLINE = 61, OP_INTERPOLATED = 62, OP_SLICE_X = 63, OP_SLICE_Y = 64, OP_SLICE_Z = 65,
        OP_SLICE_XZ = 66, OP_BLEND_DENSITY = 67, OP_CONTEXT = 68, OP_COUNT = 69;

    public static final int DOM_ROOT = 0, DOM_SLICE_X = 1, DOM_SLICE_Y = 2, DOM_SLICE_Z = 3, DOM_SLICE_XZ = 4, DOM_INTERP = 5;
    public static final int HOST_CONTEXT = 1, HOST_UNKNOWN = 2, HOST_POINTWISE = 3, HOST_ARITY = 4, HOST_NOKERNEL = 5, HOST_REFUSED = 6;
    public static final int NF_CONTEXT = 1, NF_ALIAS = 2;

    /** The program and, for the gates, everything the block says in a form Java can follow. */
    public static final class Result {
        public byte[] block;
        public int nodeCount, domCount, hostCount, root;
        public int[] op, dom, inDom, flags, hostReason, hostSlot;
        public int[][] inputs;
        public DensitySampler[] sampler;
        public DensitySampler[][] inputSamplers;
        public int[] domParent, domKind, domA, domB, domC;
        public List<Object> noises = new ArrayList<>();
        public int paramsBytes;

        /** The volume of every domain for a request volume. */
        public DensityVolume[] volumes(DensityVolume request) {
            DensityVolume[] v = new DensityVolume[domCount];
            v[0] = request;
            for (int d = 1; d < domCount; d++) {
                v[d] = deriveVolume(domKind[d], domA[d], domB[d], domC[d], v[domParent[d]]);
            }
            return v;
        }
    }

    // ------------------------------------------------------------------------------ domains

    private static long fdiv(long a, long b) {
        return Math.floorDiv(a, b);
    }

    private static long fmod(long a, long b) {
        return Math.floorMod(a, b);
    }

    /** dp_vol_derive of flatten.c: the volume a domain's samplers are evaluated on, from the parent's. */
    public static DensityVolume deriveVolume(int kind, int a, int b, int c, DensityVolume p) {
        switch (kind) {
            case DOM_SLICE_X:
                return p.sizeX() == 1 && p.minBlockX() == a ? p : new DensityVolume(1, p.sizeY(), p.sizeZ(), a, p.minBlockY(), p.minBlockZ(), p.stepBlockX(), p.stepBlockY(), p.stepBlockZ());
            case DOM_SLICE_Y:
                return p.sizeY() == 1 && p.minBlockY() == b ? p : new DensityVolume(p.sizeX(), 1, p.sizeZ(), p.minBlockX(), b, p.minBlockZ(), p.stepBlockX(), p.stepBlockY(), p.stepBlockZ());
            case DOM_SLICE_Z:
                return p.sizeZ() == 1 && p.minBlockZ() == c ? p : new DensityVolume(p.sizeX(), p.sizeY(), 1, p.minBlockX(), p.minBlockY(), c, p.stepBlockX(), p.stepBlockY(), p.stepBlockZ());
            case DOM_SLICE_XZ:
                return p.sizeX() == 1 && p.sizeZ() == 1 && p.minBlockX() == a && p.minBlockZ() == c ? p
                    : new DensityVolume(1, p.sizeY(), 1, a, p.minBlockY(), c, p.stepBlockX(), p.stepBlockY(), p.stepBlockZ());
            case DOM_INTERP: {
                long cxz = a;
                long cy = b;
                if ((p.stepBlockX() == cxz || p.sizeX() == 1) && (p.stepBlockY() == cy || p.sizeY() == 1) && (p.stepBlockZ() == cxz || p.sizeZ() == 1)
                    && fmod(p.minBlockX(), cxz) == 0 && fmod(p.minBlockY(), cy) == 0 && fmod(p.minBlockZ(), cxz) == 0) {
                    return p;
                }
                long sx = p.sizeX();
                long sy = p.sizeY();
                long sz = p.sizeZ();
                if (!(p.stepBlockX() == 1 && p.stepBlockY() == 1 && p.stepBlockZ() == 1)) {
                    sx *= p.stepBlockX();
                    sy *= p.stepBlockY();
                    sz *= p.stepBlockZ();
                }
                long maxX = p.minBlockX() + sx - 1;
                long maxY = p.minBlockY() + sy - 1;
                long maxZ = p.minBlockZ() + sz - 1;
                long cminX = fdiv(p.minBlockX(), cxz);
                long cminY = fdiv(p.minBlockY(), cy);
                long cminZ = fdiv(p.minBlockZ(), cxz);
                long nx = fdiv(maxX, cxz) - cminX + 1 + (fmod(maxX, cxz) != 0 ? 1 : 0);
                long ny = fdiv(maxY, cy) - cminY + 1 + (fmod(maxY, cy) != 0 ? 1 : 0);
                long nz = fdiv(maxZ, cxz) - cminZ + 1 + (fmod(maxZ, cxz) != 0 ? 1 : 0);
                return new DensityVolume((int) nx, (int) ny, (int) nz, (int) (cminX * cxz), (int) (cminY * cy), (int) (cminZ * cxz), (int) cxz, (int) cy, (int) cxz);
            }
            default:
                throw new IllegalArgumentException("domain kind " + kind);
        }
    }

    // ------------------------------------------------------------------------------ reflection

    private static Object get(Object o, String name) {
        try {
            for (Field f : SamplerTree.fields(o.getClass())) {
                if (f.getName().equals(name)) {
                    return f.get(o);
                }
            }
        } catch (IllegalAccessException e) {
            throw new IllegalStateException(e);
        }
        throw new IllegalStateException("no field " + name + " in " + o.getClass().getName());
    }

    private static float fl(Object o, String n) {
        return ((Number) get(o, n)).floatValue();
    }

    private static double db(Object o, String n) {
        return ((Number) get(o, n)).doubleValue();
    }

    private static int in(Object o, String n) {
        return ((Number) get(o, n)).intValue();
    }

    private static DensitySampler sm(Object o, String n) {
        return (DensitySampler) get(o, n);
    }

    private static int ord(Object o, String n) {
        return ((Enum<?>) get(o, n)).ordinal();
    }

    // ------------------------------------------------------------------------------ builder

    /** What the writer of one class decided: opcode, inputs in the op's order (duplicates kept), input domain and params. */
    private static final class Spec {
        int op;
        DensitySampler[] ins = new DensitySampler[0];
        int domKind = DOM_ROOT;
        int a, b, c;
        ByteBuffer params;
        int flags;
        int hostReason;
    }

    private static ByteBuffer buf(int n) {
        return ByteBuffer.allocate(n).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static ByteBuffer f1(float c) {
        return buf(16).putFloat(c);
    }

    /** struct dp_interp_slice {mode, x, y, z}: the kernel reads mode, the check of the program reads the coordinates (the kernel ignores the pad). */
    private static ByteBuffer slice(int mode, int x, int y, int z) {
        return buf(16).putInt(mode).putInt(x).putInt(y).putInt(z);
    }

    private static final Map<String, Integer> UNARY = Map.ofEntries(Map.entry("UnaryFunction$AbsSampler", OP_ABS), Map.entry("UnaryFunction$SquareSampler", OP_SQUARE),
        Map.entry("UnaryFunction$CubeSampler", OP_CUBE), Map.entry("UnaryFunction$SqrtSampler", OP_SQRT), Map.entry("UnaryFunction$NegateSampler", OP_NEGATE),
        Map.entry("UnaryFunction$ReciprocalSampler", OP_RECIPROCAL), Map.entry("UnaryFunction$SqueezeSampler", OP_SQUEEZE),
        Map.entry("UnaryFunction$SignSampler", OP_SIGN));
    private static final Map<String, Integer> BINARY = Map.of("BinaryFunction$AddSampler", OP_ADD, "BinaryFunction$SubSampler", OP_SUB, "BinaryFunction$MulSampler", OP_MUL,
        "BinaryFunction$DivSampler", OP_DIV);
    private static final Map<String, Integer> CONSTBIN = Map.of("BinaryFunction$ConstAddSampler", OP_CONST_ADD, "BinaryFunction$ConstSubSampler", OP_CONST_SUB,
        "BinaryFunction$ConstMulSampler", OP_CONST_MUL, "BinaryFunction$ConstDivSampler", OP_CONST_DIV, "BinaryFunction$ConstMinSampler", OP_CONST_MIN,
        "BinaryFunction$ConstMaxSampler", OP_CONST_MAX);

    private static Spec host(int reason) {
        Spec s = new Spec();
        s.op = OP_HOST;
        s.hostReason = reason;
        return s;
    }

    private final List<int[]> nodeRec = new ArrayList<>(); // op, dom, inDom, flags, hostReason
    private final List<int[]> nodeIn = new ArrayList<>();
    private final List<DensitySampler> nodeSampler = new ArrayList<>();
    private final List<DensitySampler[]> nodeInSamplers = new ArrayList<>();
    private final List<byte[]> nodeParams = new ArrayList<>();
    private final List<int[]> doms = new ArrayList<>(); // parent, kind, a, b, c
    private final Map<String, Integer> domMemo = new HashMap<>();
    private final IdentityHashMap<Object, Map<Integer, Integer>> memo = new IdentityHashMap<>();
    private final IdentityHashMap<Object, Integer> noiseSlot = new IdentityHashMap<>();
    private final List<Object> noises = new ArrayList<>();
    private int hosts;
    private boolean fold;

    private int noise(Object n) {
        Integer s = noiseSlot.get(n);
        if (s == null) {
            s = noises.size();
            noiseSlot.put(n, s);
            noises.add(n);
        }
        return s;
    }

    /** The noise kernels' params: the whole NoiseBlock of the sampler's noise (a NoiseStack) with the sampler's scales. A noise that cannot be read is a host node. */
    private Spec noiseSpec(Spec sp, Object node, String noiseField, double xz, double y, float amp) {
        Object nz = get(node, noiseField);
        byte[] bytes;
        try {
            bytes = NoiseReader.block(nz, xz, y, amp).toBytes();
        } catch (ReflectiveOperationException | IllegalStateException e) {
            return host(HOST_UNKNOWN);
        }
        noise(nz);
        sp.params = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        return sp;
    }

    private int domOf(int parent, int kind, int a, int b, int c) {
        String key = parent + ":" + kind + ":" + a + ":" + b + ":" + c;
        Integer d = domMemo.get(key);
        if (d == null) {
            if (doms.size() >= MAX_DOMS) {
                throw new IllegalStateException("more than " + MAX_DOMS + " domains");
            }
            d = doms.size();
            doms.add(new int[] {parent, kind, a, b, c});
            domMemo.put(key, d);
        }
        return d;
    }

    private Spec classify(DensitySampler s, String cn) {
        Spec sp = new Spec();
        Integer u = UNARY.get(cn);
        Integer bi = BINARY.get(cn);
        Integer cb = CONSTBIN.get(cn);
        if (u != null) {
            sp.op = u;
            sp.ins = new DensitySampler[] {sm(s, "input")};
            return sp;
        }
        if (bi != null) {
            sp.op = bi;
            sp.ins = new DensitySampler[] {sm(s, "left"), sm(s, "right")};
            return sp;
        }
        if (cb != null) {
            sp.op = cb;
            boolean leftIsSampler = get(s, "left") instanceof DensitySampler;
            sp.ins = new DensitySampler[] {leftIsSampler ? sm(s, "left") : sm(s, "right")};
            sp.params = f1(fl(s, leftIsSampler ? "right" : "left"));
            return sp;
        }
        switch (cn) {
            case "CachingDensitySampler":
                sp.op = OP_CACHE;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.params = buf(16).putInt(in(s, "id"));
                sp.flags = NF_ALIAS;
                return sp;
            case "ContextBoundSampler":
                if (fold) {
                    sp.op = OP_CONTEXT;
                    sp.ins = new DensitySampler[] {sm(s, "fallbackSampler")};
                    sp.flags = NF_ALIAS | NF_CONTEXT;
                    return sp;
                }
                return host(HOST_CONTEXT);
            case "ConstantFunction$Sampler":
                sp.op = OP_CONSTANT;
                sp.params = f1(fl(s, "value"));
                return sp;
            case "NoiseFunction$Sampler":
                sp.op = OP_NOISE;
                return noiseSpec(sp, s, "noise", db(s, "xzScale"), db(s, "yScale"), 1.0f);
            case "NoiseFunction$ShiftedXzSampler":
                sp.op = OP_NOISE_SHIFTED_XZ;
                sp.ins = new DensitySampler[] {sm(s, "shiftX"), sm(s, "shiftZ")};
                return noiseSpec(sp, s, "noise", db(s, "xzScale"), db(s, "yScale"), 1.0f);
            case "NoiseFunction$ShiftedXyzSampler":
                sp.op = OP_NOISE_SHIFTED_XYZ;
                sp.ins = new DensitySampler[] {sm(s, "shiftX"), sm(s, "shiftY"), sm(s, "shiftZ")};
                return noiseSpec(sp, s, "noise", db(s, "xzScale"), db(s, "yScale"), 1.0f);
            case "ShiftNoiseFunction$ShiftB$1":
                sp.op = OP_SHIFT_B;
                return noiseSpec(sp, s, "val$noise", 0.25, 0.25, 4.0f);
            case "EndIslandFunction$Sampler":
                return host(HOST_NOKERNEL); // simplex noise with a 625 way loop per column: no card kernel (docs/fronts/noise.md)
            case "DistanceToPointFunction$Sampler":
                if (!(get(s, "metric") instanceof Enum<?>)) {
                    return host(HOST_UNKNOWN);
                }
                sp.op = OP_DISTANCE_TO_POINT;
                sp.params = buf(16).putInt(in(s, "x")).putInt(in(s, "y")).putInt(in(s, "z")).putInt(ord(s, "metric"));
                return sp;
            case "GradientFunction$ClampedSampler":
                // struct dp_interp_gradient {mode, axis, from, a, b, from_value, factor, pad}; clamped: a = min, b = max
                sp.op = OP_GRADIENT_CLAMPED;
                sp.params = buf(32).putInt(0).putInt(ord(s, "axis")).putInt(in(s, "fromCoordinate")).putInt(in(s, "minCoordinate")).putInt(in(s, "maxCoordinate"))
                    .putFloat(fl(s, "fromValue")).putFloat(fl(s, "coordinateFactor"));
                return sp;
            case "GradientFunction$RepeatSampler":
            case "GradientFunction$MirroredRepeatSampler": {
                boolean rep = cn.startsWith("GradientFunction$Repeat");
                sp.op = rep ? OP_GRADIENT_REPEAT : OP_GRADIENT_MIRRORED;
                sp.params = buf(32).putInt(rep ? 1 : 2).putInt(ord(s, "axis")).putInt(in(s, "fromCoordinate")).putInt(in(s, "coordinateRange")).putInt(0)
                    .putFloat(fl(s, "fromValue")).putFloat(fl(s, "coordinateFactor"));
                return sp;
            }
            case "BinaryFunction$MinSampler":
                sp.op = OP_MIN;
                sp.ins = new DensitySampler[] {sm(s, "left"), sm(s, "right")};
                sp.params = f1(fl(s, "rightMinValue"));
                return sp;
            case "BinaryFunction$MaxSampler":
                sp.op = OP_MAX;
                sp.ins = new DensitySampler[] {sm(s, "left"), sm(s, "right")};
                sp.params = f1(fl(s, "rightMaxValue"));
                return sp;
            case "UnaryFunction$LeakyReLUSampler":
                sp.op = OP_LEAKY_RELU;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.params = f1(fl(s, "negativeFactor"));
                return sp;
            case "ClampFunction$Sampler":
                sp.op = OP_CLAMP;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.params = buf(16).putFloat(fl(s, "min")).putFloat(fl(s, "max"));
                return sp;
            case "LerpFunction$Sampler":
                sp.op = OP_LERP;
                sp.ins = new DensitySampler[] {sm(s, "alpha"), sm(s, "first"), sm(s, "second")};
                return sp;
            case "LerpFunction$ConstFirstSampler":
                sp.op = OP_LERP_CONST_FIRST;
                sp.ins = new DensitySampler[] {sm(s, "alpha"), sm(s, "second")};
                sp.params = f1(fl(s, "first"));
                return sp;
            case "LerpFunction$ConstSecondSampler":
                sp.op = OP_LERP_CONST_SECOND;
                sp.ins = new DensitySampler[] {sm(s, "alpha"), sm(s, "first")};
                sp.params = f1(fl(s, "second"));
                return sp;
            case "PowFunction$Sampler":
                sp.op = OP_POW;
                sp.ins = new DensitySampler[] {sm(s, "base"), sm(s, "exponent")};
                return sp;
            case "PowFunction$ConstBaseSampler":
                sp.op = OP_POW_CONST_BASE;
                sp.ins = new DensitySampler[] {sm(s, "exponent")};
                sp.params = buf(16).putDouble(db(s, "base"));
                return sp;
            case "PowFunction$ConstExponentSampler":
                sp.op = OP_POW_CONST_EXP;
                sp.ins = new DensitySampler[] {sm(s, "base")};
                sp.params = buf(16).putDouble(db(s, "exponent"));
                return sp;
            case "UnaryFunction$LogSampler":
                sp.op = OP_LOG;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                return sp;
            case "RangeChoiceFunction$Sampler":
                sp.op = OP_RANGE_CHOICE;
                sp.ins = new DensitySampler[] {sm(s, "input"), sm(s, "whenInRange"), sm(s, "whenOutOfRange")};
                sp.params = buf(16).putFloat(fl(s, "minInclusive")).putFloat(fl(s, "maxExclusive"));
                return sp;
            case "RangeChoiceFunction$ConstSampler":
                sp.op = OP_RANGE_CHOICE_CONST;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.params = buf(16).putFloat(fl(s, "minInclusive")).putFloat(fl(s, "maxExclusive")).putFloat(fl(s, "whenInRange")).putFloat(fl(s, "whenOutOfRange"));
                return sp;
            case "RoundFunction$Sampler":
                sp.op = OP_ROUND;
                sp.ins = new DensitySampler[] {sm(s, "input"), sm(s, "multiple")};
                sp.params = buf(16).putInt(ord(s, "type"));
                return sp;
            case "RoundFunction$IntegerMultipleSampler":
                sp.op = OP_ROUND_INT_MULTIPLE;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.params = buf(16).putInt(ord(s, "type"));
                return sp;
            case "IntervalSelectFunction$Sampler": {
                float[] thr = (float[]) get(s, "thresholds");
                DensitySampler[] ch = (DensitySampler[]) get(s, "samplers");
                if (thr.length < 1 || thr.length > 6 || ch.length != thr.length + 1) {
                    return host(HOST_ARITY);
                }
                sp.op = OP_INTERVAL_SELECT;
                sp.ins = new DensitySampler[ch.length + 1];
                sp.ins[0] = sm(s, "input");
                System.arraycopy(ch, 0, sp.ins, 1, ch.length);
                // struct dp_arith_intervalselect {nthr, nsamp, thr_off, reserved}, the thresholds at thr_off = 16
                ByteBuffer p = buf(16 + 4 * thr.length).putInt(thr.length).putInt(ch.length).putInt(16).putInt(0);
                for (float t : thr) {
                    p.putFloat(t);
                }
                sp.params = p;
                return sp;
            }
            case "IntervalSelectFunction$SingleThresholdSampler":
                sp.op = OP_INTERVAL_SINGLE;
                sp.ins = new DensitySampler[] {sm(s, "input"), sm(s, "ifBelow"), sm(s, "ifAbove")};
                sp.params = f1(fl(s, "threshold"));
                return sp;
            case "SliceFunction$XSampler":
                sp.op = OP_SLICE_X;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.domKind = DOM_SLICE_X;
                sp.a = in(s, "x");
                sp.params = slice(0, sp.a, 0, 0);
                return sp;
            case "SliceFunction$YSampler":
                sp.op = OP_SLICE_Y;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.domKind = DOM_SLICE_Y;
                sp.b = in(s, "y");
                sp.params = slice(1, 0, sp.b, 0);
                return sp;
            case "SliceFunction$ZSampler":
                sp.op = OP_SLICE_Z;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.domKind = DOM_SLICE_Z;
                sp.c = in(s, "z");
                sp.params = slice(2, 0, 0, sp.c);
                return sp;
            case "SliceFunction$XzSampler":
                sp.op = OP_SLICE_XZ;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.domKind = DOM_SLICE_XZ;
                sp.a = in(s, "x");
                sp.c = in(s, "z");
                sp.params = slice(3, sp.a, 0, sp.c);
                return sp;
            case "InterpolatedFunction$Sampler":
                sp.op = OP_INTERPOLATED;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.domKind = DOM_INTERP;
                sp.a = in(s, "cellSizeXz");
                sp.b = in(s, "cellSizeY");
                sp.params = buf(16).putInt(sp.a).putInt(sp.b).putFloat(fl(s, "cellSizeXzInv")).putFloat(fl(s, "cellSizeYInv"));
                return sp;
            case "BlendDensityFunction$Sampler":
                sp.op = OP_BLEND_DENSITY;
                sp.ins = new DensitySampler[] {sm(s, "input")};
                sp.flags = NF_ALIAS | NF_CONTEXT;
                return sp;
            case "FindTopSurfaceFunction$Sampler":
                return host(HOST_POINTWISE);
            case "SplineFunction$Sampler":
                return spline(s);
            default:
                return host(HOST_UNKNOWN);
        }
    }

    // ------------------------------------------------------------------------------ splines

    /**
     * The params of a spline node are the block of the kernel dp_spline_eval (src/card/dp/spline.h), written by SplineFlattener from the
     * game's own object; its coordinates, in the kernel's input order, are the node's inputs. A spline the kernel's table rules refuse
     * is a host node (reason HOST_REFUSED).
     */
    private Spec spline(DensitySampler s) {
        SplineFlattener.Result res;
        try {
            res = SplineFlattener.flatten(s);
        } catch (SplineFlattener.NotOffloadable e) {
            return host(HOST_REFUSED);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException(e);
        }
        if (res.coordinates.length < 1) {
            return host(HOST_REFUSED);
        }
        if (res.coordinates.length > MAX_IN) {
            return host(HOST_ARITY);
        }
        for (DensitySampler c : res.coordinates) {
            if (c == null) {
                return host(HOST_UNKNOWN);
            }
        }
        Spec sp2 = new Spec();
        sp2.op = OP_SPLINE;
        sp2.ins = res.coordinates;
        sp2.params = ByteBuffer.wrap(res.params).order(ByteOrder.LITTLE_ENDIAN);
        return sp2;
    }

    // ------------------------------------------------------------------------------ the walk

    private int visit(DensitySampler s, int dom) {
        Map<Integer, Integer> byDom = memo.computeIfAbsent(s, k -> new HashMap<>());
        Integer have = byDom.get(dom);
        if (have != null) {
            return have;
        }
        String cn = SamplerTree.className(s);
        Spec sp = classify(s, cn);
        if (sp.ins.length > MAX_IN) {
            sp = host(HOST_ARITY);
        }
        int inDom = sp.domKind == DOM_ROOT ? dom : domOf(dom, sp.domKind, sp.a, sp.b, sp.c);
        int[] ins = new int[sp.ins.length];
        for (int i = 0; i < ins.length; i++) {
            ins[i] = visit(sp.ins[i], inDom);
        }
        byte[] params;
        if (sp.op == OP_HOST) {
            byte[] name = cn.getBytes(StandardCharsets.UTF_8);
            ByteBuffer h = buf(16 + name.length).putInt(sp.hostReason).putInt(hosts++).putInt(name.length);
            h.position(16);
            h.put(name);
            params = h.array();
            sp.ins = new DensitySampler[0];
            inDom = dom;
        } else {
            params = sp.params == null ? new byte[0] : sp.params.array();
        }
        int n = nodeRec.size();
        if (n >= MAX_NODES) {
            throw new IllegalStateException("more than " + MAX_NODES + " nodes");
        }
        nodeRec.add(new int[] {sp.op, dom, inDom, sp.flags, sp.hostReason});
        nodeIn.add(ins);
        nodeSampler.add(s);
        nodeInSamplers.add(sp.ins);
        nodeParams.add(params);
        byDom.put(dom, n);
        return n;
    }

    /** Flattens the tree under root; the root register is the program's answer, in the request volume's domain. */
    public static Result flatten(DensitySampler root) {
        return flatten(root, false);
    }

    /**
     * fold = false: a ContextBoundSampler is a DP_OP_HOST node (the host fills its register, with no inputs).
     * fold = true: it is DP_OP_CONTEXT, an alias of its fallback sampler (valid when the context holds none of
     * the keys the node reads: no blender, and a beardifier that is empty), and the program needs no host register for it.
     */
    public static Result flatten(DensitySampler root, boolean fold) {
        Flattener f = new Flattener();
        f.fold = fold;
        f.doms.add(new int[] {0, DOM_ROOT, 0, 0, 0});
        // the root's own deriving op (a slice at the top) places the root node in domain 0 and its input in a derived one
        f.visit(root, 0);
        return f.finish();
    }

    private static int up(int v) {
        return (v + 63) & ~63;
    }

    private Result finish() {
        int nn = nodeRec.size();
        int nd = doms.size();
        int nodesOff = 64;
        int domsOff = up(nodesOff + 64 * nn);
        int paramsOff = up(domsOff + 64 * nd);
        int[] pOff = new int[nn];
        int at = 0;
        Map<ByteBuffer, Integer> placed = new HashMap<>(); // equal params blocks (the same noise under several nodes) are written once
        for (int i = 0; i < nn; i++) {
            byte[] pb = nodeParams.get(i);
            if (pb.length > 0) {
                Integer have = placed.get(ByteBuffer.wrap(pb));
                if (have != null) {
                    pOff[i] = have;
                } else {
                    pOff[i] = at;
                    placed.put(ByteBuffer.wrap(pb), at);
                    at = up(at + pb.length);
                }
            }
        }
        int total = up(paramsOff + at);
        ByteBuffer b = buf(total);
        b.putInt(0, MAGIC).putInt(4, VERSION).putInt(8, nn).putInt(12, nd).putInt(16, nodesOff).putInt(20, domsOff).putInt(24, paramsOff).putInt(28, at)
            .putInt(32, total).putInt(36, nn - 1).putInt(40, hosts).putInt(44, noises.size());
        Result r = new Result();
        r.nodeCount = nn;
        r.domCount = nd;
        r.hostCount = hosts;
        r.root = nn - 1;
        r.op = new int[nn];
        r.dom = new int[nn];
        r.inDom = new int[nn];
        r.flags = new int[nn];
        r.hostReason = new int[nn];
        r.hostSlot = new int[nn];
        r.inputs = new int[nn][];
        r.sampler = new DensitySampler[nn];
        r.inputSamplers = new DensitySampler[nn][];
        for (int i = 0; i < nn; i++) {
            int[] rec = nodeRec.get(i);
            int[] ins = nodeIn.get(i);
            int o = nodesOff + 64 * i;
            byte[] params = nodeParams.get(i);
            b.putInt(o, rec[0]).putInt(o + 4, rec[1]).putInt(o + 8, rec[2]).putInt(o + 12, ins.length).putInt(o + 16, pOff[i]).putInt(o + 20, params.length)
                .putInt(o + 24, rec[3]);
            for (int j = 0; j < ins.length; j++) {
                b.putInt(o + 28 + 4 * j, ins[j]);
            }
            b.put(paramsOff + pOff[i], params, 0, params.length);
            r.op[i] = rec[0];
            r.dom[i] = rec[1];
            r.inDom[i] = rec[2];
            r.flags[i] = rec[3];
            r.hostReason[i] = rec[4];
            r.hostSlot[i] = rec[0] == OP_HOST ? ByteBuffer.wrap(params).order(ByteOrder.LITTLE_ENDIAN).getInt(4) : -1;
            r.inputs[i] = ins;
            r.sampler[i] = nodeSampler.get(i);
            r.inputSamplers[i] = nodeInSamplers.get(i);
        }
        r.domParent = new int[nd];
        r.domKind = new int[nd];
        r.domA = new int[nd];
        r.domB = new int[nd];
        r.domC = new int[nd];
        for (int d = 0; d < nd; d++) {
            int[] dr = doms.get(d);
            int o = domsOff + 64 * d;
            b.putInt(o, dr[0]).putInt(o + 4, dr[1]).putInt(o + 8, dr[2]).putInt(o + 12, dr[3]).putInt(o + 16, dr[4]);
            r.domParent[d] = dr[0];
            r.domKind[d] = dr[1];
            r.domA[d] = dr[2];
            r.domB[d] = dr[3];
            r.domC[d] = dr[4];
        }
        r.block = b.array();
        r.noises = noises;
        r.paramsBytes = at;
        return r;
    }
}
