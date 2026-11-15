package io.github.lasimeri.phioffload.card;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.Mth;

/**
 * Builds the request block of the card's Perlin volume-fill operator (src/card/mcperlin.h): the
 * double precision part of PerlinNoise.addToVolume, done here with the game's own floor and
 * smoothstep and the caller's wrap, laid out as per-axis tables; the card does the rest.
 */
public final class PerlinRequest {
    public static final int MAGIC = 0x434D4850;
    public static final int VERSION = 1;
    private static final int LINE = 64;

    private final ByteBuffer block;
    private final int maxFills;
    private int fills;
    private int at;
    private int outFloats;

    public PerlinRequest(ByteBuffer block, int maxFills) {
        this.block = block.order(ByteOrder.LITTLE_ENDIAN);
        this.maxFills = maxFills;
        this.at = LINE + maxFills * LINE;
    }

    private static int up(int v) {
        return (v + LINE - 1) & -LINE;
    }

    public static int paddedY(int sizeY) {
        return (sizeY + 15) & ~15;
    }

    /** A noise's permutation as the card reads it; the offset to name in fill(), or -1 when the block is full. */
    public int noise(byte[] perms) {
        if (at + 1024 > block.capacity()) {
            return -1;
        }
        int off = at;
        for (int i = 0; i < 256; i++) {
            block.putInt(off + 4 * i, perms[i] & 255);
        }
        at = off + 1024;
        return off;
    }

    /**
     * One fill; its first output float's index, or -1 when the block or the fill table is full. fudgeYScale is
     * NaN for PerlinNoise; for SmearedPerlinNoise it is that noise's own, and the y fraction the card multiplies
     * the gradients with is the smeared one (the game's computeFudgeY), while the y blend stays the plain one.
     */
    public int fill(int noiseOff, byte[] perms, double offsetX, double offsetY, double offsetZ, int sizeX, int sizeY, int sizeZ,
        int minX, int minY, int minZ, int stepX, int stepY, int stepZ, double scaleXz, double scaleY, float amplitude,
        double fudgeYScale, DoubleUnaryOperator wrap) {
        int syp = paddedY(sizeY);
        int xt = at;
        int zt = up(xt + 16 * sizeX);
        int yt = up(zt + 12 * sizeZ);
        int end = yt + 12 * syp;
        if (fills == maxFills || end > block.capacity()) {
            return -1;
        }
        for (int i = 0; i < sizeX; i++) {
            double v = wrap.applyAsDouble((double) (minX + i * stepX) * scaleXz) + offsetX;
            int k = Mth.floor(v);
            float f = (float) (v - (double) k);
            block.putInt(xt + 4 * i, perms[k & 255] & 255);
            block.putInt(xt + 4 * (sizeX + i), perms[(k + 1) & 255] & 255);
            block.putFloat(xt + 4 * (2 * sizeX + i), f);
            block.putFloat(xt + 4 * (3 * sizeX + i), Mth.smoothstep(f));
        }
        for (int i = 0; i < sizeZ; i++) {
            double v = wrap.applyAsDouble((double) (minZ + i * stepZ) * scaleXz) + offsetZ;
            int k = Mth.floor(v);
            float f = (float) (v - (double) k);
            block.putInt(zt + 4 * i, k);
            block.putFloat(zt + 4 * (sizeZ + i), f);
            block.putFloat(zt + 4 * (2 * sizeZ + i), Mth.smoothstep(f));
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
            block.putInt(yt + 4 * i, k);
            block.putFloat(yt + 4 * (syp + i), f);
            block.putFloat(yt + 4 * (2 * syp + i), s);
        }
        int rec = LINE + fills * LINE;
        block.putInt(rec, noiseOff);
        block.putInt(rec + 4, sizeX);
        block.putInt(rec + 8, sizeY);
        block.putInt(rec + 12, sizeZ);
        block.putInt(rec + 16, syp);
        block.putInt(rec + 20, Float.floatToRawIntBits(amplitude));
        block.putInt(rec + 24, xt);
        block.putInt(rec + 28, yt);
        block.putInt(rec + 32, zt);
        block.putInt(rec + 36, outFloats);
        int index = outFloats;
        outFloats += sizeX * sizeZ * syp;
        fills++;
        at = end;
        return index;
    }

    /** Writes the head; the block's used bytes. */
    public int finish() {
        block.putInt(0, MAGIC);
        block.putInt(4, VERSION);
        block.putInt(8, fills);
        block.putInt(12, outFloats);
        block.putInt(16, LINE);
        block.putInt(20, at);
        return at;
    }

    public int fills() {
        return fills;
    }

    public int outFloats() {
        return outFloats;
    }
}
