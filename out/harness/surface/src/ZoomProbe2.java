import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
public class ZoomProbe2 {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        SurfaceHarness h = new SurfaceHarness(Long.parseLong(a[0]), NoiseGeneratorSettings.OVERWORLD);
        int ix = -4514, iy = 10, iz = 5781;
        for (int rep = 0; rep < 3; rep++) {
            StringBuilder sb = new StringBuilder();
            for (int n = 0; n < 8; n++) sb.append(h.resolver.getNoiseBiome(ix + ((n & 4) != 0 ? 1 : 0), iy + ((n & 2) != 0 ? 1 : 0), iz + ((n & 1) != 0 ? 1 : 0)).unwrapKey().get().identifier().getPath()).append(' ');
            Boot.out("rep " + rep + ": " + sb);
        }
        int x = -1129 * 16 + 10, z = 1445 * 16 + 7;
        for (int rep = 0; rep < 3; rep++) Boot.out("getBiome 42: " + h.biomeManager.getBiome(x, 42, z).unwrapKey().get().identifier());
        System.exit(0);
    }
}
