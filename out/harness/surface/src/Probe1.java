import java.util.TreeMap;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
public class Probe1 {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        SurfaceHarness h = new SurfaceHarness(20261115L, NoiseGeneratorSettings.OVERWORLD);
        try (SurfaceHarness.Fresh f = h.fill(40, -7)) {
            int[] b = h.snapshot(f.chunk);
            TreeMap<String,Integer> m = new TreeMap<>();
            for (int id : b) m.merge(Block.BLOCK_STATE_REGISTRY.byId(id).toString(), 1, Integer::sum);
            Boot.out("before: " + m);
            Boot.out("hm0 " + h.heightmap(f.chunk)[0] + " highestFilled " + f.chunk.getHighestFilledSectionIndex());
            h.surface(f);
            b = h.snapshot(f.chunk);
            m.clear();
            for (int id : b) m.merge(Block.BLOCK_STATE_REGISTRY.byId(id).toString(), 1, Integer::sum);
            Boot.out("after: " + m);
        }
        System.exit(0);
    }
}
