import io.github.lasimeri.phioffload.card.PerlinRequest;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;

/**
 * The game's own PerlinNoise.addToVolume as the reference for the card kernel: a request block
 * (the mod's PerlinRequest) for a set of volumes, and what the game computed for each, in the
 * card's padded column layout.   PerlinRef REQUEST_FILE EXPECT_FILE
 */
public final class PerlinRef {
    public static void main(String[] args) throws Exception {
        Field permsF = GradientNoise.class.getDeclaredField("perms");
        permsF.setAccessible(true);
        Field[] offF = new Field[3];
        String[] names = {"offsetX", "offsetY", "offsetZ"};
        for (int i = 0; i < 3; i++) {
            offF[i] = GradientNoise.class.getDeclaredField(names[i]);
            offF[i].setAccessible(true);
        }
        Method wrapM = GradientNoise.class.getDeclaredMethod("wrap", double.class);
        wrapM.setAccessible(true);
        DoubleUnaryOperator wrap = d -> {
            try {
                return (double) wrapM.invoke(null, d);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException(e);
            }
        };
        // noise seed, sizeX, sizeY, sizeZ, minX, minY, minZ, stepX, stepY, stepZ; scales and amplitude beside
        int[][] vol = {
            {1, 16, 384, 16, 160, -64, -320, 1, 1, 1},
            {2, 5, 49, 5, -4096, -64, 8000, 4, 8, 4},
            {2, 5, 49, 5, 1024, -64, -2048, 4, 8, 4},
            {3, 5, 49, 5, -31984, -64, 77, 4, 8, 4},
            {1, 17, 33, 17, 30000000, 12, -29999000, 1, 2, 1},
            {3, 1, 1, 1, 0, 0, 0, 1, 1, 1},
            {2, 3, 16, 2, -7, -16, 9, 1, 1, 1},
            {3, 2, 17, 3, 100, 300, -100, 2, 1, 3},
            {1, 65, 49, 65, -512, -64, 512, 4, 8, 4},
        };
        double[][] scale = {{1.37 / 16, 0.71 / 16}, {0.00397706, 0.00397706}, {0.5, 1.0 / 3.0}, {0.000994265, 0.000497132},
            {1.37, 0.71}, {0.25, 0.25}, {0.0625, 0.0625}, {0.0104167, 0.0104167}, {0.0106055, 0.0106055}};
        float[] amp = {0.75f, 1.0f, -1.0f, 0.5f, 1.0f, 3.0f, 1.0e-3f, 1.0f, 0.3333333f};

        ByteBuffer block = ByteBuffer.allocate(16 << 20);
        PerlinRequest req = new PerlinRequest(block, vol.length);
        PerlinNoise[] noise = new PerlinNoise[4];
        int[] noiseOff = new int[4];
        ByteBuffer expect = ByteBuffer.allocate(64 << 20).order(ByteOrder.LITTLE_ENDIAN);
        long points = 0;
        for (int c = 0; c < vol.length; c++) {
            int[] v = vol[c];
            int seed = v[0];
            if (noise[seed] == null) {
                noise[seed] = new PerlinNoise(RandomSource.create(20261114L + seed));
                noiseOff[seed] = req.noise((byte[]) permsF.get(noise[seed]));
            }
            PerlinNoise n = noise[seed];
            byte[] perms = (byte[]) permsF.get(n);
            int index = req.fill(noiseOff[seed], perms, offF[0].getDouble(n), offF[1].getDouble(n), offF[2].getDouble(n),
                v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], scale[c][0], scale[c][1], amp[c], wrap);
            if (index < 0) {
                throw new IllegalStateException("block full at case " + c);
            }
            DensityVolume dv = new DensityVolume(v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
            DensityBuffer buf = DensityBuffer.createUnpooled(dv.size());
            n.addToVolume(buf, dv, scale[c][0], scale[c][1], amp[c]);
            int syp = PerlinRequest.paddedY(v[2]);
            for (int col = 0; col < v[1] * v[3]; col++) {
                for (int y = 0; y < syp; y++) {
                    expect.putFloat(4 * (index + col * syp + y), y < v[2] ? buf.get(col * v[2] + y) : Float.NaN);
                }
            }
            points += dv.size();
        }
        int bytes = req.finish();
        try (FileOutputStream out = new FileOutputStream(args[0])) {
            out.write(block.array(), 0, bytes);
        }
        try (FileOutputStream out = new FileOutputStream(args[1])) {
            out.write(expect.array(), 0, 4 * req.outFloats());
        }
        System.out.printf("PerlinRef: %d fills, %d points, request %d bytes, expect %d floats (padded columns)%n", req.fills(), points, bytes, req.outFloats());
    }
}
