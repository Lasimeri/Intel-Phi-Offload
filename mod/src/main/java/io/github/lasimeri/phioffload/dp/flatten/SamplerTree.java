package io.github.lasimeri.phioffload.dp.flatten;

import java.lang.reflect.Array;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;
import net.minecraft.util.CubicSpline;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

/**
 * Reflection over the game's compiled sampler tree: which samplers a sampler node reads, and which
 * constants it holds. Plain Java, no mixins; the only fact it relies on is that a sampler node keeps
 * its children in fields (record components for nearly every class), directly, in an array or list,
 * or inside a spline (net.minecraft.util.CubicSpline and the spline function's own classes, whose
 * coordinates hold the children).
 *
 * Child order is the order of first appearance when the fields are read in declaration order, each
 * child once (identity). That order is the order of the program's input slots for every class except
 * the spline, whose slots are the SamplerCoordinate indices (see Flattener).
 */
public final class SamplerTree {
    private SamplerTree() {}

    /** Name of a sampler class without its package: BinaryFunction$AddSampler, Beardifier, ShiftNoiseFunction$ShiftB$1. */
    public static String className(Object node) {
        String n = node.getClass().getName();
        return n.substring(n.lastIndexOf('.') + 1);
    }

    private static boolean traversable(Object v) {
        Class<?> c = v.getClass();
        String n = c.getName();
        return n.startsWith("net.minecraft.util.CubicSpline") || n.contains("SplineFunction") || c.isHidden() || v instanceof List<?>;
    }

    /** Every non-static field of a class and its superclasses, declaration order, made readable. */
    public static List<Field> fields(Class<?> c) {
        List<Class<?>> chain = new ArrayList<>();
        for (Class<?> k = c; k != null && k != Object.class; k = k.getSuperclass()) {
            chain.add(0, k);
        }
        List<Field> out = new ArrayList<>();
        for (Class<?> k : chain) {
            for (Field f : k.getDeclaredFields()) {
                if (!Modifier.isStatic(f.getModifiers())) {
                    f.setAccessible(true);
                    out.add(f);
                }
            }
        }
        return out;
    }

    /** The sampler children of a sampler node: distinct objects, order of first appearance. */
    public static List<DensitySampler> children(Object node) {
        IdentityHashMap<Object, Boolean> seen = new IdentityHashMap<>();
        List<DensitySampler> out = new ArrayList<>();
        try {
            for (Field f : fields(node.getClass())) {
                if (!f.getType().isPrimitive()) {
                    collect(f.get(node), out, seen, 0);
                }
            }
        } catch (IllegalAccessException e) {
            throw new IllegalStateException(e);
        }
        return out;
    }

    private static void collect(Object v, List<DensitySampler> out, IdentityHashMap<Object, Boolean> seen, int depth) throws IllegalAccessException {
        if (v == null || depth > 200) {
            return;
        }
        if (v instanceof DensitySampler s) {
            if (seen.put(s, Boolean.TRUE) == null) {
                out.add(s);
            }
            return;
        }
        if (v.getClass().isArray()) {
            if (!v.getClass().getComponentType().isPrimitive()) {
                for (int i = 0; i < Array.getLength(v); i++) {
                    collect(Array.get(v, i), out, seen, depth + 1);
                }
            }
            return;
        }
        if (v instanceof List<?> l) {
            for (Object e : l) {
                collect(e, out, seen, depth + 1);
            }
            return;
        }
        if (traversable(v) && seen.put(v, Boolean.TRUE) == null) {
            for (Field f : fields(v.getClass())) {
                if (!f.getType().isPrimitive()) {
                    collect(f.get(v), out, seen, depth + 1);
                }
            }
        }
    }


    private static CubicSpline<?> findSpline(Object o, int depth) throws IllegalAccessException {
        if (o instanceof CubicSpline<?> cs) {
            return cs;
        }
        if (o == null || depth > 3) {
            return null;
        }
        for (Field f : fields(o.getClass())) {
            if (!f.getType().isPrimitive()) {
                CubicSpline<?> r = findSpline(f.get(o), depth + 1);
                if (r != null) {
                    return r;
                }
            }
        }
        return null;
    }

    /** counts: {multipoint nodes, constant leaves, points, depth} */
    private static void splineCount(CubicSpline<?> sp, int depth, int[] c) {
        c[3] = Math.max(c[3], depth);
        if (sp instanceof CubicSpline.Multipoint<?> m) {
            c[0]++;
            c[2] += m.locations().length;
            for (CubicSpline<?> v : m.values()) {
                splineCount(v, depth + 1, c);
            }
        } else {
            c[1]++;
        }
    }

    /** "multipoints=5 constants=12 points=30 depth=3", or "none". */
    private static String splineSummary(Object holder) throws IllegalAccessException {
        CubicSpline<?> sp = findSpline(holder, 0);
        if (sp == null) {
            return "none";
        }
        int[] c = new int[4];
        splineCount(sp, 1, c);
        return "multipoints=" + c[0] + " constants=" + c[1] + " points=" + c[2] + " depth=" + c[3];
    }

    /** The constants of a node, "name=value" each, in field order: numbers, enums, strings, arrays of numbers, keys; other objects by class. */
    public static List<String> constants(Object node) {
        List<String> out = new ArrayList<>();
        try {
            for (Field f : fields(node.getClass())) {
                Object v = f.get(node);
                String name = f.getName();
                if (v == null) {
                    out.add(name + "=null");
                } else if (v instanceof DensitySampler || v instanceof DensitySampler.Bound) {
                    continue;
                } else if (v instanceof Number || v instanceof Boolean || v instanceof Character || v instanceof String || v instanceof Enum<?>) {
                    out.add(name + "=" + v);
                } else if (v.getClass().isArray()) {
                    Class<?> ct = v.getClass().getComponentType();
                    if (ct.isPrimitive()) {
                        StringBuilder b = new StringBuilder(name + "=" + ct + "[" + Array.getLength(v) + "]{");
                        for (int i = 0; i < Array.getLength(v) && i < 24; i++) {
                            b.append(i > 0 ? "," : "").append(Array.get(v, i));
                        }
                        out.add(b.append(Array.getLength(v) > 24 ? ",...}" : "}").toString());
                    } else {
                        out.add(name + "=" + ct.getSimpleName() + "[" + Array.getLength(v) + "]");
                    }
                } else if (name.equals("sampler") && node.getClass().getName().contains("SplineFunction")) {
                    out.add("spline{" + splineSummary(v) + "}");
                } else if (v.getClass().getName().contains("ContextKey") || v.getClass().getName().endsWith("Interval")) {
                    out.add(name + "=" + v);
                } else {
                    out.add(name + "=<" + v.getClass().getSimpleName() + ">");
                }
            }
        } catch (IllegalAccessException e) {
            throw new IllegalStateException(e);
        }
        return out;
    }
}
