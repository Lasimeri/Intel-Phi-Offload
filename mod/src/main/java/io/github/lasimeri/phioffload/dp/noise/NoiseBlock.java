package io.github.lasimeri.phioffload.dp.noise;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;

/**
 * The params block of the noise kernels (src/card/dp/noise.h): one NoiseStack with the sampler wrapped around it, as plain bytes.
 * Layout, little-endian, every offset a multiple of 64: head (64 B) | layers (128 B each) | permutation tables (1024 B each).
 * No game class is used here: the caller reads the game's noise (permutation, offsets, fudge scale, frequency, amplitude) and hands the
 * values in, so this class compiles and runs without the game. The one float product the kernels need (the amplitude passed to
 * addToVolume times the layer amplitude) is made here, in float arithmetic like the game's, so the card never forms a scalar float.
 */
public final class NoiseBlock {
    public static final int MAGIC = 0x53504E44;
    public static final int VERSION = 1;
    public static final int HEAD = 64;
    public static final int LAYER = 128;
    public static final int PERM = 1024;

    private record Layer(byte[] perms, double ox, double oy, double oz, boolean smeared, double fudge, double freq, float amp) {}

    private final double xzScale;
    private final double yScale;
    private final float amp;
    private final List<Layer> layers = new ArrayList<>();

    /** xzScale and yScale of NoiseFunction$Sampler; amp is the amplitude argument of addToVolume (1.0f for a Sampler, 4.0f for ShiftB). */
    public NoiseBlock(double xzScale, double yScale, float amp) {
        this.xzScale = xzScale;
        this.yScale = yScale;
        this.amp = amp;
    }

    /** One layer of the stack, in the stack's order. fudge is SmearedPerlinNoise.fudgeYScale and is ignored unless smeared. */
    public NoiseBlock layer(byte[] perms, double ox, double oy, double oz, boolean smeared, double fudge, double freq, float amplitude) {
        if (perms.length != 256) {
            throw new IllegalArgumentException("a permutation table has 256 entries");
        }
        layers.add(new Layer(perms, ox, oy, oz, smeared, smeared ? fudge : 0.0, freq, amplitude));
        return this;
    }

    public int layerCount() {
        return layers.size();
    }

    /** The block; its length is a multiple of 64. A table shared by several layers is stored once. */
    public byte[] toBytes() {
        IdentityHashMap<byte[], Integer> where = new IdentityHashMap<>();
        int at = HEAD + LAYER * layers.size();
        List<byte[]> tables = new ArrayList<>();
        for (Layer l : layers) {
            if (!where.containsKey(l.perms)) {
                where.put(l.perms, at);
                tables.add(l.perms);
                at += PERM;
            }
        }
        ByteBuffer b = ByteBuffer.allocate(at).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(0, MAGIC).putInt(4, VERSION).putInt(8, layers.size()).putInt(12, HEAD);
        b.putDouble(16, xzScale).putDouble(24, yScale).putFloat(32, amp).putInt(36, 0);
        for (int i = 0; i < layers.size(); i++) {
            Layer l = layers.get(i);
            int o = HEAD + LAYER * i;
            b.putInt(o, where.get(l.perms)).putInt(o + 4, l.smeared ? 1 : 0).putFloat(o + 8, l.amp).putInt(o + 12, Float.floatToRawIntBits(amp * l.amp));
            b.putDouble(o + 16, l.freq).putDouble(o + 24, l.ox).putDouble(o + 32, l.oy).putDouble(o + 40, l.oz);
            b.putDouble(o + 48, l.fudge).putDouble(o + 56, l.smeared ? 1.0 / l.fudge : 0.0).putDouble(o + 64, -l.fudge);
        }
        for (byte[] t : tables) {
            int o = where.get(t);
            for (int i = 0; i < 256; i++) {
                b.putInt(o + 4 * i, t[i] & 255);
            }
        }
        return b.array();
    }
}
