package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.offload.Offload;
import io.github.lasimeri.phioffload.trace.Trace;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Every volume fill of SmearedPerlinNoise: offered to the offload first (the card runs the Perlin
 * kernel on a y table that carries this noise's smear), otherwise timed and recorded.
 */
@SuppressWarnings("deprecation") // the game marks this noise deprecated and still calls it 43 times a chunk
@Mixin(SmearedPerlinNoise.class)
public abstract class SmearedPerlinNoiseTrace extends GradientNoise {
    @Shadow
    @Final
    private double fudgeYScale;

    protected SmearedPerlinNoiseTrace(RandomSource random) {
        super(random);
    }

    @Inject(method = "addToVolume", at = @At("HEAD"), cancellable = true)
    private void phioffload$volumeHead(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        if (Offload.serve((Noise) this, this.perms, this.offsetX, this.offsetY, this.offsetZ, v -> wrap(v), this.fudgeYScale, buffer, volume, scaleXz,
            scaleY, amplitude)) {
            ci.cancel();
            return;
        }
        Trace.enter(Trace.SMEARED);
    }

    @Inject(method = "addToVolume", at = @At("RETURN"))
    private void phioffload$volumeReturn(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        Trace.volume(Trace.SMEARED, Trace.exit(Trace.SMEARED), new Trace.Shape(volume.sizeX(), volume.sizeY(), volume.sizeZ(),
            volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), scaleXz, scaleY));
    }
}
