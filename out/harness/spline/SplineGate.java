import io.github.lasimeri.phioffload.dp.spline.SplineFlattener;
import java.io.BufferedOutputStream;
import java.io.DataOutputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collection;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Random;
import net.minecraft.core.Holder;
import net.minecraft.resources.ResourceKey;
import net.minecraft.util.CubicSpline;
import net.minecraft.util.Interval;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;
import net.minecraft.world.level.levelgen.densityfunction.op.SplineFunction;

/**
 * Gate of the spline kernel: Java side. Collects every SplineFunction of the seven generator presets'
 * noise routers and builds synthetic splines (flat, wide, one point, nested to depth 3, extreme,
 * constant root). Each is compiled by the game's own SplineFunction.compileSampler with stub
 * coordinate samplers (a DensitySampler that fills the buffer from a prepared float array), run by
 * the game's sampler over a volume (sampleVolume) and point by point (sampleValue), and written with
 * its flattened table to a case file that splinegate.c replays through the kernel.
 *
 * Case file, little endian: u32 ncases; per case: u32 namelen, name bytes, u32 famlen, family bytes,
 * u32 paramslen, params, u32 ncoord, u32 npts, ncoord * npts float bits, npts game bits by sampleVolume,
 * npts game bits by sampleValue.
 */
public final class SplineGate {
    /** A DensitySampler that answers from an array: the coordinate of a spline, fed arbitrary values. */
    static final class Stub implements DensitySampler {
        float[] data;

        @Override
        public void sampleVolume(SamplerContext context, DensityBuffer buffer, DensityVolume volume) {
            for (int i = 0; i < volume.size(); i++) {
                buffer.set(i, data[i]);
            }
        }

        @Override
        public float sampleValue(SamplerContext context, int x, int y, int z) {
            return data[x];
        }
    }

    /** A DensityFunction that is only a handle: compileSampler gives the stub, range gives a fixed interval. */
    static DensityFunction handle(Stub stub, Interval range) {
        return (DensityFunction) Proxy.newProxyInstance(SplineGate.class.getClassLoader(), new Class<?>[] {DensityFunction.class}, (p, m, a) -> {
            switch (m.getName()) {
                case "compileSampler": return stub;
                case "range": return range;
                case "equals": return p == a[0];
                case "hashCode": return System.identityHashCode(p);
                case "toString": return "stub-handle";
                default: throw new UnsupportedOperationException(m.getName());
            }
        });
    }

    static final DensityFunction.CompileContext CTX = (DensityFunction.CompileContext) Proxy.newProxyInstance(SplineGate.class.getClassLoader(),
        new Class<?>[] {DensityFunction.CompileContext.class}, (p, m, a) -> { throw new UnsupportedOperationException(m.getName()); });

    static final int NPTS = 4096;
    static DataOutputStream out;
    static int cases;
    static int refused;
    static final Map<String, Integer> refusedWhy = new HashMap<>();
    static final Map<String, int[]> famCases = new HashMap<>();

    // ------------------------------------------------------------------------------------ walking the presets
    record Found(String name, SplineFunction fn) {}

    static void walk(Object o, String key, Map<Object, Boolean> seen, List<Found> found) throws ReflectiveOperationException {
        if (o == null || seen.put(o, Boolean.TRUE) != null) {
            return;
        }
        if (o instanceof Holder<?> h) {
            String k = h.unwrapKey().map(SplineGate::shortKey).orElse(key);
            if (h.isBound()) {
                walk(h.value(), k, seen, found);
            }
            return;
        }
        if (o instanceof SplineFunction sf) {
            found.add(new Found(key, sf));
            List<Object> fns = new ArrayList<>();
            sf.spline().forEachCoordinate(c -> fns.add(c.function()));
            for (Object f : fns) {
                walk(f, key, seen, found);
            }
            return;
        }
        if (o instanceof Collection<?> c) {
            for (Object e : c) {
                walk(e, key, seen, found);
            }
            return;
        }
        if (o instanceof DensityFunction) {
            for (Class<?> k = o.getClass(); k != null && k != Object.class; k = k.getSuperclass()) {
                for (Field f : k.getDeclaredFields()) {
                    if (Modifier.isStatic(f.getModifiers())) {
                        continue;
                    }
                    Class<?> t = f.getType();
                    if (DensityFunction.class.isAssignableFrom(t) || Holder.class.isAssignableFrom(t) || Collection.class.isAssignableFrom(t) || t == Object.class) {
                        f.setAccessible(true);
                        walk(f.get(o), key, seen, found);
                    }
                }
            }
        }
    }

    static String shortKey(ResourceKey<?> k) {
        String s = k.toString();
        int i = s.lastIndexOf(" / ");
        return (i >= 0 ? s.substring(i + 3) : s).replace("]", "");
    }

    // ------------------------------------------------------------------------------------ one case
    static final Random RND = new Random(20261115L);

    static float randomSpecial(Random r) {
        switch (r.nextInt(16)) {
            case 0: return 0.0f;
            case 1: return -0.0f;
            case 2: return Float.NaN;
            case 3: return Float.intBitsToFloat(0xFFC00000);
            case 4: return Float.intBitsToFloat(0x7F800001 + r.nextInt(0x3FFFFF));
            case 5: return Float.POSITIVE_INFINITY;
            case 6: return Float.NEGATIVE_INFINITY;
            case 7: return Float.MAX_VALUE;
            case 8: return -Float.MAX_VALUE;
            case 9: return Float.MIN_NORMAL;
            case 10: return -Float.MIN_NORMAL;
            case 11: return Float.MIN_VALUE;
            case 12: return -Float.MIN_VALUE;
            case 13: return Float.intBitsToFloat(1 + r.nextInt(0x7FFFFF));
            case 14: return -Float.intBitsToFloat(1 + r.nextInt(0x7FFFFF));
            default: return Float.intBitsToFloat(r.nextInt() | 0x7F800000 & 0x7F7FFFFF);
        }
    }

    /** NPTS values for one coordinate: on, next to, between and far outside its locations, and every special. */
    static float[] points(float[] locs, Random r) {
        float lo = Float.POSITIVE_INFINITY;
        float hi = Float.NEGATIVE_INFINITY;
        for (float l : locs) {
            lo = Math.min(lo, l);
            hi = Math.max(hi, l);
        }
        if (locs.length == 0) {
            lo = -1;
            hi = 1;
        }
        float span = (hi - lo) * 0.25f + 0.05f;
        float[] d = new float[NPTS];
        for (int i = 0; i < NPTS; i++) {
            int c = r.nextInt(100);
            float v;
            if (c < 33 || locs.length == 0 && c < 70) {
                v = lo - span + r.nextFloat() * (hi - lo + 2 * span);
            } else if (c < 58) {
                v = locs[r.nextInt(locs.length)];
            } else if (c < 66) {
                v = Math.nextUp(locs[r.nextInt(locs.length)]);
            } else if (c < 74) {
                v = Math.nextDown(locs[r.nextInt(locs.length)]);
            } else if (c < 82) {
                v = randomSpecial(r);
            } else if (c < 90) { // 2^-60 .. 2^-160: tiny and denormal dividends at a zero location
                v = (r.nextBoolean() ? 1 : -1) * (float) Math.scalb(1.0 + r.nextDouble(), -(60 + r.nextInt(100)));
            } else if (c < 95) {
                v = (r.nextBoolean() ? 1 : -1) * (float) Math.scalb(1.0 + r.nextDouble(), r.nextInt(128));
            } else {
                v = lo + (float) r.nextGaussian() * (hi - lo + 0.01f);
            }
            d[i] = v;
        }
        return d;
    }

    static void emitCase(String name, String family, SplineFunction raw, Map<DensityFunction, Stub> stubs, Interval range, Random r) throws Exception {
        // The game's own compile: the coordinates of the spline replaced by stub handles, equal functions sharing one (as the game dedupes).
        Map<DensityFunction, DensityFunction> handles = new HashMap<>();
        Map<DensityFunction, Stub> stubOf = new HashMap<>();
        CubicSpline<SplineFunction.Coordinate> mapped = raw.spline().mapCoordinates(c -> {
            DensityFunction h = handles.computeIfAbsent(c.function(), fn -> {
                Stub s = new Stub();
                DensityFunction hf = handle(s, fn.range());
                stubOf.put(hf, s);
                return hf;
            });
            return new SplineFunction.Coordinate(h);
        });
        DensitySampler sampler = new SplineFunction(mapped).compileSampler(CTX);
        SplineFlattener.Result flat;
        try {
            flat = SplineFlattener.flatten(sampler);
        } catch (SplineFlattener.NotOffloadable e) {
            refused++;
            refusedWhy.merge(e.getMessage().replaceAll("[-0-9.E]+", "#"), 1, Integer::sum);
            famCases.computeIfAbsent(family, k -> new int[2])[1]++;
            return;
        }
        int nc = flat.coordinates.length;
        float[][] data = new float[nc][];
        for (int c = 0; c < nc; c++) {
            data[c] = points(flat.locations[c], r);
            ((Stub) flat.coordinates[c]).data = data[c];
        }
        DensityVolume volume = new DensityVolume(NPTS, 1, 1, 0, 0, 0);
        DensityBuffer buffer = DensityBuffer.createUnpooled(volume.size());
        sampler.bind(SamplerContext.EMPTY_UNCACHED).sampleVolume(buffer, volume);
        int[] ev = new int[NPTS];
        int[] ep = new int[NPTS];
        for (int i = 0; i < NPTS; i++) {
            ev[i] = Float.floatToRawIntBits(buffer.get(i));
            ep[i] = Float.floatToRawIntBits(sampler.sampleValue(SamplerContext.EMPTY_UNCACHED, i, 0, 0));
        }
        putStr(name);
        putStr(family);
        out.writeInt(Integer.reverseBytes(flat.params.length));
        out.write(flat.params);
        out.writeInt(Integer.reverseBytes(nc));
        out.writeInt(Integer.reverseBytes(NPTS));
        for (int c = 0; c < nc; c++) {
            for (float f : data[c]) {
                out.writeInt(Integer.reverseBytes(Float.floatToRawIntBits(f)));
            }
        }
        for (int v : ev) {
            out.writeInt(Integer.reverseBytes(v));
        }
        for (int v : ep) {
            out.writeInt(Integer.reverseBytes(v));
        }
        cases++;
        famCases.computeIfAbsent(family, k -> new int[2])[0]++;
    }

    /** RandomState.getSampler wraps a function in slice samplers when its domain allows (SliceFunction$YSampler): the spline sampler is inside. */
    static DensitySampler innerSpline(DensitySampler s, int depth) throws ReflectiveOperationException {
        if (s.getClass().getName().endsWith("op.SplineFunction$Sampler")) {
            return s;
        }
        if (depth > 6) {
            return null;
        }
        for (Class<?> k = s.getClass(); k != null && k != Object.class; k = k.getSuperclass()) {
            for (Field f : k.getDeclaredFields()) {
                if (!Modifier.isStatic(f.getModifiers()) && DensitySampler.class.isAssignableFrom(f.getType())) {
                    f.setAccessible(true);
                    DensitySampler r = innerSpline((DensitySampler) f.get(s), depth + 1);
                    if (r != null) {
                        return r;
                    }
                }
            }
        }
        return null;
    }

    /** End to end on real terrain: the spline compiled by the game's RandomState (real coordinate samplers), the coordinates evaluated over a chunk volume by the game, the spline by the game. */
    static void emitReal(String name, String family, SplineFunction fn, net.minecraft.world.level.levelgen.RandomState state, DensityVolume volume) throws Exception {
        DensitySampler outer = Boot.sampler(state, fn);
        DensitySampler sampler = innerSpline(outer, 0);
        Boot.out("  " + name + ": game sampler " + outer.getClass().getSimpleName() + (sampler == outer ? "" : " around " + sampler.getClass().getSimpleName()));
        SplineFlattener.Result flat;
        try {
            flat = SplineFlattener.flatten(sampler);
        } catch (SplineFlattener.NotOffloadable e) {
            refused++;
            refusedWhy.merge(e.getMessage().replaceAll("[-0-9.E]+", "#"), 1, Integer::sum);
            famCases.computeIfAbsent(family, k -> new int[2])[1]++;
            return;
        }
        int n = volume.size();
        float[][] data = new float[flat.coordinates.length][];
        for (int c = 0; c < data.length; c++) {
            DensityBuffer b = DensityBuffer.createUnpooled(n);
            flat.coordinates[c].bind(SamplerContext.EMPTY_UNCACHED).sampleVolume(b, volume);
            data[c] = new float[n];
            for (int i = 0; i < n; i++) {
                data[c][i] = b.get(i);
            }
        }
        DensityBuffer res = DensityBuffer.createUnpooled(n);
        sampler.bind(SamplerContext.EMPTY_UNCACHED).sampleVolume(res, volume);
        putStr(name);
        putStr(family);
        out.writeInt(Integer.reverseBytes(flat.params.length));
        out.write(flat.params);
        out.writeInt(Integer.reverseBytes(data.length));
        out.writeInt(Integer.reverseBytes(n));
        for (float[] d : data) {
            for (float f : d) {
                out.writeInt(Integer.reverseBytes(Float.floatToRawIntBits(f)));
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < n; i++) {
                out.writeInt(Integer.reverseBytes(Float.floatToRawIntBits(res.get(i))));
            }
        }
        cases++;
        famCases.computeIfAbsent(family, k -> new int[2])[0]++;
    }

    static void putStr(String s) throws IOException {
        byte[] b = s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        out.writeInt(Integer.reverseBytes(b.length));
        out.write(b);
    }

    // ------------------------------------------------------------------------------------ synthetic splines
    static float randLoc(Random r, boolean extreme) {
        if (extreme) {
            switch (r.nextInt(6)) {
                case 0: return 0.0f;
                case 1: return (float) Math.scalb(1.0 + r.nextDouble(), -37) * (r.nextBoolean() ? 1 : -1);
                case 2: return (float) Math.scalb(1.0 + r.nextDouble() * 0.99, 59) * (r.nextBoolean() ? 1 : -1);
                case 3: return Float.intBitsToFloat(0x2D000000) * (r.nextBoolean() ? 1 : -1);
                case 4: return Float.intBitsToFloat(0x5D800000) * (r.nextBoolean() ? 1 : -1);
                default: return (float) Math.scalb(1.0 + r.nextDouble(), r.nextInt(97) - 37) * (r.nextBoolean() ? 1 : -1);
            }
        }
        return (r.nextFloat() * 3.0f - 1.5f);
    }

    static float randValue(Random r, boolean extreme) {
        int c = r.nextInt(100);
        if (extreme) {
            if (c < 6) return Float.NaN;
            if (c < 12) return r.nextBoolean() ? Float.POSITIVE_INFINITY : Float.NEGATIVE_INFINITY;
            if (c < 22) return (r.nextBoolean() ? 1 : -1) * (float) Math.scalb(1.0 + r.nextDouble(), r.nextInt(250) - 125);
            if (c < 30) return Float.intBitsToFloat(r.nextInt(0x7FFFFF));
            if (c < 36) return r.nextBoolean() ? 0.0f : -0.0f;
        }
        if (c < 5) return 0.0f;
        if (c < 8) return -0.0f;
        if (c < 12) return (r.nextBoolean() ? 1 : -1) * (float) Math.scalb(1.0 + r.nextDouble(), r.nextInt(60) - 30);
        return r.nextFloat() * 4.0f - 2.0f;
    }

    /** The game refuses a NaN constant root (Interval.ofExact), so the constant-root family has none. */
    static float finiteOrNegZero(float f) {
        return Float.isNaN(f) ? -0.0f : f;
    }

    static float randDer(Random r, boolean extreme) {
        int c = r.nextInt(100);
        if (extreme) {
            if (c < 5) return Float.NaN;
            if (c < 10) return r.nextBoolean() ? Float.POSITIVE_INFINITY : Float.NEGATIVE_INFINITY;
            if (c < 22) return (r.nextBoolean() ? 1 : -1) * (float) Math.scalb(1.0 + r.nextDouble(), r.nextInt(250) - 125);
        }
        if (c < 14) return 0.0f;
        if (c < 18) return -0.0f;
        return r.nextFloat() * 6.0f - 3.0f;
    }

    static float[] ascending(Random r, int n, boolean extreme) {
        java.util.TreeSet<Float> set = new java.util.TreeSet<>();
        int guard = 0;
        while (set.size() < n && guard++ < 100 * n) {
            float f = randLoc(r, extreme);
            if (f == 0.0f) {
                f = 0.0f; // one zero, never both zeros
            }
            if (f != 0.0f && (Math.abs(f) < 0x1p-37f || Math.abs(f) > 0x1p60f)) {
                continue;
            }
            set.add(f);
        }
        float[] a = new float[set.size()];
        int i = 0;
        for (float f : set) {
            a[i++] = f;
        }
        return a;
    }

    static CubicSpline<SplineFunction.Coordinate> gen(Random r, int depth, int maxN, boolean extreme, SplineFunction.Coordinate[] coords) {
        int n = 1 + r.nextInt(maxN);
        float[] loc = ascending(r, n, extreme);
        n = loc.length;
        List<CubicSpline<SplineFunction.Coordinate>> vals = new ArrayList<>();
        float[] der = new float[n];
        for (int i = 0; i < n; i++) {
            der[i] = randDer(r, extreme);
            if (depth > 1 && r.nextInt(100) < 45) {
                vals.add(gen(r, depth - 1, Math.max(2, maxN / 2), extreme, coords));
            } else {
                vals.add(CubicSpline.constant(randValue(r, extreme)));
            }
        }
        return new CubicSpline.Multipoint<>(coords[r.nextInt(coords.length)], loc, vals, der);
    }

    static void synthetic(String family, int count, int depth, int maxN, boolean extreme, int maxCoords) throws Exception {
        for (int k = 0; k < count; k++) {
            Random r = new Random(RND.nextLong());
            int nco = 1 + r.nextInt(maxCoords);
            SplineFunction.Coordinate[] coords = new SplineFunction.Coordinate[nco];
            for (int c = 0; c < nco; c++) {
                coords[c] = new SplineFunction.Coordinate(new TagFn(c + 1000 * k));
            }
            CubicSpline<SplineFunction.Coordinate> sp = family.equals("synthetic-constant-root")
                ? CubicSpline.constant(finiteOrNegZero(randValue(r, true))) : gen(r, depth, maxN, extreme, coords);
            if (family.equals("synthetic-point1")) {
                float[] l = {randLoc(r, false)};
                sp = new CubicSpline.Multipoint<>(coords[0], l, List.of(CubicSpline.constant(randValue(r, false))), new float[] {randDer(r, false)});
            }
            emitCase(family + "#" + k, family, new SplineFunction(sp), null, Interval.INFINITE, r);
        }
    }

    /** A distinct coordinate function for synthetic splines (equal only to itself). */
    record TagFn(int tag) implements DensityFunction {
        @Override public DensitySampler compileSampler(CompileContext c) { return new Stub(); }
        @Override public DensityFunction rewriteChildren(net.minecraft.world.level.levelgen.densityfunction.DfRewriteRule rule) { return this; }
        @Override public Interval range() { return Interval.INFINITE; }
        @Override public int domainAxes() { return 0; }
        @Override public com.mojang.serialization.MapCodec<? extends DensityFunction> codec() { throw new UnsupportedOperationException(); }
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        out = new DataOutputStream(new BufferedOutputStream(new FileOutputStream(args[0]), 1 << 20));
        out.writeInt(0); // case count patched by the reader: ncases unknown, the file ends with a zero length name
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        for (int p = 0; p < names.length; p++) {
            NoiseGeneratorSettings s = Boot.settings(keys.get(p));
            Object router = s.noiseRouter();
            List<Found> found = new ArrayList<>();
            Map<Object, Boolean> seen = new IdentityHashMap<>();
            for (Field f : router.getClass().getDeclaredFields()) {
                if (!Modifier.isStatic(f.getModifiers()) && DensityFunction.class.isAssignableFrom(f.getType())) {
                    f.setAccessible(true);
                    walk(f.get(router), "router." + f.getName(), seen, found);
                }
            }
            Boot.out("preset " + names[p] + ": " + found.size() + " SplineFunction objects found in the noise router");
            int i = 0; // the same spline 8 times, each with its own 4096 points per coordinate
            net.minecraft.world.level.levelgen.RandomState st = Boot.randomState(s, 20261115L);
            for (Found f : found) {
                for (int c = 0; c < 3; c++) {
                    emitReal(names[p] + "/" + f.name() + "@chunk" + c, "realterrain-" + names[p], f.fn(), st, Boot.chunkVolume(s, 3 + 40 * c, -7 - 11 * c));
                }
            }
            for (int rep = 0; rep < 8; rep++) for (Found f : found) {
                emitCase(names[p] + "/" + f.name() + "#" + i++ + "r" + rep, "real-" + names[p], f.fn(), null, Interval.INFINITE, new Random(RND.nextLong()));
            }
        }
        int m = args.length > 1 ? Integer.parseInt(args[1]) : 1;
        synthetic("synthetic-flat", 60 * m, 1, 10, false, 1);
        synthetic("synthetic-wide", 40 * m, 1, 200, false, 1);
        synthetic("synthetic-point1", 30 * m, 1, 1, false, 1);
        synthetic("synthetic-nested2", 60 * m, 2, 8, false, 3);
        synthetic("synthetic-nested3", 60 * m, 3, 8, false, 4);
        synthetic("synthetic-extreme", 60 * m, 3, 8, true, 3);
        synthetic("synthetic-constant-root", 10 * m, 1, 1, false, 1);
        putStr(""); // end mark: an empty name
        out.close();
        Boot.out("SplineGate: wrote " + cases + " cases, " + refused + " refused by the flattener");
        for (Map.Entry<String, Integer> e : refusedWhy.entrySet()) {
            Boot.out("  refused " + e.getValue() + " x: " + e.getKey());
        }
        for (Map.Entry<String, int[]> e : new java.util.TreeMap<>(famCases).entrySet()) {
            Boot.out("  family " + e.getKey() + ": " + e.getValue()[0] + " cases written, " + e.getValue()[1] + " refused");
        }
        System.exit(0);
    }
}
