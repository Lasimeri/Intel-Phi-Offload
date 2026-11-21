import io.github.lasimeri.phioffload.dp.flatten.SamplerTree;
import java.lang.reflect.Field;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

public final class Probe {
    static void show(Object o, int d, java.util.IdentityHashMap<Object,Boolean> seen) throws Exception {
        if (o == null || d > 5) return;
        System.err.println("  ".repeat(d) + o.getClass().getName() + " hidden=" + o.getClass().isHidden());
        if (seen.put(o, true) != null) return;
        if (o instanceof DensitySampler && d > 0) return;
        for (Field f : SamplerTree.fields(o.getClass())) {
            Object v = f.get(o);
            System.err.println("  ".repeat(d) + " ." + f.getName() + ":" + f.getType().getSimpleName());
            if (v != null && !f.getType().isPrimitive() && !(v instanceof float[]) && !(v instanceof String)) {
                if (v instanceof java.util.List<?> l) { for (Object e : l) show(e, d + 1, seen); } else show(v, d + 1, seen);
            }
        }
    }
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        Thread t = new Thread(null, () -> { try {
            NoiseGeneratorSettings s = Boot.settings(NoiseGeneratorSettings.OVERWORLD);
            RandomState st = Boot.randomState(s, 1L);
            DensitySampler r = Boot.sampler(st, s.noiseRouter().continents());
            java.util.ArrayDeque<DensitySampler> q = new java.util.ArrayDeque<>(); q.add(r);
            while (!q.isEmpty()) { DensitySampler x = q.poll(); if (x.getClass().getName().contains("SplineFunction")) { show(x, 0, new java.util.IdentityHashMap<>()); break; } q.addAll(SamplerTree.children(x)); }
            DensitySampler fd = Boot.sampler(st, s.noiseRouter().finalDensity());
            q.add(fd);
            while (!q.isEmpty()) { DensitySampler x = q.poll(); if (x.getClass().getName().contains("SplineFunction")) { show(x, 0, new java.util.IdentityHashMap<>()); break; } q.addAll(SamplerTree.children(x)); }
        } catch (Exception e) { e.printStackTrace(); } }, "p", 64L << 20);
        t.start(); t.join(); System.exit(0);
    }
}
