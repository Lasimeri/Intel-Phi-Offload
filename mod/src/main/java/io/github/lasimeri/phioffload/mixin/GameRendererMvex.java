package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.gfx.MvexRenderer;
import net.minecraft.client.renderer.GameRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Client-only hook on GameRenderer.renderLevel(): when /phi gfx on (or config gfx=on) is active,
 * routes 3D world rendering to Xeon Phi 7120A Partition 1 (phi-vpu-worker-gfx, 118+1 pure 512-bit
 * MVEX threads on cores 30..59) and skips GPU 3D world passes while leaving HUD/UI intact.
 */
@Mixin(GameRenderer.class)
public final class GameRendererMvex {
    @Inject(method = "renderLevel", at = @At("HEAD"), cancellable = true)
    private void phioffload$renderLevelMvex(CallbackInfo ci) {
        if (MvexRenderer.renderLevel((GameRenderer) (Object) this)) {
            ci.cancel();
        }
    }
}
