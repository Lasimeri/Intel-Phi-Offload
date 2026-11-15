package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.trace.Trace;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.NoiseStack;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** Times every volume fill of NoiseStack and records the volume it filled. Generated from one template. */
@Mixin(NoiseStack.class)
public abstract class NoiseStackTrace {
    @Inject(method = "addToVolume", at = @At("HEAD"))
    private void phioffload$volumeHead(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        Trace.enter(Trace.STACK);
    }

    @Inject(method = "addToVolume", at = @At("RETURN"))
    private void phioffload$volumeReturn(DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude, CallbackInfo ci) {
        Trace.volume(Trace.STACK, Trace.exit(Trace.STACK), new Trace.Shape(volume.sizeX(), volume.sizeY(), volume.sizeZ(),
            volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), scaleXz, scaleY));
    }
}
