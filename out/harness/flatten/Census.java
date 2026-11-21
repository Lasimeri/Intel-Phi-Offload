import io.github.lasimeri.phioffload.dp.flatten.SamplerTree;
import java.io.PrintStream;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.CachingDensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.ContextBoundSampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

/**
 * The census of the game's compiled sampler trees: for each of the seven presets and each router
 * function (and the samplers the aquifer holds), the nodes, depth, classes, shared nodes, constants
 * and context-bound nodes, written to docs/fronts/flatten-census.txt.
 *
 * Counting rules (stated in the file): a node is a distinct object (identity) reached from a root
 * through SamplerTree.children; "depth" is the number of nodes on the longest path from the root;
 * "reached more than once" is the number of nodes with two or more distinct parents within the
 * function; the preset union counts each object once over all its functions and the aquifer.
 */
public final class Census {
    static final String[] NAMES = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
    static List<ResourceKey<NoiseGeneratorSettings>> keys() {
        return List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
        NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
        NoiseGeneratorSettings.FLOATING_ISLANDS);
    }
    static final String[] FUNCS = {"temperature", "vegetation", "continents", "erosion", "depth", "ridges", "chunkSurfaceLevel", "finalDensity"};

    /** A root's reachable graph, nodes numbered in discovery order (depth first, children in order). */
    static final class Graph {
        final IdentityHashMap<Object, Integer> id = new IdentityHashMap<>();
        final List<Object> nodes = new ArrayList<>();
        final List<List<DensitySampler>> kids = new ArrayList<>();
        final List<Integer> parents = new ArrayList<>();
        int[] depth;

        int add(Object o) {
            Integer have = id.get(o);
            if (have != null) {
                parents.set(have, parents.get(have) + 1);
                return have;
            }
            int n = nodes.size();
            id.put(o, n);
            nodes.add(o);
            List<DensitySampler> k = SamplerTree.children(o);
            kids.add(k);
            parents.add(1);
            for (DensitySampler c : k) {
                add(c);
            }
            return n;
        }

        int depth(int n) {
            if (depth == null) {
                depth = new int[nodes.size()];
            }
            if (depth[n] != 0) {
                return depth[n];
            }
            int d = 0;
            for (DensitySampler c : kids.get(n)) {
                d = Math.max(d, depth(id.get(c)));
            }
            return depth[n] = d + 1;
        }
    }

    static String idStr(Graph g, Object o) {
        return "#" + g.id.get(o);
    }

    static void dumpTree(StringBuilder b, Graph g, int n, int indent, boolean[] shown) {
        Object o = g.nodes.get(n);
        b.append("  ".repeat(indent)).append('#').append(n).append(' ').append(SamplerTree.className(o));
        if (shown[n]) {
            b.append("  (shared, expanded above)\n");
            return;
        }
        shown[n] = true;
        List<String> cs = SamplerTree.constants(o);
        if (!cs.isEmpty()) {
            b.append("  ").append(String.join(" ", cs));
        }
        b.append('\n');
        for (DensitySampler c : g.kids.get(n)) {
            dumpTree(b, g, g.id.get(c), indent + 1, shown);
        }
    }

    static void body() throws Exception {
        StringBuilder out = new StringBuilder();
        Map<String, Integer> total = new TreeMap<>();
        Map<String, Integer> hostLike = new TreeMap<>();
        long seed = 20261115L;
        for (int k = 0; k < NAMES.length; k++) {
            NoiseGeneratorSettings settings = Boot.settings(keys().get(k));
            RandomState state = Boot.randomState(settings, seed);
            NoiseRouter router = settings.noiseRouter();
            Map<String, DensitySampler> roots = new LinkedHashMap<>();
            for (String f : FUNCS) {
                DensityFunction fn = (DensityFunction) NoiseRouter.class.getMethod(f).invoke(router);
                roots.put(f, Boot.sampler(state, fn));
            }
            try (NoiseChunk chunk = Boot.noiseChunk(settings, state, 0, 0)) {
                Object aq = chunk.aquifer();
                for (Field f : SamplerTree.fields(aq.getClass())) {
                    Object v = f.get(aq);
                    if (v instanceof DensitySampler.Bound bd) {
                        roots.put("aquifer." + f.getName(), bd.sampler());
                    }
                }
                out.append("\n==== preset ").append(NAMES[k]).append(" (seed ").append(seed).append(", aquifer class ").append(aq.getClass().getSimpleName())
                    .append(", height ").append(settings.noiseSettings().height()).append(", minY ").append(settings.noiseSettings().minY()).append(")\n");
            }
            Graph union = new Graph();
            Map<String, Integer> presetClasses = new TreeMap<>();
            for (Map.Entry<String, DensitySampler> e : roots.entrySet()) {
                Graph g = new Graph();
                g.add(e.getValue());
                union.add(e.getValue());
                Map<String, Integer> cls = new TreeMap<>();
                int shared = 0;
                for (int n = 0; n < g.nodes.size(); n++) {
                    cls.merge(SamplerTree.className(g.nodes.get(n)), 1, Integer::sum);
                    if (g.parents.get(n) >= 2) {
                        shared++;
                    }
                }
                out.append("\n-- ").append(NAMES[k]).append(' ').append(e.getKey()).append(": nodes ").append(g.nodes.size()).append(", depth ").append(g.depth(0))
                    .append(", reached more than once ").append(shared).append(", root ").append(SamplerTree.className(e.getValue())).append('\n');
                out.append("   classes: ");
                List<Map.Entry<String, Integer>> sorted = new ArrayList<>(cls.entrySet());
                sorted.sort((a, b) -> b.getValue() - a.getValue());
                for (Map.Entry<String, Integer> c : sorted) {
                    out.append(c.getKey()).append('=').append(c.getValue()).append(' ');
                }
                out.append('\n');
                for (int n = 0; n < g.nodes.size(); n++) {
                    Object o = g.nodes.get(n);
                    out.append(String.format("   #%d %s parents=%d", n, SamplerTree.className(o), g.parents.get(n)));
                    StringBuilder ks = new StringBuilder();
                    for (DensitySampler c : g.kids.get(n)) {
                        ks.append(" #").append(g.id.get(c));
                    }
                    if (ks.length() > 0) {
                        out.append(" children").append(ks);
                    }
                    List<String> cs = SamplerTree.constants(o);
                    if (!cs.isEmpty()) {
                        out.append(" | ").append(String.join(" ", cs));
                    }
                    if (o instanceof ContextBoundSampler cb) {
                        out.append(" | CONTEXT key=").append(cb.key()).append(" fallback=#").append(g.id.get(cb.fallbackSampler())).append(' ')
                            .append(SamplerTree.className(cb.fallbackSampler()));
                    }
                    if (o instanceof CachingDensitySampler cd) {
                        out.append(" | CACHE id=").append(cd.id());
                    }
                    out.append('\n');
                }
                if (NAMES[k].equals("overworld") && e.getKey().equals("finalDensity")) {
                    StringBuilder tree = new StringBuilder();
                    dumpTree(tree, g, 0, 0, new boolean[g.nodes.size()]);
                    out.append("   TREE (overworld finalDensity, indented; a node reached again is named, not expanded):\n");
                    for (String line : tree.toString().split("\n")) {
                        out.append("   ").append(line).append('\n');
                    }
                }
            }
            for (int n = 0; n < union.nodes.size(); n++) {
                String c = SamplerTree.className(union.nodes.get(n));
                total.merge(c, 1, Integer::sum);
                presetClasses.merge(c, 1, Integer::sum);
            }
            out.append("\n-- ").append(NAMES[k]).append(" UNION over all functions and the aquifer: nodes ").append(union.nodes.size()).append(" distinct objects; classes: ");
            for (Map.Entry<String, Integer> c : presetClasses.entrySet()) {
                out.append(c.getKey()).append('=').append(c.getValue()).append(' ');
            }
            out.append('\n');
        }
        StringBuilder head = new StringBuilder();
        head.append("CENSUS of the game's compiled sampler trees, Minecraft 26.3, generated by out/harness/flatten/Census.java (do not edit by hand).\n");
        head.append("Seed ").append(seed).append(" (the tree shape does not depend on the seed; the noise objects do).\n");
        head.append("Rules: a node is a distinct object (identity) reached from a root by SamplerTree.children (record components and fields, arrays, lists,\n");
        head.append("splines' coordinates). depth = nodes on the longest path. 'reached more than once' = nodes with 2 or more distinct parents inside the function.\n");
        head.append("Roots per preset: the eight NoiseRouter functions through RandomState.getSampler, and the DensitySampler$Bound fields of the aquifer of a NoiseChunk.\n");
        head.append("Every number below was produced by one run; the command is in docs/fronts/flatten.md.\n\n");
        head.append("TABLE: every distinct sampler class over all seven presets (per preset the union of its functions and aquifer, each object once; summed over presets), most frequent first\n");
        List<Map.Entry<String, Integer>> sorted = new ArrayList<>(total.entrySet());
        sorted.sort((a, b) -> b.getValue() != a.getValue().intValue() ? b.getValue() - a.getValue() : a.getKey().compareTo(b.getKey()));
        int sum = 0;
        for (Map.Entry<String, Integer> c : sorted) {
            head.append(String.format("  %6d  %s%n", c.getValue(), c.getKey()));
            sum += c.getValue();
        }
        head.append(String.format("  %6d  TOTAL nodes, %d distinct classes%n", sum, sorted.size()));
        Path p = Path.of(System.getProperty("census.out", "census.txt"));
        Files.writeString(p, head.toString() + out, StandardCharsets.UTF_8);
        PrintStream ps = System.err;
        ps.println("wrote " + p + " bytes " + Files.size(p) + ", classes " + sorted.size() + ", nodes " + sum);
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        Thread t = new Thread(null, () -> {
            try {
                body();
            } catch (Exception e) {
                e.printStackTrace();
                System.exit(2);
            }
        }, "census", 256L << 20);
        t.start();
        t.join();
        System.exit(0);
    }
}
