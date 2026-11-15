package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.offload.Offload;
import io.github.lasimeri.phioffload.trace.Trace;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Every volume fill of PerlinNoise: first offered to the offload (a fill the card computed for this
 * chunk is served and the game's code skipped), otherwise timed and its volume recorded. The class
 * extends the noise's own base so the permutation, the offsets and wrap are in reach.
 */
@Mixin(PerlinNoise.class)
public abstract class PerlinNoiseTrace extends GradientNoise {
    protected PerlinNoiseTrace(RandomSource random) {
        super(random);
    }

    @Inject(method = "addToVolume", at = @At("HEAD"), cancellable = true)
    private void phioffload$volumeHead(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        if (Offload.serve((Noise) this, this.perms, this.offsetX, this.offsetY, this.offsetZ, v -> wrap(v), Double.NaN, buffer, volume, scaleXz, scaleY,
            amplitude)) {
            ci.cancel();
            return;
        }
        Trace.enter(Trace.PERLIN);
    }

    @Inject(method = "addToVolume", at = @At("RETURN"))
    private void phioffload$volumeReturn(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        Trace.volume(Trace.PERLIN, Trace.exit(Trace.PERLIN), new Trace.Shape(volume.sizeX(), volume.sizeY(), volume.sizeZ(),
            volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), scaleXz, scaleY));
    }
}
