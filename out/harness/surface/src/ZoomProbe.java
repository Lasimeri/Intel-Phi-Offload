import java.lang.reflect.Field;
import java.lang.reflect.Method;
import net.minecraft.world.level.biome.BiomeManager;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
public class ZoomProbe {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        SurfaceHarness h = new SurfaceHarness(Long.parseLong(a[0]), NoiseGeneratorSettings.OVERWORLD);
        int x = Integer.parseInt(a[1]), y = Integer.parseInt(a[2]), z = Integer.parseInt(a[3]);
        Field fs = BiomeManager.class.getDeclaredField("biomeZoomSeed"); fs.setAccessible(true);
        long seed = fs.getLong(h.biomeManager);
        Method fd = BiomeManager.class.getDeclaredMethod("getFiddledDistance", long.class, int.class, int.class, int.class, double.class, double.class, double.class);
        fd.setAccessible(true);
        int i = x - 2, j = y - 2, k = z - 2, ix = i >> 2, iy = j >> 2, iz = k >> 2;
        double dx = (i & 3) / 4.0, dy = (j & 3) / 4.0, dz = (k & 3) / 4.0;
        Boot.out("seed " + seed + " ix " + ix + " iy " + iy + " iz " + iz + " fracs " + (i & 3) + " " + (j & 3) + " " + (k & 3));
        for (int n = 0; n < 8; n++) {
            boolean bx = (n & 4) == 0, by = (n & 2) == 0, bz = (n & 1) == 0;
            double d = (double) fd.invoke(null, seed, bx ? ix : ix + 1, by ? iy : iy + 1, bz ? iz : iz + 1, bx ? dx : dx - 1.0, by ? dy : dy - 1.0, bz ? dz : dz - 1.0);
            Boot.out("n " + n + " dist " + d + " bits " + Long.toHexString(Double.doubleToRawLongBits(d)) + " biome " + h.resolver.getNoiseBiome(bx ? ix : ix + 1, by ? iy : iy + 1, bz ? iz : iz + 1).unwrapKey().get().identifier());
        }
        Boot.out("manager.getBiome(x,y,z) = " + h.biomeManager.getBiome(x, y, z).unwrapKey().get().identifier() + "; getBiome(BlockPos) = " + h.biomeManager.getBiome(new net.minecraft.core.BlockPos(x, y, z)).unwrapKey().get().identifier());
        System.exit(0);
    }
}
