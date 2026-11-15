import io.github.lasimeri.phioffload.offload.Offload;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * The offload engine end to end without the game: real PerlinNoise and SmearedPerlinNoise objects, the mod's Offload
 * driven the way its mixins drive it (a chunk begins, fills are offered, the chunk ends), the live
 * card behind it. The first chunk of a generator can only teach the fill list; from the second on
 * every fill must be served, and every buffer must equal what the game's own code leaves in it.
 */
@SuppressWarnings("deprecation")
public final class OffloadGate {
    public static void main(String[] args) throws Exception {
        Field permsF = GradientNoise.class.getDeclaredField("perms");
        permsF.setAccessible(true);
        Field[] offF = new Field[3];
        String[] names = {"offsetX", "offsetY", "offsetZ"};
        for (int i = 0; i < 3; i++) {
            offF[i] = GradientNoise.class.getDeclaredField(names[i]);
            offF[i].setAccessible(true);
        }
        Field fudgeF = SmearedPerlinNoise.class.getDeclaredField("fudgeYScale");
        fudgeF.setAccessible(true);
        Method wrapM = GradientNoise.class.getDeclaredMethod("wrap", double.class);
        wrapM.setAccessible(true);
        DoubleUnaryOperator wrap = d -> {
            try {
                return (double) wrapM.invoke(null, d);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException(e);
            }
        };
        PerlinNoise[] noise = new PerlinNoise[5];
        for (int i = 0; i < noise.length; i++) {
            noise[i] = i % 5 < 3 ? new PerlinNoise(RandomSource.create(977L * i + 20261114L))
                : new SmearedPerlinNoise(RandomSource.create(977L * i + 20261114L), i % 2 == 0 ? 8.0 : 1.5);
        }
        // fills of one chunk, relative to its origin: noise, sizeX, sizeY, sizeZ, relX, minY, relZ, stepX, stepY, stepZ
        int[][] shape = {{5, 49, 5, 0, -64, 0, 4, 8, 4}, {16, 384, 16, 0, -64, 0, 1, 1, 1}, {5, 13, 5, 0, 0, 0, 4, 8, 4}, {3, 17, 3, -4, -64, -4, 8, 4, 8}};
        double[] scales = {0.00397706, 0.00390625, 0.000994265, 0.0106055, 0.5, 0.0208333, 0.125, 0.0636329, 1.0 / 3.0, 0.0312500};
        boolean pass = true;
        for (Offload.Mode mode : new Offload.Mode[] {Offload.Mode.ON, Offload.Mode.CHECK}) {
            Offload.configure(mode);
            Object generator = new Object();
            for (int chunk = 0; chunk < 6; chunk++) {
                int ox = 16 * (chunk * 7 - 20);
                int oz = 16 * (11 - chunk * 5);
                long served = 0;
                long fills = 0;
                long wrong = 0;
                Offload.beginChunk(generator, ox, oz);
                for (int f = 0; f < 48; f++) {
                    PerlinNoise n = noise[f % noise.length];
                    int[] s = shape[f % 7 == 0 ? 1 : f % shape.length == 1 ? 0 : f % shape.length];
                    double sXz = scales[f % scales.length];
                    double sY = scales[(f * 3 + 1) % scales.length];
                    float amp = 0.25f + 0.125f * (f % 9) - (f % 4 == 3 ? 1.5f : 0.0f);
                    DensityVolume vol = new DensityVolume(s[0], s[1], s[2], ox + s[3], s[4], oz + s[5], s[6], s[7], s[8]);
                    DensityBuffer got = DensityBuffer.createUnpooled(vol.size());
                    DensityBuffer want = DensityBuffer.createUnpooled(vol.size());
                    got.fill(0.25f);
                    want.fill(0.25f);
                    boolean byCard = Offload.serve(n, (byte[]) permsF.get(n), offF[0].getDouble(n), offF[1].getDouble(n), offF[2].getDouble(n),
                        wrap, n instanceof SmearedPerlinNoise ? fudgeF.getDouble(n) : Double.NaN, got, vol, sXz, sY, amp);
                    if (!byCard) {
                        n.addToVolume(got, vol, sXz, sY, amp);
                    }
                    n.addToVolume(want, vol, sXz, sY, amp);
                    for (int i = 0; i < vol.size(); i++) {
                        wrong += Float.floatToRawIntBits(got.get(i)) != Float.floatToRawIntBits(want.get(i)) ? 1 : 0;
                    }
                    served += byCard ? 1 : 0;
                    fills++;
                }
                Offload.endChunk();
                long wantServed = chunk == 0 ? 0 : fills;
                System.out.printf("%-5s chunk %d at %5d,%5d: fills %d, served by the card %d (want %d), floats differing from the game %d%n",
                    mode, chunk, ox, oz, fills, served, wantServed, wrong);
                pass &= served == wantServed && wrong == 0;
            }
        }
        for (String line : Offload.report()) {
            System.out.println(line);
        }
        System.out.println(pass ? "PASS" : "FAIL");
        System.exit(pass ? 0 : 1);
    }
}
