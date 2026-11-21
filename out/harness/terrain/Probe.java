import io.github.lasimeri.phioffload.dp.aquifer.AquiferTables;
import io.github.lasimeri.phioffload.dp.blocks.BulkSections;
import io.github.lasimeri.phioffload.dp.terrain.TerrainStage;
import net.minecraft.core.Holder;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;

/** Debug aid, not a gate: per preset, the four class states of the stage, the sea level and type, and the sizes of the params block, scratch and output. */
public final class Probe {
    public static void main(String[] a) throws Throwable {
        Boot.lookup();
        TerrainGate.init();
        Holder<Biome> plains = Boot.lookup().lookupOrThrow(Registries.BIOME).getOrThrow(Biomes.PLAINS);
        String[] names = { "overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands" };
        ResourceKey<?>[] keys = { NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES, NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER,
            NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS };
        for (int k = 0; k < names.length; k++) {
            @SuppressWarnings("unchecked")
            TerrainGate.Rig rig = new TerrainGate.Rig((ResourceKey<NoiseGeneratorSettings>) keys[k], 20261115L, plains);
            TerrainStage st = new TerrainStage(rig.settings, rig.state, TerrainGate.factory, null, BulkSections.Mode.PUBLIC);
            try (NoiseChunk nc = Boot.noiseChunk(rig.settings, rig.state, 3, -7)) {
                int h = nc.volume().sizeY();
                int aq = AquiferTables.build(rig.settings, rig.state, nc).block().limit();
                int total = 64 + aq + BulkSections.PARAMS_BYTES;
                Boot.out(String.format("%-17s height %d minY %d aquifers %s sea level %d default fluid %s; classes [0 %s, 1 %s, 2 %s, 3 %s]; params block %d bytes (aquifer part %d), scratch %d, output %d",
                    names[k], h, nc.volume().minBlockY(), rig.settings.aquifers().isPresent(), rig.settings.seaLevel(), rig.settings.defaultFluid(),
                    st.classTable().states[0], st.classTable().states[1], st.classTable().states[2], st.classTable().states[3],
                    total, aq, 256 * h + 40960, BulkSections.outBytes(h / 16)));
            }
        }
        System.exit(0);
    }
}
