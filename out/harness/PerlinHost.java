import java.io.DataOutputStream;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;

/**
 * The game's own PerlinNoise.addToVolume on this host, no game launched: what one point costs on
 * one thread (the baseline an operator on the card has to beat), and one volume written out with
 * the noise's state as the reference for a card kernel's gate.
 *   PerlinHost [REFERENCE_FILE]
 */
public final class PerlinHost {
    private static double time(PerlinNoise noise, DensityVolume vol, double sXZ, double sY, int reps) {
        DensityBuffer buf = DensityBuffer.createUnpooled(vol.size());
        long best = Long.MAX_VALUE;
        for (int r = 0; r < reps; r++) {
            long t0 = System.nanoTime();
            noise.addToVolume(buf, vol, sXZ, sY, 1.0f);
            best = Math.min(best, System.nanoTime() - t0);
        }
        return (double) best;
    }

    public static void main(String[] args) throws Exception {
        PerlinNoise noise = new PerlinNoise(RandomSource.create(20261114L));
        int[][] shapes = {
            {5, 49, 5, 4, 8, 4},        // one chunk's cell corners
            {16, 384, 16, 1, 1, 1},     // one chunk, every block
            {65, 49, 65, 4, 8, 4},      // 16 x 16 chunks of cell corners
            {128, 384, 128, 1, 1, 1},   // 8 x 8 chunks, every block
        };
        double[][] scales = {{0.125, 0.125}, {1.0 / 64.0, 1.0 / 64.0}, {1.37, 0.71}};
        // warm the compiler on the largest shape first
        time(noise, new DensityVolume(128, 384, 128, 0, -64, 0, 1, 1, 1), 0.125, 0.125, 3);
        for (int[] s : shapes) {
            DensityVolume vol = new DensityVolume(s[0], s[1], s[2], 160, -64, -320, s[3], s[4], s[5]);
            for (double[] sc : scales) {
                int reps = Math.max(5, (int) (40_000_000L / vol.size()));
                double ns = time(noise, vol, sc[0], sc[1], Math.min(reps, 2000));
                System.out.printf("shape %3d x %3d x %3d step %d,%d,%d  scale %.5f %.5f  points %8d  best %10.3f us  %7.3f ns a point%n",
                    s[0], s[1], s[2], s[3], s[4], s[5], sc[0], sc[1], vol.size(), ns / 1e3, ns / vol.size());
            }
        }
        if (args.length > 0) {
            Field perms = GradientNoise.class.getDeclaredField("perms");
            perms.setAccessible(true);
            byte[] p = (byte[]) perms.get(noise);
            double[] off = new double[3];
            String[] names = {"offsetX", "offsetY", "offsetZ"};
            for (int i = 0; i < 3; i++) {
                Field f = GradientNoise.class.getDeclaredField(names[i]);
                f.setAccessible(true);
                off[i] = f.getDouble(noise);
            }
            int[] v = {16, 384, 16, 160, -64, -320, 1, 1, 1};
            double sXZ = 1.37 / 16.0;
            double sY = 0.71 / 16.0;
            float amp = 0.75f;
            DensityVolume vol = new DensityVolume(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
            DensityBuffer buf = DensityBuffer.createUnpooled(vol.size());
            noise.addToVolume(buf, vol, sXZ, sY, amp);
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(args[0]))) {
                out.writeBytes("PHIPERL1");
                out.writeInt(p.length);
                out.write(p);
                for (double d : off) out.writeDouble(d);
                for (int i : v) out.writeInt(i);
                out.writeDouble(sXZ);
                out.writeDouble(sY);
                out.writeFloat(amp);
                out.writeInt(vol.size());
                for (int i = 0; i < vol.size(); i++) out.writeFloat(buf.get(i));
            }
            System.out.printf("reference: perms %d bytes, offsets %.17g %.17g %.17g, %d floats -> %s%n", p.length, off[0], off[1], off[2], vol.size(), args[0]);
        }
    }
}
