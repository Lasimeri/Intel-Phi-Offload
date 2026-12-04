package io.github.lasimeri.phioffload.mixin;

import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import io.github.lasimeri.phioffload.gfx.PhiFrameGen;
import net.minecraft.client.Minecraft;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.Redirect;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Hooks Minecraft 26.3 RenderPearl at two split cadence points inside Minecraft.renderFrame(boolean):
 *   1. Immediately before GameRenderer.render() (right after RenderSystem.executePendingTasks()):
 *      polls the already-completed Card 0 Partition 1 optical flow, presents the generated mid-frame
 *      F_{N-2.5}, re-acquires the swapchain, and launches the next Card 0 optical flow so Xeon Phi
 *      computes 100% in parallel with the GPU's GameRenderer.render() pass.
 *   2. At GpuSurface.blitFromTexture(): captures full-res F_N + async PBO readback and presents
 *      the strictly monotonic full-res real frame F_{N-2.0}.
 */
@Mixin(Minecraft.class)
public abstract class MinecraftFrameGen {

    @Shadow
    private GpuSurface windowSurface;

    @Inject(
        method = "renderFrame(Z)V",
        at = @At(
            value = "INVOKE",
            target = "Lnet/minecraft/client/renderer/GameRenderer;render()V"
        )
    )
    private void phioffload$beforeGameRender(boolean renderLevel, CallbackInfo ci) {
        PhiFrameGen.beforeGameRender((Minecraft) (Object) this, this.windowSurface);
    }

    @Redirect(
        method = "renderFrame(Z)V",
        at = @At(
            value = "INVOKE",
            target = "Lcom/mojang/renderpearl/api/device/GpuSurface;blitFromTexture(Lcom/mojang/renderpearl/api/commands/CommandEncoder;Lcom/mojang/renderpearl/api/textures/GpuTextureView;)V"
        )
    )
    private void phioffload$onSwapchainBlit(GpuSurface surface, CommandEncoder encoder, GpuTextureView srcView) {
        PhiFrameGen.onSwapchainBlit((Minecraft) (Object) this, surface, encoder, srcView);
    }
}
