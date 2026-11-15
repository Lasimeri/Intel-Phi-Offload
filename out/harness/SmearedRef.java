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
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * The game's own SmearedPerlinNoise.addToVolume (and PerlinNoise's, mixed in) as the reference for
 * the card: a request block from the mod's PerlinRequest with each noise's smear, and what the game
 * computed, in the card's padded column layout.   SmearedRef REQUEST_FILE EXPECT_FILE
 */
@SuppressWarnings("deprecation")
public final class SmearedRef {
    public static void main(String[] args) throws Exception {
        Field permsF = GradientNoise.class.getDeclaredField("perms");
        permsF.setAccessible(true);
        Field fudgeF = SmearedPerlinNoise.class.getDeclaredField("fudgeYScale");
        fudgeF.setAccessible(true);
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
        // smear given to the constructor (0 = a plain PerlinNoise), then sizeX, sizeY, sizeZ, minX, minY, minZ, stepX, stepY, stepZ
        double[] smear = {8.0, 0.05, 1.5, 12.0, 0.0, 8.0, 0.25, 160.0, 4.0, 0.0, 2.5};
        int[][] vol = {
            {5, 49, 5, 160, -64, -320, 4, 8, 4}, {5, 49, 5, -4096, -64, 8000, 4, 8, 4}, {5, 49, 5, 1024, -64, -2048, 4, 8, 4},
            {16, 384, 16, -31984, -64, 77, 1, 1, 1}, {5, 49, 5, 0, -64, 0, 4, 8, 4}, {3, 40, 3, 16, 0, 16, 4, 1, 4},
            {4, 33, 2, -7, 0, 9, 1, 1, 1}, {65, 49, 65, -512, -64, 512, 4, 8, 4}, {2, 17, 3, 30000000, 300, -29999000, 2, 1, 3},
            {17, 33, 17, 5, 12, 5, 1, 2, 1}, {5, 49, 5, 2048, -64, 2048, 4, 8, 4}};
        double[][] scale = {{0.5, 1.0 / 3.0}, {0.509063, 0.339376}, {0.125, 0.0833333}, {0.127266, 0.0848439}, {0.00397706, 0.00397706},
            {0.0312500, 0.0208333}, {0.0625, 0.0009765625}, {0.0636329, 0.0424220}, {1.37, 0.71}, {0.0104167, 0.0104167}, {0.0159082, 0.0106055}};
        float[] amp = {1.0f, 0.5f, -1.0f, 0.75f, 1.0f, 2.0f, 1.0e-3f, 0.3333333f, 1.0f, 0.25f, 3.0f};

        ByteBuffer block = ByteBuffer.allocate(16 << 20);
        PerlinRequest req = new PerlinRequest(block, vol.length);
        ByteBuffer expect = ByteBuffer.allocate(64 << 20).order(ByteOrder.LITTLE_ENDIAN);
        long points = 0;
        int smeared = 0;
        for (int c = 0; c < vol.length; c++) {
            int[] v = vol[c];
            PerlinNoise n = smear[c] == 0.0 ? new PerlinNoise(RandomSource.create(4242L + c))
                : new SmearedPerlinNoise(RandomSource.create(4242L + c), smear[c]);
            double fudge = n instanceof SmearedPerlinNoise ? fudgeF.getDouble(n) : Double.NaN;
            smeared += n instanceof SmearedPerlinNoise ? 1 : 0;
            byte[] perms = (byte[]) permsF.get(n);
            int index = req.fill(req.noise(perms), perms, offF[0].getDouble(n), offF[1].getDouble(n), offF[2].getDouble(n),
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], scale[c][0], scale[c][1], amp[c], fudge, wrap);
            if (index < 0) {
                throw new IllegalStateException("block full at case " + c);
            }
            DensityVolume dv = new DensityVolume(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
            DensityBuffer buf = DensityBuffer.createUnpooled(dv.size());
            n.addToVolume(buf, dv, scale[c][0], scale[c][1], amp[c]);
            int syp = PerlinRequest.paddedY(v[1]);
            for (int col = 0; col < v[0] * v[2]; col++) {
                for (int y = 0; y < syp; y++) {
                    expect.putFloat(4 * (index + col * syp + y), y < v[1] ? buf.get(col * v[1] + y) : Float.NaN);
                }
            }
            points += dv.size();
            System.out.printf("case %2d: %s smear given %.4g, the noise's fudgeYScale %.17g%n", c, n.getClass().getSimpleName(), smear[c], fudge);
        }
        int bytes = req.finish();
        try (FileOutputStream out = new FileOutputStream(args[0])) {
            out.write(block.array(), 0, bytes);
        }
        try (FileOutputStream out = new FileOutputStream(args[1])) {
            out.write(expect.array(), 0, 4 * req.outFloats());
        }
        System.out.printf("SmearedRef: %d fills (%d smeared), %d points, request %d bytes, expect %d floats%n", req.fills(), smeared, points, bytes, req.outFloats());
    }
}
