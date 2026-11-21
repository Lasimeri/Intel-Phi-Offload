package io.github.lasimeri.phioffload.dp.link;

import io.github.lasimeri.phioffload.dp.noise.NoiseBlock;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.NoiseStack;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * Reads the game's own noise object (a NoiseStack of PerlinNoise and SmearedPerlinNoise layers) by reflection and hands its permutation
 * tables, offsets, fudge scales, frequencies and amplitudes to NoiseBlock, which writes the params block of the noise kernels
 * (src/card/dp/noise.h). The same reading the noise front's gate does (out/harness/noise/NoiseGate.java: block), moved here so that the
 * flattener can serialize a noise into the program instead of naming a slot.
 */
@SuppressWarnings("deprecation") // the game marks SmearedPerlinNoise deprecated and still builds every blended noise from it
public final class NoiseReader {
    private NoiseReader() {}

    private static Field field(Class<?> c, String name) throws ReflectiveOperationException {
        for (Class<?> k = c; k != null; k = k.getSuperclass()) {
            try {
                Field f = k.getDeclaredField(name);
                f.setAccessible(true);
                return f;
            } catch (NoSuchFieldException e) {
                // next superclass
            }
        }
        throw new NoSuchFieldException(name);
    }

    private static Object call(Object o, String method) throws ReflectiveOperationException {
        Method m = o.getClass().getMethod(method);
        m.setAccessible(true);
        return m.invoke(o);
    }

    /** True when the block can be written for this object (a NoiseStack whose layers are Perlin or SmearedPerlin). */
    public static boolean readable(Object noise) {
        return noise instanceof NoiseStack;
    }

    /**
     * The block of one noise with the scales of the sampler around it. xz and y are the sampler's xzScale and yScale; amp is the amplitude
     * argument of addToVolume (1.0f for NoiseFunction$Sampler and its shifted forms, 4.0f for ShiftB).
     * @throws IllegalStateException when the object is not a NoiseStack or a layer is neither Perlin nor SmearedPerlin
     */
    public static NoiseBlock block(Object noise, double xz, double y, float amp) throws ReflectiveOperationException {
        if (!(noise instanceof NoiseStack)) {
            throw new IllegalStateException("not a NoiseStack: " + (noise == null ? "null" : noise.getClass().getName()));
        }
        Object[] layers = (Object[]) field(NoiseStack.class, "layers").get(noise);
        NoiseBlock b = new NoiseBlock(xz, y, amp);
        for (Object layer : layers) {
            Noise n = (Noise) call(layer, "noise");
            double freq = (Double) call(layer, "frequency");
            float a = (Float) call(layer, "amplitude");
            byte[] perms = (byte[]) field(GradientNoise.class, "perms").get(n);
            double ox = field(GradientNoise.class, "offsetX").getDouble(n);
            double oy = field(GradientNoise.class, "offsetY").getDouble(n);
            double oz = field(GradientNoise.class, "offsetZ").getDouble(n);
            boolean smeared = n.getClass() == SmearedPerlinNoise.class;
            if (!smeared && n.getClass() != PerlinNoise.class) {
                throw new IllegalStateException("layer noise " + n.getClass());
            }
            double fudge = smeared ? field(SmearedPerlinNoise.class, "fudgeYScale").getDouble(n) : 0.0;
            b.layer(perms, ox, oy, oz, smeared, fudge, freq, a);
        }
        return b;
    }
}
