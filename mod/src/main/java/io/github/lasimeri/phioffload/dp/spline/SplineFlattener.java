package io.github.lasimeri.phioffload.dp.spline;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import net.minecraft.util.BoundedFloatFunction;
import net.minecraft.util.CubicSpline;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

/**
 * Writes the params block of the card kernel dp_spline_eval (src/card/dp/spline.h) from the game's
 * own compiled object: a SplineFunction$Sampler of Minecraft 26.3, as DensityFunction.compileSampler
 * of a SplineFunction makes it. The classes involved are package-private or have private fields, so
 * they are read by reflection; nothing of the game is copied.
 *
 * What it reads: Sampler.sampler (a CubicSpline$1 holding the Multipoint in val$multipoint, or the
 * constant function BoundedFloatFunction.constant), Sampler.coordinateCount, and per node the
 * Multipoint's coordinate (a SamplerCoordinate: its DensitySampler and its buffer index), locations,
 * values (Constant or Multipoint) and derivatives.
 *
 * The program: post-order over the tree. A Multipoint whose values are all Constants becomes one op
 * with its values in a float table. Any other Multipoint puts child k in slot base + k (a Constant
 * child by a SETCONST op, a Multipoint child by its own ops, whose temporaries sit above base + k),
 * then one op that reads those slots; its result is slot base. Layout and rules: spline.h.
 *
 * A spline that breaks a table rule of spline.h (a location outside [2^-37, 2^60] in magnitude other
 * than zero, not finite, not strictly ascending), needs more than 128 slots, or has a node of more
 * than 4096 points is refused with NotOffloadable: it stays on the host.
 */
public final class SplineFlattener {
    public static final int MAGIC = 0x314C5053;
    public static final int VERSION = 1;
    public static final int MAX_SLOTS = 128;
    public static final int MAX_COORD = 256;
    public static final int MAX_N = 4096;
    public static final int MAX_OPS = 65536;
    public static final int KIND_SETCONST = 0;
    public static final int KIND_MP_CONST = 1;
    public static final int KIND_MP_MIXED = 2;

    /** The spline cannot be run by the card kernel; the reason names the rule. */
    public static final class NotOffloadable extends Exception {
        private static final long serialVersionUID = 1L;

        NotOffloadable(String why) {
            super(why);
        }
    }

    /** The block and what the caller needs to run it. */
    public static final class Result {
        /** The params block, little endian, length a multiple of 64. */
        public final byte[] params;
        /** Input register c of the kernel is the game's sampler coordinates[c] over the same volume. */
        public final DensitySampler[] coordinates;
        /** Every location of every node that reads coordinate c (for gates: points on the locations). */
        public final float[][] locations;
        public final int ops;
        public final int slots;
        public final int multipoints;
        /** Depth of nested splines: 1 for a flat multipoint, 0 for a constant. */
        public final int depth;

        Result(byte[] params, DensitySampler[] coordinates, float[][] locations, int ops, int slots, int multipoints, int depth) {
            this.params = params;
            this.coordinates = coordinates;
            this.locations = locations;
            this.ops = ops;
            this.slots = slots;
            this.multipoints = multipoints;
            this.depth = depth;
        }
    }

    private final List<int[]> ops = new ArrayList<>();
    private final List<float[]> tables = new ArrayList<>();
    private final List<Integer> tableBase = new ArrayList<>(); // byte offset from the table area start
    private int tableBytes;
    private int slots;
    private int multipoints;
    private int maxDepth;
    private DensitySampler[] coordinates;
    private List<List<Float>> coordLocations;

    private SplineFlattener() {}

    /** Flattens the compiled sampler of one SplineFunction. */
    public static Result flatten(DensitySampler splineSampler) throws ReflectiveOperationException, NotOffloadable {
        Class<?> cls = splineSampler.getClass();
        if (!cls.getName().endsWith("op.SplineFunction$Sampler")) {
            throw new NotOffloadable("not a SplineFunction$Sampler: " + cls.getName());
        }
        Object fn = field(splineSampler, "sampler");
        int coordinateCount = (Integer) field(splineSampler, "coordinateCount");
        if (coordinateCount < 0 || coordinateCount > MAX_COORD) {
            throw new NotOffloadable("coordinate count " + coordinateCount + " over " + MAX_COORD);
        }
        SplineFlattener f = new SplineFlattener();
        f.coordinates = new DensitySampler[coordinateCount];
        f.coordLocations = new ArrayList<>();
        for (int i = 0; i < coordinateCount; i++) {
            f.coordLocations.add(new ArrayList<>());
        }
        int rootKind;
        int rootVal;
        if (fn.getClass().getName().endsWith("CubicSpline$1")) {
            CubicSpline<?> root = (CubicSpline<?>) field(fn, "val$multipoint");
            f.slots = 1;
            f.emit(root, 0, 1);
            rootKind = 1;
            rootVal = 0;
        } else {
            @SuppressWarnings("unchecked")
            BoundedFloatFunction<Object> constant = (BoundedFloatFunction<Object>) fn;
            rootKind = 0;
            rootVal = Float.floatToRawIntBits(constant.apply(null));
            f.slots = 0;
        }
        return f.finish(rootKind, rootVal, coordinateCount);
    }

    private static Object field(Object o, String name) throws ReflectiveOperationException {
        Class<?> c = o.getClass();
        while (c != null) {
            try {
                Field fld = c.getDeclaredField(name);
                fld.setAccessible(true);
                return fld.get(o);
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            }
        }
        throw new NoSuchFieldException(o.getClass().getName() + "." + name);
    }

    private static Object call(Object o, String name) throws ReflectiveOperationException {
        Method m = o.getClass().getDeclaredMethod(name);
        m.setAccessible(true);
        return m.invoke(o);
    }

    /** Emits the ops that leave the value of s in slot base; depth counts the multipoints above. */
    private void emit(CubicSpline<?> s, int base, int depth) throws ReflectiveOperationException, NotOffloadable {
        if (base >= MAX_SLOTS) {
            throw new NotOffloadable("more than " + MAX_SLOTS + " slots");
        }
        slots = Math.max(slots, base + 1);
        if (s instanceof CubicSpline.Constant<?> c) {
            ops.add(new int[] {KIND_SETCONST, base, 0, 0, 0, 0, 0, 0, Float.floatToRawIntBits(c.value())});
            return;
        }
        CubicSpline.Multipoint<?> mp = (CubicSpline.Multipoint<?>) s;
        multipoints++;
        maxDepth = Math.max(maxDepth, depth);
        float[] loc = mp.locations();
        float[] der = mp.derivatives();
        List<? extends CubicSpline<?>> values = mp.values();
        int n = loc.length;
        if (n < 1 || n > MAX_N || der.length != n || values.size() != n) {
            throw new NotOffloadable("node of " + n + " points");
        }
        checkLocations(loc);
        Object coord = mp.coordinate();
        int index = (Integer) call(coord, "index");
        if (index < 0 || index >= coordinates.length) {
            throw new NotOffloadable("coordinate index " + index + " of " + coordinates.length);
        }
        DensitySampler sampler = (DensitySampler) call(coord, "sampler");
        if (coordinates[index] != null && coordinates[index] != sampler) {
            throw new NotOffloadable("coordinate " + index + " has two samplers");
        }
        coordinates[index] = sampler;
        for (float l : loc) {
            coordLocations.get(index).add(l);
        }
        boolean allConst = true;
        for (CubicSpline<?> v : values) {
            allConst &= v instanceof CubicSpline.Constant<?>;
        }
        int iters = 32 - Integer.numberOfLeadingZeros(n); // floor(log2 n) + 1
        int locOff = addTable(loc);
        int derOff = addTable(der);
        if (allConst) {
            float[] vals = new float[n];
            for (int i = 0; i < n; i++) {
                vals[i] = ((CubicSpline.Constant<?>) values.get(i)).value();
            }
            int valOff = addTable(vals);
            ops.add(new int[] {KIND_MP_CONST, base, index, n, iters, locOff, derOff, valOff, 0});
        } else {
            for (int k = 0; k < n; k++) {
                emit(values.get(k), base + k, depth + 1);
            }
            slots = Math.max(slots, base + n);
            ops.add(new int[] {KIND_MP_MIXED, base, index, n, iters, locOff, derOff, base, 0});
        }
        if (ops.size() > MAX_OPS) {
            throw new NotOffloadable("more than " + MAX_OPS + " ops");
        }
    }

    /** The table rules of spline.h, on the bits, the same as dp_spline_eval_check. */
    private static void checkLocations(float[] loc) throws NotOffloadable {
        int prev = 0;
        for (int i = 0; i < loc.length; i++) {
            int bits = Float.floatToRawIntBits(loc[i]);
            int mag = bits & 0x7FFFFFFF;
            if (mag >= 0x7F800000) {
                throw new NotOffloadable("location " + loc[i] + " is not finite");
            }
            if (mag != 0 && (mag < 0x2D000000 || mag > 0x5D800000)) {
                throw new NotOffloadable("location " + loc[i] + " outside 2^-37 .. 2^60 in magnitude");
            }
            int key = mag == 0 ? 0x80000000 : (bits < 0 ? ~bits : bits | 0x80000000);
            if (i > 0 && Integer.compareUnsigned(key, prev) <= 0) {
                throw new NotOffloadable("locations are not strictly ascending at " + i);
            }
            prev = key;
        }
    }

    private int addTable(float[] t) {
        int off = tableBytes;
        tables.add(t);
        tableBase.add(off);
        tableBytes += t.length * 4;
        return off;
    }

    private Result finish(int rootKind, int rootVal, int ncoord) throws NotOffloadable {
        for (int c = 0; c < ncoord; c++) {
            if (coordinates[c] == null && !ops.isEmpty()) {
                throw new NotOffloadable("coordinate " + c + " is never read");
            }
        }
        int opsOff = 64;
        int tabOff = opsOff + ops.size() * 64;
        int tabLen = (tableBytes + 63) & ~63;
        int len = tabOff + tabLen;
        ByteBuffer b = ByteBuffer.allocate(len).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(0, MAGIC).putInt(4, VERSION).putInt(8, len).putInt(12, ncoord).putInt(16, ops.size()).putInt(20, slots);
        b.putInt(24, rootKind).putInt(28, rootVal).putInt(32, opsOff).putInt(36, tabOff).putInt(40, tabLen);
        for (int k = 0; k < ops.size(); k++) {
            int[] o = ops.get(k);
            int at = opsOff + k * 64;
            for (int i = 0; i < 9; i++) {
                int v = o[i];
                if (i == 5 || i == 6 || (i == 7 && o[0] == KIND_MP_CONST)) {
                    v += tabOff; // table offsets are relative to the table area until the layout is known
                }
                b.putInt(at + i * 4, v);
            }
        }
        for (int t = 0; t < tables.size(); t++) {
            float[] tab = tables.get(t);
            int at = tabOff + tableBase.get(t);
            for (int i = 0; i < tab.length; i++) {
                b.putFloat(at + i * 4, tab[i]);
            }
        }
        float[][] locs = new float[ncoord][];
        for (int c = 0; c < ncoord; c++) {
            List<Float> l = coordLocations.get(c);
            locs[c] = new float[l.size()];
            for (int i = 0; i < locs[c].length; i++) {
                locs[c][i] = l.get(i);
            }
        }
        return new Result(b.array(), coordinates, locs, ops.size(), slots, multipoints, maxDepth);
    }
}
