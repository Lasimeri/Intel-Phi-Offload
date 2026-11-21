import net.minecraft.world.level.chunk.status.ChunkStatus;
public class Probe2 {
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        for (ChunkStatus s : new ChunkStatus[]{ChunkStatus.EMPTY, ChunkStatus.STRUCTURE_STARTS, ChunkStatus.STRUCTURE_REFERENCES, ChunkStatus.BIOMES, ChunkStatus.TERRAIN, ChunkStatus.FEATURES})
            Boot.out(s + " heightmapsAfter " + s.heightmapsAfter());
        System.exit(0);
    }
}
