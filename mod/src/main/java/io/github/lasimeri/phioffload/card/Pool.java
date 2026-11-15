package io.github.lasimeri.phioffload.card;

import java.util.concurrent.ConcurrentLinkedDeque;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Reuse of the two large things a request needs, its block and its output array, across threads:
 * a chunk's output is about a megabyte and hundreds of chunks a second ask for one. Output arrays
 * come in sizes that are powers of two, so one that was a chunk's serves the next chunk.
 */
public final class Pool {
    private static final int SMALLEST = 12;
    private static final int CLASSES = 12;
    private static final long CAP_FLOATS = Long.getLong("phioffload.poolFloats", 32L << 20);
    private static final int CAP_BLOCKS = 64;
    @SuppressWarnings({"unchecked", "rawtypes"})
    private static final ConcurrentLinkedDeque<float[]>[] FLOATS = new ConcurrentLinkedDeque[CLASSES];
    private static final ConcurrentLinkedDeque<FillBlock> BLOCKS = new ConcurrentLinkedDeque<>();
    private static final AtomicLong HELD = new AtomicLong();
    private static final AtomicLong BLOCK_COUNT = new AtomicLong();

    static {
        for (int i = 0; i < CLASSES; i++) {
            FLOATS[i] = new ConcurrentLinkedDeque<>();
        }
    }

    private Pool() {}

    private static int classOf(int floats) {
        return Math.max(0, 32 - Integer.numberOfLeadingZeros(Math.max(1, floats) - 1) - SMALLEST);
    }

    /** An array of at least `floats` floats; its contents are whatever its last user left. */
    public static float[] floats(int floats) {
        int c = classOf(floats);
        if (c >= CLASSES) {
            return new float[floats];
        }
        float[] a = FLOATS[c].pollFirst();
        if (a == null) {
            return new float[1 << (c + SMALLEST)];
        }
        HELD.addAndGet(-a.length);
        return a;
    }

    public static void give(float[] a) {
        if (a == null || Integer.bitCount(a.length) != 1 || a.length < 1 << SMALLEST) {
            return;
        }
        int c = classOf(a.length);
        if (c >= CLASSES || HELD.get() + a.length > CAP_FLOATS) {
            return;
        }
        HELD.addAndGet(a.length);
        FLOATS[c].addFirst(a);
    }

    public static FillBlock block() {
        FillBlock b = BLOCKS.pollFirst();
        if (b == null) {
            return new FillBlock();
        }
        BLOCK_COUNT.decrementAndGet();
        b.reset();
        return b;
    }

    public static void give(FillBlock b) {
        if (b != null && BLOCK_COUNT.get() < CAP_BLOCKS) {
            BLOCK_COUNT.incrementAndGet();
            BLOCKS.addFirst(b);
        }
    }
}
