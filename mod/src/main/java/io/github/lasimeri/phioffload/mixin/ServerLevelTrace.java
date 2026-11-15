package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.trace.Trace;
import net.minecraft.server.level.ServerLevel;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** Times ServerLevel at its head and its returns. Generated from one template. */
@Mixin(ServerLevel.class)
public abstract class ServerLevelTrace {
    @Inject(method = "tick", at = @At("HEAD"))
    private void phioffload$tickHead(CallbackInfo ci) {
        Trace.enter(Trace.TICK);
    }

    @Inject(method = "tick", at = @At("RETURN"))
    private void phioffload$tickReturn(CallbackInfo ci) {
        Trace.exit(Trace.TICK);
    }

    @Inject(method = "tickChunk", at = @At("HEAD"))
    private void phioffload$tickChunkHead(CallbackInfo ci) {
        Trace.enter(Trace.TICK_CHUNK);
    }

    @Inject(method = "tickChunk", at = @At("RETURN"))
    private void phioffload$tickChunkReturn(CallbackInfo ci) {
        Trace.exit(Trace.TICK_CHUNK);
    }

}
