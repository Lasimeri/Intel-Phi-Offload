import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
public class ColProbe {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        SurfaceHarness h = new SurfaceHarness(Long.parseLong(a[0]), NoiseGeneratorSettings.OVERWORLD);
        int x = Integer.parseInt(a[1]), z = Integer.parseInt(a[2]);
        for (int y = Integer.parseInt(a[4]); y >= Integer.parseInt(a[3]); y--)
            Boot.out(y + " " + h.biomeManager.getBiome(x, y, z).unwrapKey().get().identifier());
        System.exit(0);
    }
}
