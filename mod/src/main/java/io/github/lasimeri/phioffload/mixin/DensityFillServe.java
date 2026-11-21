package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.dp.card.DensityCard;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Redirect;

/**
 * The serving point of the density volume: doFill's one call of finalDensity over the chunk volume
 * (DensitySampler.Bound.sampleVolume(DensityVolume), made on NoiseChunk.cachingSamplers().get(finalDensity) and
 * NoiseChunk.volume()). It is redirected to DensityCard.serve, which returns the card's floats in a buffer of the sampler's
 * context, or runs the game's own call. The other call of the same method in this class (not in doFill) is left alone.
 */
@Mixin(NoiseBasedChunkGenerator.class)
public abstract class DensityFillServe {
    @Redirect(method = "doFill", at = @At(value = "INVOKE",
        target = "Lnet/minecraft/world/level/levelgen/densityfunction/DensitySampler$Bound;sampleVolume("
            + "Lnet/minecraft/world/level/levelgen/densityfunction/DensityVolume;)Lnet/minecraft/world/level/levelgen/densityfunction/ScopedDensityBuffer;"))
    private ScopedDensityBuffer phioffload$finalDensity(DensitySampler.Bound bound, DensityVolume volume) {
        return DensityCard.serve(this, bound, volume);
    }
}
