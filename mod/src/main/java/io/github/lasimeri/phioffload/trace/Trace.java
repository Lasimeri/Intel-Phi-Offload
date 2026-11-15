package io.github.lasimeri.phioffload.trace;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.LongAdder;

/**
 * Counters of where the game spends its time in the three places the card is meant to take over:
 * noise volume fills, terrain building, and world updates. Fed by the mixins, read by the profile
 * file. Every method is safe from any thread; a nested call of the same kind is timed once, at its
 * outermost level.
 */
public final class Trace {
    public static final int PERLIN = 0;
    public static final int SMEARED = 1;
    public static final int STACK = 2;
    public static final int FILL = 3;
    public static final int SURFACE = 4;
    public static final int CARVERS = 5;
    public static final int TICK = 6;
    public static final int TICK_CHUNK = 7;
    public static final int SAMPLE_VOLUME = 8;
    private static final int N = 9;
    private static final int SHAPE_CAP = 2048;
    private static final String[] NAMES = {
        "PerlinNoise.addToVolume", "SmearedPerlinNoise.addToVolume", "NoiseStack.addToVolume",
        "NoiseBasedChunkGenerator.doFill", "NoiseBasedChunkGenerator.buildSurface",
        "NoiseBasedChunkGenerator.generateCarvers", "ServerLevel.tick", "ServerLevel.tickChunk",
        "DensitySampler.Bound.sampleVolume"};

    /** A volume as a fill saw it: its grid, its steps and the two scales. */
    public record Shape(int sizeX, int sizeY, int sizeZ, int stepX, int stepY, int stepZ, double scaleXz, double scaleY) {}

    private static final LongAdder[] CALLS = new LongAdder[N];
    private static final LongAdder[] NANOS = new LongAdder[N];
    private static final LongAdder[] POINTS = new LongAdder[N];
    private static final AtomicLong[] MAX = new AtomicLong[N];
    private static final List<Set<Long>> THREADS = new ArrayList<>();
    private static final Map<Shape, LongAdder[]> SHAPES = new ConcurrentHashMap<>();
    private static final LongAdder SHAPES_DROPPED = new LongAdder();
    private static final ThreadLocal<long[]> STATE = ThreadLocal.withInitial(() -> new long[2 * N]);
    private static volatile long since = System.nanoTime();
    private static volatile String card = "card check: not run yet";

    static {
        for (int i = 0; i < N; i++) {
            CALLS[i] = new LongAdder();
            NANOS[i] = new LongAdder();
            POINTS[i] = new LongAdder();
            MAX[i] = new AtomicLong();
            THREADS.add(ConcurrentHashMap.newKeySet());
        }
    }

    private Trace() {}

    public static void enter(int kind) {
        long[] s = STATE.get();
        if (s[N + kind]++ == 0) {
            s[kind] = System.nanoTime();
        }
    }

    /** The outermost call's nanoseconds, or -1 for a nested one. */
    public static long exit(int kind) {
        long[] s = STATE.get();
        if (s[N + kind] <= 0) {
            s[N + kind] = 0;
            return -1;
        }
        if (--s[N + kind] != 0) {
            return -1;
        }
        long dt = System.nanoTime() - s[kind];
        CALLS[kind].increment();
        NANOS[kind].add(dt);
        MAX[kind].accumulateAndGet(dt, Math::max);
        if (kind != TICK_CHUNK) { // millions of calls on one thread: the set would cost more than it tells
            THREADS.get(kind).add(Thread.currentThread().threadId());
        }
        return dt;
    }

    /** A finished volume fill: its points, and for the plain Perlin fill its shape. */
    public static void volume(int kind, long nanos, Shape shape) {
        if (nanos < 0) {
            return;
        }
        long points = (long) shape.sizeX() * shape.sizeY() * shape.sizeZ();
        POINTS[kind].add(points);
        if (kind != PERLIN) {
            return;
        }
        LongAdder[] a = SHAPES.get(shape);
        if (a == null) {
            if (SHAPES.size() >= SHAPE_CAP) {
                SHAPES_DROPPED.increment();
                return;
            }
            a = SHAPES.computeIfAbsent(shape, k -> new LongAdder[] {new LongAdder(), new LongAdder()});
        }
        a[0].increment();
        a[1].add(nanos);
    }

    public static void card(String line) {
        card = line;
    }

    public static void reset() {
        for (int i = 0; i < N; i++) {
            CALLS[i].reset();
            NANOS[i].reset();
            POINTS[i].reset();
            MAX[i].set(0);
            THREADS.get(i).clear();
        }
        SHAPES.clear();
        SHAPES_DROPPED.reset();
        since = System.nanoTime();
    }

    /** The whole state as lines: one per counter, then the volume shapes by time. */
    public static List<String> report() {
        List<String> out = new ArrayList<>();
        out.add(String.format("phioffload trace 0.5.2, %.1f s since reset", (System.nanoTime() - since) / 1e9));
        out.add(card);
        for (int i = 0; i < N; i++) {
            long calls = CALLS[i].sum();
            long nanos = NANOS[i].sum();
            long points = POINTS[i].sum();
            String line = String.format("%-42s calls %10d  total %12.3f ms  mean %10.3f us  max %10.3f us  threads %d",
                NAMES[i], calls, nanos / 1e6, calls == 0 ? 0.0 : nanos / 1e3 / calls, MAX[i].get() / 1e3, THREADS.get(i).size());
            if (points > 0) {
                line += String.format("  points %d  %.3f ns a point", points, (double) nanos / points);
            }
            out.add(line);
        }
        long fills = CALLS[FILL].sum();
        if (fills > 0) {
            out.add(String.format("per doFill: %.2f Perlin fills, %.2f smeared fills, %.2f stack fills, %.0f Perlin points, %.2f volume samplings",
                (double) CALLS[PERLIN].sum() / fills, (double) CALLS[SMEARED].sum() / fills, (double) CALLS[STACK].sum() / fills,
                (double) POINTS[PERLIN].sum() / fills, (double) CALLS[SAMPLE_VOLUME].sum() / fills));
        }
        List<Map.Entry<Shape, LongAdder[]>> shapes = new ArrayList<>(SHAPES.entrySet());
        shapes.sort(Comparator.comparingLong((Map.Entry<Shape, LongAdder[]> e) -> -e.getValue()[1].sum()));
        out.add(String.format("Perlin fill shapes: %d distinct (grid, steps, scales), %d fills past the cap of %d not listed",
            shapes.size(), SHAPES_DROPPED.sum(), SHAPE_CAP));
        for (int i = 0; i < shapes.size() && i < 24; i++) {
            Shape s = shapes.get(i).getKey();
            long calls = shapes.get(i).getValue()[0].sum();
            long nanos = shapes.get(i).getValue()[1].sum();
            long points = (long) s.sizeX() * s.sizeY() * s.sizeZ();
            out.add(String.format("  %3d x %3d x %3d step %d,%d,%d scale %.6g %.6g  fills %9d  total %10.3f ms  %.3f ns a point",
                s.sizeX(), s.sizeY(), s.sizeZ(), s.stepX(), s.stepY(), s.stepZ(), s.scaleXz(), s.scaleY(), calls, nanos / 1e6,
                calls == 0 ? 0.0 : (double) nanos / calls / points));
        }
        return out;
    }
}
