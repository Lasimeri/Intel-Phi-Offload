package io.github.lasimeri.phioffload.dp.card;

import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.ref.ReferenceQueue;
import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashMap;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;

/**
 * The flattened finalDensity of one compiled sampler (one RandomState compiles one sampler for the function; see
 * docs/fronts/modglue.md), made once, kept in native memory for the request builder. A program with any host node, a program
 * the kernels' own check refuses, or one the flattener cannot make is not offloadable: {@link #reason} says why and the game
 * computes. Programs are found by the identity of the sampler, in a map that does not keep the sampler alive.
 *
 * Mod 0.6.1 adds the cell sizes of the program (docs/fronts/modglue2.md): the lattice of every interpolated domain, read from the
 * block's domain records, so that a chunk's volume is cut into pieces only on cell boundaries.
 */
final class Program {
    private static final class Key extends WeakReference<DensitySampler> {
        final int hash;

        Key(DensitySampler s, ReferenceQueue<DensitySampler> q) {
            super(s, q);
            hash = System.identityHashCode(s);
        }

        @Override
        public int hashCode() {
            return hash;
        }

        @Override
        public boolean equals(Object o) {
            if (this == o) {
                return true;
            }
            if (!(o instanceof Key k) || k.hash != hash) {
                return false;
            }
            DensitySampler a = get();
            return a != null && a == k.get();
        }
    }

    private static final HashMap<Key, Program> BY_SAMPLER = new HashMap<>();
    private static final ReferenceQueue<DensitySampler> DEAD = new ReferenceQueue<>();
    /** The domain kind of an interpolated lattice (DP_DOM_INTERP, src/card/dp/flatten.h) and the size of a domain record. */
    private static final int DOM_INTERP = Flattener.DOM_INTERP;
    private static final int DOM_BYTES = 64;
    /** A cell size beyond this is never worth a cut: the program then takes whole chunks. */
    private static final long CELL_CAP = 1 << 12;

    /** Null when offloadable, else why not. */
    final String reason;
    final MemorySegment segment;
    final long length;
    /**
     * The cell lattice of the program in blocks: every interpolated domain's cell size in x and z (cellXz) and in y (cellY), reduced by
     * the least common multiple over all such domains. 1 when the program has none (any cut is then on a boundary). 0 means the program
     * has a lattice no cut is trusted on (a size that is not positive, or a least common multiple past the cap): whole chunks only.
     */
    final int cellXz;
    final int cellY;
    private final HashMap<Long, Long> arenas = new HashMap<>();

    private Program(String reason, MemorySegment segment, long length, int cellXz, int cellY) {
        this.reason = reason;
        this.segment = segment;
        this.length = length;
        this.cellXz = cellXz;
        this.cellY = cellY;
    }

    boolean offloadable() {
        return reason == null;
    }

    /** True when a cut at this absolute block coordinate lies on a cell boundary of every interpolated domain, on this axis. */
    boolean cutOkXz(int blockPosition) {
        return cellXz > 0 && Math.floorMod(blockPosition, cellXz) == 0;
    }

    boolean cutOkY(int blockPosition) {
        return cellY > 0 && Math.floorMod(blockPosition, cellY) == 0;
    }

    /** The program of a sampler, made on first use (once, whatever the number of threads asking). */
    static Program of(DensitySampler sampler) {
        synchronized (BY_SAMPLER) {
            for (Object k = DEAD.poll(); k != null; k = DEAD.poll()) {
                BY_SAMPLER.remove(k);
            }
            Key probe = new Key(sampler, null);
            Program have = BY_SAMPLER.get(probe);
            if (have != null) {
                return have;
            }
            Program made = make(sampler);
            BY_SAMPLER.put(new Key(sampler, DEAD), made);
            return made;
        }
    }

    private static long gcd(long a, long b) {
        return b == 0 ? a : gcd(b, a % b);
    }

    /**
     * The cell sizes of a program block: for each domain record of kind DP_DOM_INTERP (a = the cell in x and z, b = the cell in y) the
     * least common multiple. Returns {cellXz, cellY}: {1, 1} with no such domain, {0, 0} when the block is malformed or a size is not
     * positive or the multiple passes the cap.
     */
    static int[] cells(byte[] block) {
        ByteBuffer b = ByteBuffer.wrap(block).order(ByteOrder.LITTLE_ENDIAN);
        if (block.length < 64) {
            return new int[] {0, 0};
        }
        long ndoms = b.getInt(12) & 0xFFFFFFFFL;
        long domsOff = b.getInt(20) & 0xFFFFFFFFL;
        if (domsOff + ndoms * DOM_BYTES > block.length) {
            return new int[] {0, 0};
        }
        long lx = 1;
        long ly = 1;
        for (int d = 0; d < ndoms; d++) {
            int at = (int) (domsOff + (long) d * DOM_BYTES);
            if (b.getInt(at + 4) != DOM_INTERP) {
                continue;
            }
            long cxz = b.getInt(at + 8);
            long cy = b.getInt(at + 12);
            if (cxz <= 0 || cy <= 0) {
                return new int[] {0, 0};
            }
            lx = lx / gcd(lx, cxz) * cxz;
            ly = ly / gcd(ly, cy) * cy;
            if (lx > CELL_CAP || ly > CELL_CAP) {
                return new int[] {0, 0};
            }
        }
        return new int[] {(int) lx, (int) ly};
    }

    private static Program make(DensitySampler sampler) {
        DpLib lib = DpLib.get();
        if (lib == null) {
            return new Program(DpLib.why(), null, 0, 0, 0);
        }
        Flattener.Result r;
        try {
            r = Flattener.flatten(sampler, true);
        } catch (RuntimeException e) {
            return new Program("the flattener refused it: " + e.getMessage(), null, 0, 0, 0);
        }
        if (r.hostCount != 0) {
            return new Program(r.hostCount + " host node(s) in the program", null, 0, 0, 0);
        }
        MemorySegment seg = Arena.ofAuto().allocate(r.block.length, 64);
        MemorySegment.copy(r.block, 0, seg, java.lang.foreign.ValueLayout.JAVA_BYTE, 0, r.block.length);
        if (!lib.programOk(seg, r.block.length)) {
            return new Program("the kernels' check refuses the program block", null, 0, 0, 0);
        }
        int[] cell = cells(r.block);
        return new Program(null, seg, r.block.length, cell[0], cell[1]);
    }

    /** The scratch bytes one slice needs for this program over a volume of these sizes (a chunk or a piece of one), or -1 when the kernels refuse it. */
    long arena(int sx, int sy, int sz) {
        long key = ((long) sx << 40) | ((long) sy << 20) | sz;
        synchronized (arenas) {
            Long have = arenas.get(key);
            if (have != null) {
                return have;
            }
        }
        DpLib lib = DpLib.get();
        long a = lib == null ? -1 : lib.arenaBytes(segment, length, sx, sy, sz, 0, 0, 0);
        long bytes = a < 0 ? -1 : (a + 63) & ~63L;
        synchronized (arenas) {
            arenas.put(key, bytes);
        }
        return bytes;
    }
}
