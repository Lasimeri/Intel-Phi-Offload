package io.github.lasimeri.phioffload.offload;

import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.PerlinRequest;
import io.github.lasimeri.phioffload.card.Pvc;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.WeakHashMap;
import java.util.concurrent.atomic.LongAdder;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.Noise;

/**
 * The offload: the volume fills of PerlinNoise and SmearedPerlinNoise on the card's pool, one request for a chunk.
 * (fudge is NaN for the first and the noise's fudgeYScale for the second; the card runs the same kernel for both.)
 *
 * While a chunk's terrain is filled, every Perlin fill is looked up among the fills the card
 * computed for this chunk before the fill started; a fill found there is served from the card's
 * floats, any other runs the game's own code. The list of fills to ask for is learned: it is what
 * the previous chunk of the same generator asked for, moved to the new chunk's place. A wrong
 * guess costs time and never correctness.
 *
 * Modes: OFF (nothing happens), CHECK (the card computes, the game's own result goes into the
 * world, every card float is compared with it and mismatches are counted), ON (the card's floats
 * go into the world).
 */
public final class Offload {
    public enum Mode { OFF, CHECK, ON }

    /** A fill as the game asks for it, relative to its chunk, with the noise's state. */
    private record Key(Object noise, int sizeX, int sizeY, int sizeZ, int relX, int minY, int relZ, int stepX, int stepY, int stepZ,
        double scaleXz, double scaleY, float amplitude, double fudge) {}

    /** What a request needs beyond the key: the noise's private state. */
    private record Source(Key key, byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap) {}

    private static final class Chunk {
        Object generator;
        int originX;
        int originZ;
        boolean bypass;
        final Map<Key, Integer> served = new HashMap<>();
        final LinkedHashSet<Key> asked = new LinkedHashSet<>();
        final Map<Key, Source> sources = new HashMap<>();
        float[] results = new float[0];
    }

    private static final int MAX_FILLS = 512;
    private static final int BLOCK_BYTES = 2 << 20;
    private static final int MAX_OUT_FLOATS = 3 << 20;
    private static final int MAX_ERRORS = 3;
    private static final String WINDOW = "/dev/shm/phi-hostmem";

    private static final ThreadLocal<Chunk> CHUNK = new ThreadLocal<>();
    private static final ThreadLocal<ByteBuffer> BLOCK = ThreadLocal.withInitial(() -> ByteBuffer.allocate(BLOCK_BYTES));
    private static final ThreadLocal<float[]> RESULTS = ThreadLocal.withInitial(() -> new float[0]);
    private static final Map<Object, Source[]> RECIPES = Collections.synchronizedMap(new WeakHashMap<>());

    private static volatile Mode mode = Mode.OFF;
    private static volatile String state = "offload: off";
    private static Pvc card;

    private static final LongAdder CHUNKS = new LongAdder();
    private static final LongAdder REQUESTS = new LongAdder();
    private static final LongAdder ASKED = new LongAdder();
    private static final LongAdder SERVED = new LongAdder();
    private static final LongAdder MISSED = new LongAdder();
    private static final LongAdder POINTS = new LongAdder();
    private static final LongAdder BUILD_NS = new LongAdder();
    private static final LongAdder WAIT_NS = new LongAdder();
    private static final LongAdder CARD_NS = new LongAdder();
    private static final LongAdder COMPARED = new LongAdder();
    private static final LongAdder MISMATCHED = new LongAdder();
    private static final LongAdder ERRORS = new LongAdder();

    private Offload() {}

    public static void configure(Mode wanted) {
        mode = wanted;
        state = "offload: " + wanted.name().toLowerCase();
    }

    public static Mode mode() {
        return mode;
    }

    /** A chunk's terrain fill starts on this thread. */
    public static void beginChunk(Object generator, int originX, int originZ) {
        if (mode == Mode.OFF) {
            return;
        }
        Chunk c = new Chunk();
        c.generator = generator;
        c.originX = originX;
        c.originZ = originZ;
        CHUNK.set(c);
        CHUNKS.increment();
        Source[] recipe = RECIPES.get(generator);
        if (recipe != null && recipe.length > 0) {
            request(c, recipe);
        }
    }

    /** The chunk's terrain fill is over: what it asked for becomes the next chunk's list. */
    public static void endChunk() {
        Chunk c = CHUNK.get();
        if (c == null) {
            return;
        }
        CHUNK.remove();
        if (c.asked.isEmpty()) {
            return;
        }
        List<Source> next = new ArrayList<>(Math.min(c.asked.size(), MAX_FILLS));
        for (Key k : c.asked) {
            if (next.size() == MAX_FILLS) {
                break;
            }
            next.add(c.sources.get(k));
        }
        RECIPES.put(c.generator, next.toArray(new Source[0]));
    }

    /**
     * A Perlin fill is about to run. True when the card's result has been added to the buffer and
     * the game's own code must be skipped.
     */
    public static boolean serve(Noise noise, byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap, double fudge,
        DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude) {
        Chunk c = CHUNK.get();
        if (c == null || c.bypass) {
            return false;
        }
        Key key = new Key(noise, volume.sizeX(), volume.sizeY(), volume.sizeZ(), volume.minBlockX() - c.originX, volume.minBlockY(),
            volume.minBlockZ() - c.originZ, volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), scaleXz, scaleY, amplitude, fudge);
        if (c.asked.add(key)) {
            c.sources.put(key, new Source(key, perms, offsetX, offsetY, offsetZ, wrap));
        }
        Integer at = c.served.get(key);
        if (at == null) {
            MISSED.increment();
            return false;
        }
        int sx = key.sizeX();
        int sy = key.sizeY();
        int columns = sx * key.sizeZ();
        int syp = PerlinRequest.paddedY(sy);
        float[] r = c.results;
        SERVED.increment();
        POINTS.add((long) columns * sy);
        if (mode == Mode.CHECK) {
            // The game's own result, into a buffer of its own; that is what the world gets.
            DensityBuffer own = DensityBuffer.createUnpooled(columns * sy);
            c.bypass = true;
            try {
                noise.addToVolume(own, volume, scaleXz, scaleY, amplitude);
            } finally {
                c.bypass = false;
            }
            long bad = 0;
            for (int col = 0, i = 0; col < columns; col++) {
                for (int y = 0; y < sy; y++, i++) {
                    float mine = own.get(i);
                    bad += Float.floatToRawIntBits(mine) != Float.floatToRawIntBits(r[at + col * syp + y]) ? 1 : 0;
                    buffer.addTo(i, mine);
                }
            }
            COMPARED.add((long) columns * sy);
            MISMATCHED.add(bad);
            return true;
        }
        for (int col = 0, i = 0; col < columns; col++) {
            for (int y = 0; y < sy; y++, i++) {
                buffer.addTo(i, r[at + col * syp + y]);
            }
        }
        return true;
    }

    private static void request(Chunk c, Source[] recipe) {
        long t0 = System.nanoTime();
        ByteBuffer block = BLOCK.get();
        PerlinRequest req = new PerlinRequest(block, MAX_FILLS);
        Map<Object, Integer> noises = new HashMap<>();
        List<Key> order = new ArrayList<>(recipe.length);
        List<Integer> index = new ArrayList<>(recipe.length);
        for (Source s : recipe) {
            Key k = s.key();
            long floats = (long) k.sizeX() * k.sizeZ() * PerlinRequest.paddedY(k.sizeY());
            if (req.outFloats() + floats > MAX_OUT_FLOATS) {
                break;
            }
            Integer noiseOff = noises.get(k.noise());
            if (noiseOff == null) {
                noiseOff = req.noise(s.perms());
                if (noiseOff < 0) {
                    break;
                }
                noises.put(k.noise(), noiseOff);
            }
            int at = req.fill(noiseOff, s.perms(), s.offsetX(), s.offsetY(), s.offsetZ(), k.sizeX(), k.sizeY(), k.sizeZ(),
                c.originX + k.relX(), k.minY(), c.originZ + k.relZ(), k.stepX(), k.stepY(), k.stepZ(), k.scaleXz(), k.scaleY(),
                k.amplitude(), k.fudge(), s.wrap());
            if (at < 0) {
                break;
            }
            order.add(k);
            index.add(at);
        }
        if (order.isEmpty()) {
            return;
        }
        int bytes = req.finish();
        int outFloats = req.outFloats();
        float[] results = RESULTS.get();
        if (results.length < outFloats) {
            results = new float[outFloats];
            RESULTS.set(results);
        }
        long t1 = System.nanoTime();
        Pvc.Reply rep;
        Pvc.LOCK.lock();
        long t2 = System.nanoTime();
        try {
            Pvc p = card();
            if (p == null) {
                return;
            }
            rep = p.fills(block.array(), bytes, order.size(), results, outFloats, 120);
        } catch (RuntimeException e) {
            fail("the card did not answer: " + e.getMessage());
            return;
        } finally {
            Pvc.LOCK.unlock();
        }
        long t3 = System.nanoTime();
        if (rep.status() != 0) {
            fail("the card answered status " + rep.status());
            return;
        }
        for (int i = 0; i < order.size(); i++) {
            c.served.put(order.get(i), index.get(i));
        }
        c.results = results;
        REQUESTS.increment();
        ASKED.add(order.size());
        BUILD_NS.add(t1 - t0);
        WAIT_NS.add(t2 - t1);
        CARD_NS.add(t3 - t2);
    }

    /** The shared connection, opened at the first request; null when the card cannot be reached. */
    private static Pvc card() {
        if (card == null) {
            String lib = NativeLib.path();
            if (lib == null) {
                fail(NativeLib.why());
                return null;
            }
            card = Pvc.open(lib, WINDOW);
        }
        return card;
    }

    private static void fail(String why) {
        ERRORS.increment();
        if (ERRORS.sum() >= MAX_ERRORS) {
            mode = Mode.OFF;
            state = "offload: switched off after " + ERRORS.sum() + " errors, the last: " + why;
        } else {
            state = "offload: " + mode.name().toLowerCase() + ", last error: " + why;
        }
    }

    public static List<String> report() {
        List<String> out = new ArrayList<>();
        long requests = REQUESTS.sum();
        long served = SERVED.sum();
        long missed = MISSED.sum();
        out.add(state);
        out.add(String.format("offload chunks %d, card requests %d, fills asked %d (%.1f a request), served %d, run by the game %d, points served %d",
            CHUNKS.sum(), requests, ASKED.sum(), requests == 0 ? 0.0 : (double) ASKED.sum() / requests, served, missed, POINTS.sum()));
        out.add(String.format("offload a request: build %.3f ms, wait for the card's turn %.3f ms, card round trip %.3f ms; errors %d",
            requests == 0 ? 0.0 : BUILD_NS.sum() / 1e6 / requests, requests == 0 ? 0.0 : WAIT_NS.sum() / 1e6 / requests,
            requests == 0 ? 0.0 : CARD_NS.sum() / 1e6 / requests, ERRORS.sum()));
        out.add(String.format("offload check: %d card floats compared with the game's own, %d different", COMPARED.sum(), MISMATCHED.sum()));
        return out;
    }
}
