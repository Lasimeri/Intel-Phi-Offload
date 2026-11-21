import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.util.*;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.*;
import net.minecraft.world.level.levelgen.densityfunction.*;

/** Exploration: which sampler classes does the compiled router of each preset hold. */
public final class Census {
    static void walk(Object o, Set<Object> seen, Map<String, Integer> count, int depth) throws Exception {
        if (o == null || depth > 200) return;
        Class<?> c = o.getClass();
        if (c.isPrimitive() || o instanceof String || o instanceof Number || o instanceof Boolean || o instanceof Enum) return;
        if (!seen.add(new IdKey(o))) return;
        if (o instanceof DensitySampler) count.merge(c.getName().replace("net.minecraft.world.level.levelgen.densityfunction.", ""), 1, Integer::sum);
        if (c.isArray()) {
            if (c.getComponentType().isPrimitive()) return;
            for (Object e : (Object[]) o) walk(e, seen, count, depth + 1);
            return;
        }
        if (o instanceof Iterable<?> it) { for (Object e : it) walk(e, seen, count, depth + 1); return; }
        if (o instanceof Map<?, ?> m) { for (Object e : m.values()) walk(e, seen, count, depth + 1); return; }
        String n = c.getName();
        if (!n.startsWith("net.minecraft.world.level.levelgen.densityfunction")) return;
        for (Class<?> k = c; k != null && k != Object.class; k = k.getSuperclass()) {
            for (Field f : k.getDeclaredFields()) {
                if (Modifier.isStatic(f.getModifiers()) || f.getType().isPrimitive()) continue;
                f.setAccessible(true);
                walk(f.get(o), seen, count, depth + 1);
            }
        }
    }
    record IdKey(Object o) {
        @Override public boolean equals(Object x) { return x instanceof IdKey k && k.o == o; }
        @Override public int hashCode() { return System.identityHashCode(o); }
    }
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        for (int i = 0; i < names.length; i++) {
            NoiseGeneratorSettings st = Boot.settings(keys.get(i));
            RandomState state = Boot.randomState(st, 20261115L);
            NoiseRouter r = st.noiseRouter();
            Set<Object> seen = new HashSet<>();
            Map<String, Integer> count = new TreeMap<>();
            int roots = 0;
            for (var rc : NoiseRouter.class.getRecordComponents()) {
                Object v = rc.getAccessor().invoke(r);
                if (v instanceof DensityFunction df) { roots++; walk(state.getSampler(df), seen, count, 0); }
            }
            Boot.out(names[i] + " roots " + roots + ": " + count);
        }
    }
}
