package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.gfx.MvexRenderer;
import net.minecraft.client.renderer.LevelRenderer;
import net.minecraft.core.BlockPos;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * Prevents ReceivingLevelScreen ("Loading terrain...") from stalling for 30 seconds waiting on
 * GPU chunk-section compilation while MvexRenderer is rendering the world on Card 0 Partition 1.
 */
@Mixin(LevelRenderer.class)
public final class LevelRendererMvex {
    @Inject(method = "isSectionCompiledAndVisible", at = @At("HEAD"), cancellable = true)
    private void phioffload$sectionReadyMvex(BlockPos pos, long time, CallbackInfoReturnable<Boolean> cir) {
        if (MvexRenderer.isEnabled() && MvexRenderer.totalFrames() > 0L) {
            cir.setReturnValue(true);
        }
    }

    @Inject(method = "hasRenderedAllSections", at = @At("HEAD"), cancellable = true)
    private void phioffload$allSectionsReadyMvex(CallbackInfoReturnable<Boolean> cir) {
        if (MvexRenderer.isEnabled() && MvexRenderer.totalFrames() > 0L) {
            cir.setReturnValue(true);
        }
    }
}
