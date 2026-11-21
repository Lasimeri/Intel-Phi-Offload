import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

/**
 * Writer of the replay case file (format in docs/fronts/replay.md and out/harness/replay/replay.h). One file a kernel family:
 *   head, 64 bytes: u32 magic "RPLY", u32 version, u32 family, u32 ncases, u64 total bytes, u32 head_len, u32 case_head_len, 32 bytes zero
 *   per case: a 192 byte case head (lengths first, so a reader can skip), then every part padded to 64 bytes, in this order:
 *     volume (64 B struct dp_vol, or none), params, input 0 .. nin-1, expected output 0 .. nout-1.
 * Everything little-endian. A case is built with Case, the file is closed with close() (which patches the head).
 */
public final class ReplayFile implements AutoCloseable {
    public static final int MAGIC = 0x594C5052;
    public static final int VERSION = 1;
    public static final int HEAD = 64;
    public static final int CHEAD = 192;
    public static final int MAXIN = 12;
    public static final int MAXOUT = 4;
    public static final long LIMIT = 64L << 20;
    /** compare kinds of an output */
    public static final int CMP_WORDS = 0, CMP_FLOAT = 1, CMP_BYTES = 2, CMP_SPECIAL = 3;
    /** case flags */
    public static final int F_ALIAS = 1;
    /** the output lanes between the valid count and the allocation must have been written by the kernel (the padding rule of mcdensity.h) */
    public static final int F_PADCHK = 2;

    /** One case. */
    public static final class Case {
        public int kernel;
        public int mode;
        public int flags;
        public int status;
        public final int[] arg = new int[8];
        public byte[] vol = new byte[0];
        public byte[] params = new byte[0];
        public final List<byte[]> in = new ArrayList<>();
        public final List<byte[]> out = new ArrayList<>();
        public final List<int[]> outSpec = new ArrayList<>(); // {valid bytes, bytes to allocate, compare kind}

        public Case(int kernel) {
            this.kernel = kernel;
        }

        public Case mode(int m) { mode = m; return this; }
        public Case flags(int f) { flags = f; return this; }
        public Case status(int s) { status = s; return this; }
        public Case arg(int i, int v) { arg[i] = v; return this; }
        public Case params(byte[] p) { params = p; return this; }

        /** struct dp_vol of mcdensity.h from the nine ints sx, sy, sz, x0, y0, z0, stepx, stepy, stepz. */
        public Case vol(int[] v) {
            vol = volBytes(v);
            return this;
        }

        public Case inBytes(byte[] b) {
            if (in.size() >= MAXIN) throw new IllegalStateException("too many inputs");
            in.add(b);
            return this;
        }

        /** floats stored as given (the caller pads to the register length); */
        public Case inFloats(float[] f) {
            ByteBuffer b = ByteBuffer.allocate(4 * f.length).order(ByteOrder.LITTLE_ENDIAN);
            for (float x : f) b.putFloat(x);
            return inBytes(b.array());
        }

        public Case inInts(int[] f) {
            ByteBuffer b = ByteBuffer.allocate(4 * f.length).order(ByteOrder.LITTLE_ENDIAN);
            for (int x : f) b.putInt(x);
            return inBytes(b.array());
        }

        public Case inDoubles(double[] f) {
            ByteBuffer b = ByteBuffer.allocate(8 * f.length).order(ByteOrder.LITTLE_ENDIAN);
            for (double x : f) b.putDouble(x);
            return inBytes(b.array());
        }

        /** the game's answer: n valid floats (compared), the kernel's buffer is allocated allocLanes long. */
        public Case outFloats(float[] valid, int allocLanes, int cmp) {
            if (out.size() >= MAXOUT) throw new IllegalStateException("too many outputs");
            ByteBuffer b = ByteBuffer.allocate(4 * valid.length).order(ByteOrder.LITTLE_ENDIAN);
            for (float x : valid) b.putFloat(x);
            out.add(b.array());
            outSpec.add(new int[] {4 * valid.length, 4 * allocLanes, cmp});
            return this;
        }

        public Case outInts(int[] valid, int allocInts, int cmp) {
            if (out.size() >= MAXOUT) throw new IllegalStateException("too many outputs");
            ByteBuffer b = ByteBuffer.allocate(4 * valid.length).order(ByteOrder.LITTLE_ENDIAN);
            for (int x : valid) b.putInt(x);
            out.add(b.array());
            outSpec.add(new int[] {4 * valid.length, 4 * allocInts, cmp});
            return this;
        }

        public Case outBytes(byte[] valid, int allocBytes, int cmp) {
            if (out.size() >= MAXOUT) throw new IllegalStateException("too many outputs");
            out.add(valid);
            outSpec.add(new int[] {valid.length, allocBytes, cmp});
            return this;
        }
    }

    public static byte[] volBytes(int[] v) {
        if (v.length != 9) throw new IllegalArgumentException("nine ints");
        ByteBuffer b = ByteBuffer.allocate(64).order(ByteOrder.LITTLE_ENDIAN);
        for (int x : v) b.putInt(x);
        int n = (int) ((long) v[0] * v[1] * v[2]);
        b.putInt(n);
        b.putInt((n + 15) & ~15);
        return b.array();
    }

    static int pad64(int n) {
        return (n + 63) & ~63;
    }

    private final RandomAccessFile f;
    private final int family;
    private int ncases;
    private long total = HEAD;

    public ReplayFile(String path, int family) throws IOException {
        f = new RandomAccessFile(path, "rw");
        f.setLength(0);
        this.family = family;
        f.write(new byte[HEAD]);
    }

    public long bytes() {
        return total;
    }

    public int cases() {
        return ncases;
    }

    public void add(Case c) throws IOException {
        int size = CHEAD + pad64(c.vol.length) + pad64(c.params.length);
        for (byte[] b : c.in) size += pad64(b.length);
        for (byte[] b : c.out) size += pad64(b.length);
        if (total + size > LIMIT) throw new IllegalStateException("case file would pass 64 MB");
        ByteBuffer b = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(size).putInt(c.kernel).putInt(c.mode).putInt(c.flags);
        b.putInt(c.in.size()).putInt(c.out.size()).putInt(c.vol.length).putInt(c.params.length);
        for (int a : c.arg) b.putInt(a);
        for (int i = 0; i < MAXIN; i++) b.putInt(i < c.in.size() ? c.in.get(i).length : 0);
        for (int i = 0; i < MAXOUT; i++) b.putInt(i < c.out.size() ? c.outSpec.get(i)[0] : 0);
        for (int i = 0; i < MAXOUT; i++) b.putInt(i < c.out.size() ? c.outSpec.get(i)[1] : 0);
        for (int i = 0; i < MAXOUT; i++) b.putInt(i < c.out.size() ? c.outSpec.get(i)[2] : 0);
        b.putInt(c.status);
        b.position(CHEAD);
        put(b, c.vol);
        put(b, c.params);
        for (byte[] x : c.in) put(b, x);
        for (byte[] x : c.out) put(b, x);
        if (b.position() != size) throw new IllegalStateException("case size");
        f.write(b.array());
        total += size;
        ncases++;
    }

    private static void put(ByteBuffer b, byte[] x) {
        b.put(x);
        b.position(b.position() + pad64(x.length) - x.length);
    }

    @Override
    public void close() throws IOException {
        ByteBuffer h = ByteBuffer.allocate(HEAD).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(MAGIC).putInt(VERSION).putInt(family).putInt(ncases).putLong(total).putInt(HEAD).putInt(CHEAD);
        f.seek(0);
        f.write(h.array());
        f.close();
    }
}
