import java.util.List;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.server.packs.PackResources;
import net.minecraft.server.packs.PackType;
import net.minecraft.server.packs.repository.PackRepository;
import net.minecraft.server.packs.repository.ServerPacksSource;
import net.minecraft.server.packs.resources.MultiPackResourceManager;
import net.minecraft.tags.BlockTags;
import net.minecraft.tags.TagLoader;
import net.minecraft.world.level.block.Blocks;

/**
 * Binds the vanilla block tags (data/minecraft/tags/block in the game's own jar) to the block registry, which Boot leaves unbound. Without it
 * every tag test of a block state is false: Heightmap.Types.OCEAN_FLOOR_WG (state.is(BlockTags.BLOCKS_MOTION_IN_HEIGHTMAP)) then never fires,
 * its heightmap stays all zero in the game and in the kernel alike, and a gate comparing the two proves nothing about it.
 * Boot.lookup() must have run first.
 */
public final class Tags {
    private Tags() {}

    @SuppressWarnings("unchecked")
    public static void bindBlockTags() {
        PackRepository repo = ServerPacksSource.createVanillaTrustedRepository();
        repo.reload();
        repo.setSelected(List.of("vanilla"));
        List<PackResources> packs = repo.openAllSelected();
        try (MultiPackResourceManager rm = new MultiPackResourceManager(PackType.SERVER_DATA, packs)) {
            for (net.minecraft.core.Registry.PendingTags<?> p : TagLoader.loadTagsForExistingRegistries(rm, net.minecraft.core.RegistryAccess.fromRegistryOfRegistries(BuiltInRegistries.REGISTRY))) {
                p.apply();
            }
        }
        if (!Blocks.STONE.defaultBlockState().is(BlockTags.BLOCKS_MOTION_IN_HEIGHTMAP)) {
            throw new IllegalStateException("block tags not bound: stone is not in blocks_motion_in_heightmap");
        }
    }
}
