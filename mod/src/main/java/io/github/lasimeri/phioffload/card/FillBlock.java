package io.github.lasimeri.phioffload.card;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.Mth;

/**
 * One caller's part of a request to the card's Perlin volume-fill operator (src/card/mcperlin.h):
 * a payload of noise and axis tables, and the fill records that point into it, kept apart so the
 * card link can put many callers' parts into one request by adding a base to each record.
 *
 * A fill is the double precision part of PerlinNoise.addToVolume done here, with the game's own
 * floor and smoothstep and the caller's wrap, as per-axis tables; the card does the rest. A fill
 * larger than PIECE floats is shattered: its records cover z rows, or column ranges of one row,
 * each with a table of its own range, and each writing into its own stretch of the fill's output.
 * The card deals record i to thread i mod 120, so pieces of bounded size, largest first, are what
 * lets one fill use many threads and one request load all of them evenly.
 */
public final class FillBlock {
    public static final int MAGIC = 0x434D4850;
    public static final int VERSION = 1;
    public static final int LINE = 64;
    /** Ints of a record: noise, sx, sy, sz, padded sy, amplitude bits, x table, y table, z table, first output float. */
    public static final int REC = 10;
    public static final int MAX_BYTES = 6 << 20;
    private static final int PIECE = Integer.getInteger("phioffload.pieceFloats", 2048);

    private byte[] bytes = new byte[1 << 17];
    private ByteBuffer buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    private int at;
    private int[] rec = new int[REC * 256];
    private int[] spare = new int[REC * 256];
    private long[] key = new long[256];
    private int records;
    private int outFloats;

    public void reset() {
        at = 0;
        records = 0;
        outFloats = 0;
    }

    private static int up(int v) {
        return (v + LINE - 1) & -LINE;
    }

    public static int paddedY(int sizeY) {
        return (sizeY + 15) & ~15;
    }

    private void room(int end) {
        if (end > bytes.length) {
            bytes = Arrays.copyOf(bytes, Math.max(end, 2 * bytes.length));
            buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        }
    }

    /** A noise's permutation as the card reads it; the offset to name in fill(), or -1 when the payload is full. */
    public int noise(byte[] perms) {
        if (at + 1024 > MAX_BYTES) {
            return -1;
        }
        room(at + 1024);
        int off = at;
        for (int i = 0; i < 256; i++) {
            buf.putInt(off + 4 * i, perms[i] & 255);
        }
        at = off + 1024;
        return off;
    }

    /**
     * One fill; the index of its first output float within this block's output, or -1 when the payload is full.
     * Its output is one column (x, z) after another, each padded to a multiple of 16 floats:
     * out[index + (z * sizeX + x) * paddedY(sizeY) + y]. fudgeYScale is NaN for PerlinNoise; for
     * SmearedPerlinNoise it is that noise's own, and the y fraction the card multiplies the gradients with is the
     * smeared one (the game's computeFudgeY), while the y blend stays the plain one.
     */
    public int fill(int noiseOff, byte[] perms, double offsetX, double offsetY, double offsetZ, int sizeX, int sizeY, int sizeZ,
        int minX, int minY, int minZ, int stepX, int stepY, int stepZ, double scaleXz, double scaleY, float amplitude,
        double fudgeYScale, DoubleUnaryOperator wrap) {
        int syp = paddedY(sizeY);
        int mark = at;
        int kept = records;
        int xt = at;
        int zt = up(xt + 16 * sizeX);
        int yt = up(zt + 12 * sizeZ);
        int end = up(yt + 12 * syp);
        if (end > MAX_BYTES) {
            return undo(mark, kept);
        }
        room(end);
        for (int i = 0; i < sizeX; i++) {
            double v = wrap.applyAsDouble((double) (minX + i * stepX) * scaleXz) + offsetX;
            int k = Mth.floor(v);
            float f = (float) (v - (double) k);
            buf.putInt(xt + 4 * i, perms[k & 255] & 255);
            buf.putInt(xt + 4 * (sizeX + i), perms[(k + 1) & 255] & 255);
            buf.putFloat(xt + 4 * (2 * sizeX + i), f);
            buf.putFloat(xt + 4 * (3 * sizeX + i), Mth.smoothstep(f));
        }
        for (int i = 0; i < sizeZ; i++) {
            double v = wrap.applyAsDouble((double) (minZ + i * stepZ) * scaleXz) + offsetZ;
            int k = Mth.floor(v);
            float f = (float) (v - (double) k);
            buf.putInt(zt + 4 * i, k);
            buf.putFloat(zt + 4 * (sizeZ + i), f);
            buf.putFloat(zt + 4 * (2 * sizeZ + i), Mth.smoothstep(f));
        }
        for (int i = 0; i < syp; i++) {
            int k = 0;
            float f = 0.0f;
            float s = 0.0f;
            if (i < sizeY) {
                double in = (double) (minY + i * stepY) * scaleY;
                double v = wrap.applyAsDouble(in) + offsetY;
                k = Mth.floor(v);
                double fraction = v - (double) k;
                s = Mth.smoothstep((float) fraction);
                if (Double.isNaN(fudgeYScale)) {
                    f = (float) fraction;
                } else {
                    double t = in >= 0.0 && in < fraction ? in : fraction;
                    double fudge = (double) Mth.floor(t / fudgeYScale + (double) 1.0E-7f) * fudgeYScale;
                    f = (float) (fraction - fudge);
                }
            }
            buf.putInt(yt + 4 * i, k);
            buf.putFloat(yt + 4 * (syp + i), f);
            buf.putFloat(yt + 4 * (2 * syp + i), s);
        }
        at = end;
        int amp = Float.floatToRawIntBits(amplitude);
        int base = outFloats;
        int row = sizeX * syp;
        int total = row * sizeZ;
        if (total <= PIECE) {
            record(noiseOff, sizeX, sizeY, sizeZ, syp, amp, xt, yt, zt, base);
        } else if (row <= PIECE) {
            int pieces = (sizeZ + PIECE / row - 1) / (PIECE / row);
            int rows = (sizeZ + pieces - 1) / pieces;
            for (int z0 = 0; z0 < sizeZ; z0 += rows) {
                int sz = Math.min(rows, sizeZ - z0);
                int part = table(zt, sizeZ, z0, sz, 3);
                if (part < 0) {
                    return undo(mark, kept);
                }
                record(noiseOff, sizeX, sizeY, sz, syp, amp, xt, yt, part, base + z0 * row);
            }
        } else {
            int most = Math.max(1, PIECE / syp);
            int pieces = (sizeX + most - 1) / most;
            int cols = (sizeX + pieces - 1) / pieces;
            int[] parts = new int[pieces];
            for (int j = 0, x0 = 0; x0 < sizeX; j++, x0 += cols) {
                parts[j] = table(xt, sizeX, x0, Math.min(cols, sizeX - x0), 4);
                if (parts[j] < 0) {
                    return undo(mark, kept);
                }
            }
            for (int z = 0; z < sizeZ; z++) {
                int part = table(zt, sizeZ, z, 1, 3);
                if (part < 0) {
                    return undo(mark, kept);
                }
                for (int j = 0, x0 = 0; x0 < sizeX; j++, x0 += cols) {
                    record(noiseOff, Math.min(cols, sizeX - x0), sizeY, 1, syp, amp, parts[j], yt, part, base + (z * sizeX + x0) * syp);
                }
            }
        }
        outFloats += total;
        return base;
    }

    /** A fill that did not fit leaves nothing behind: no table, no record. */
    private int undo(int mark, int kept) {
        at = mark;
        records = kept;
        return -1;
    }

    /** A table of `arrays` arrays of `size` ints, cut to [from, from + count): a table of its own; its offset, or -1 when full. */
    private int table(int whole, int size, int from, int count, int arrays) {
        int part = at;
        int end = up(part + 4 * arrays * count);
        if (end > MAX_BYTES) {
            return -1;
        }
        room(end);
        for (int a = 0; a < arrays; a++) {
            System.arraycopy(bytes, whole + 4 * (a * size + from), bytes, part + 4 * a * count, 4 * count);
        }
        at = end;
        return part;
    }

    private void record(int noiseOff, int sx, int sy, int sz, int syp, int amp, int xt, int yt, int zt, int out) {
        if (REC * (records + 1) > rec.length) {
            rec = Arrays.copyOf(rec, 2 * rec.length);
        }
        int r = REC * records++;
        rec[r] = noiseOff;
        rec[r + 1] = sx;
        rec[r + 2] = sy;
        rec[r + 3] = sz;
        rec[r + 4] = syp;
        rec[r + 5] = amp;
        rec[r + 6] = xt;
        rec[r + 7] = yt;
        rec[r + 8] = zt;
        rec[r + 9] = out;
    }

    /** Orders the records, the largest piece first. */
    public void finish() {
        if (key.length < records) {
            key = new long[2 * records];
        }
        if (spare.length < rec.length) {
            spare = new int[rec.length];
        }
        for (int i = 0; i < records; i++) {
            int floats = rec[REC * i + 1] * rec[REC * i + 3] * rec[REC * i + 4];
            key[i] = ((long) (Integer.MAX_VALUE - floats) << 32) | i;
        }
        Arrays.sort(key, 0, records);
        for (int j = 0; j < records; j++) {
            System.arraycopy(rec, REC * (int) key[j], spare, REC * j, REC);
        }
        int[] sorted = spare;
        spare = rec;
        rec = sorted;
    }

    public byte[] bytes() {
        return bytes;
    }

    /** The payload's used bytes, a multiple of 64. */
    public int byteCount() {
        return at;
    }

    public int[] records() {
        return rec;
    }

    public int recordCount() {
        return records;
    }

    public int outFloats() {
        return outFloats;
    }
}
