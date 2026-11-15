package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.trace.Trace;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * Times a density program run over a whole volume, in both of its forms (into a given buffer, and
 * into a buffer of its own). One form may call the other; the trace counts the outermost only.
 */
@Mixin(DensitySampler.Bound.class)
public abstract class DensitySamplerTrace {
    private static final String INTO = "sampleVolume(Lnet/minecraft/world/level/levelgen/densityfunction/DensityBuffer;"
        + "Lnet/minecraft/world/level/levelgen/densityfunction/DensityVolume;)V";
    private static final String OWN = "sampleVolume(Lnet/minecraft/world/level/levelgen/densityfunction/DensityVolume;)"
        + "Lnet/minecraft/world/level/levelgen/densityfunction/ScopedDensityBuffer;";

    @Inject(method = INTO, at = @At("HEAD"))
    private void phioffload$intoHead(DensityBuffer buffer, DensityVolume volume, CallbackInfo ci) {
        Trace.enter(Trace.SAMPLE_VOLUME);
    }

    @Inject(method = INTO, at = @At("RETURN"))
    private void phioffload$intoReturn(DensityBuffer buffer, DensityVolume volume, CallbackInfo ci) {
        phioffload$done(volume);
    }

    @Inject(method = OWN, at = @At("HEAD"))
    private void phioffload$ownHead(DensityVolume volume, CallbackInfoReturnable<ScopedDensityBuffer> cir) {
        Trace.enter(Trace.SAMPLE_VOLUME);
    }

    @Inject(method = OWN, at = @At("RETURN"))
    private void phioffload$ownReturn(DensityVolume volume, CallbackInfoReturnable<ScopedDensityBuffer> cir) {
        phioffload$done(volume);
    }

    private static void phioffload$done(DensityVolume volume) {
        Trace.volume(Trace.SAMPLE_VOLUME, Trace.exit(Trace.SAMPLE_VOLUME), new Trace.Shape(volume.sizeX(), volume.sizeY(),
            volume.sizeZ(), volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), 0.0, 0.0));
    }
}
