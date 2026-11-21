import java.lang.reflect.Field;
import java.lang.reflect.RecordComponent;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import net.minecraft.core.Holder;
import net.minecraft.core.HolderSet;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.material.condition.MaterialCondition;
import net.minecraft.world.level.levelgen.material.rule.MaterialRule;

/** Census of the material rule trees of every generator preset, walked by reflection over the records. */
public final class Census {
    static final Map<String, Integer> classes = new TreeMap<>();
    static final Set<String> blocks = new TreeSet<>();
    static final Set<String> noises = new TreeSet<>();
    static final Set<String> biomes = new TreeSet<>();
    static final Set<String> consts = new TreeSet<>();
    static int maxDepth, nodes, leaves;
    static StringBuilder dump;

    static String blk(BlockState s) { return s.toString().replace("Block{", "").replace("}", ""); }

    static void note(Object node, int depth, boolean print) {
        String name = node.getClass().getSimpleName();
        classes.merge(name, 1, Integer::sum);
        nodes++;
        maxDepth = Math.max(maxDepth, depth);
        String ind = "  ".repeat(depth);
        if (node instanceof Holder<?> h) { // a HolderHolder is a record with a holder(); handled below
            node = h.value();
        }
        Class<?> c = node.getClass();
        StringBuilder line = new StringBuilder(ind + name);
        List<Object> children = new ArrayList<>();
        if (c.isRecord()) {
            for (RecordComponent rc : c.getRecordComponents()) {
                Object v;
                try {
                    var m = rc.getAccessor();
                    m.setAccessible(true);
                    v = m.invoke(node);
                } catch (ReflectiveOperationException e) { throw new RuntimeException(e); }
                if (v instanceof MaterialRule || v instanceof MaterialCondition) {
                    children.add(v);
                } else if (v instanceof List<?> l) {
                    for (Object o : l) children.add(o);
                } else if (v instanceof Holder<?> hh && (hh.value() instanceof MaterialRule || hh.value() instanceof MaterialCondition)) {
                    children.add(hh.value());
                } else if (v instanceof BlockState bs) {
                    blocks.add(blk(bs));
                    line.append(' ').append(rc.getName()).append('=').append(blk(bs));
                } else if (v instanceof HolderSet<?> hs) {
                    StringBuilder b = new StringBuilder("[");
                    hs.stream().forEach(x -> { String k = x.unwrapKey().map(ResourceKey::identifier).map(Object::toString).orElse("?"); biomes.add(k); b.append(k).append(' '); });
                    line.append(' ').append(rc.getName()).append('=').append(b.toString().trim()).append(']');
                } else if (v instanceof ResourceKey<?> rk) {
                    noises.add(rk.identifier().toString());
                    line.append(' ').append(rc.getName()).append('=').append(rk.identifier());
                } else {
                    String s = String.valueOf(v);
                    if (s.length() > 60) s = v.getClass().getSimpleName();
                    consts.add(name + "." + rc.getName() + "=" + s);
                    line.append(' ').append(rc.getName()).append('=').append(s);
                }
            }
        }
        if (children.isEmpty()) leaves++;
        if (print) dump.append(line).append('\n');
        for (Object ch : children) note(ch, depth + 1, print);
    }

    public static void main(String[] a) throws Exception {
        Boot.lookup();
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        StringBuilder out = new StringBuilder();
        StringBuilder overworld = new StringBuilder();
        for (int k = 0; k < names.length; k++) {
            NoiseGeneratorSettings s = Boot.settings(keys.get(k));
            classes.clear(); blocks.clear(); noises.clear(); biomes.clear(); consts.clear();
            maxDepth = 0; nodes = 0; leaves = 0;
            dump = new StringBuilder();
            MaterialRule rule = s.materialRule().value();
            note(rule, 0, k == 0);
            if (k == 0) overworld.append(dump);
            out.append("== preset ").append(names[k]).append(": nodes ").append(nodes).append(", leaves ").append(leaves).append(", max depth ").append(maxDepth)
               .append(", minY ").append(s.noiseSettings().minY()).append(", height ").append(s.noiseSettings().height()).append(", seaLevel ").append(s.seaLevel())
               .append(", defaultBlock ").append(blk(s.defaultBlock())).append('\n');
            out.append("   nodes per class: ").append(classes).append('\n');
            out.append("   distinct block states a rule can produce (").append(blocks.size()).append("): ").append(blocks).append('\n');
            out.append("   noises named by conditions: ").append(noises).append('\n');
            out.append("   biomes named by conditions (").append(biomes.size()).append("): ").append(biomes).append('\n');
            out.append("   distinct constants (class.field=value), ").append(consts.size()).append(":\n");
            for (String c : consts) out.append("      ").append(c).append('\n');
        }
        Boot.out("CENSUS-BEGIN");
        for (String l : out.toString().split("\n")) Boot.out(l);
        Boot.out("== overworld tree, indented (one node a line)");
        for (String l : overworld.toString().split("\n")) Boot.out(l);
        Boot.out("CENSUS-END");
        System.exit(0);
    }
}
