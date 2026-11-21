package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.dp.card.DensityCard;
import io.github.lasimeri.phioffload.offload.Offload;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.ChunkGenerator;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.blending.Blender;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * A chunk's biome task is the offload's biomes stage. When it ends, the chunk's terrain comes next
 * but not at once (its neighbours' biomes come first), so this is where the card is asked for the
 * terrain's noise: the card computes it while the host is busy elsewhere.
 */
@Mixin(ChunkGenerator.class)
public abstract class ChunkGeneratorBiomes {
    @Inject(method = "doCreateBiomes", at = @At("HEAD"))
    private void phioffload$biomesHead(Blender blender, RandomState randomState, ChunkAccess chunk, CallbackInfo ci) {
        Offload.begin(Offload.BIOMES, this, chunk.getPos().getMinBlockX(), chunk.getPos().getMinBlockZ());
    }

    @Inject(method = "doCreateBiomes", at = @At("RETURN"))
    private void phioffload$biomesReturn(Blender blender, RandomState randomState, ChunkAccess chunk, CallbackInfo ci) {
        Offload.end(Offload.BIOMES);
        // The density from the card first: a chunk whose density is asked from it asks the terrain stage's short recipe (no density lattices), any other the full terrain lattices.
        boolean card = DensityCard.aheadFor(this, randomState, chunk, null);
        Offload.prefetch(card ? Offload.TERRAIN_DP : Offload.TERRAIN, this, chunk.getPos().getMinBlockX(), chunk.getPos().getMinBlockZ());
    }
}
