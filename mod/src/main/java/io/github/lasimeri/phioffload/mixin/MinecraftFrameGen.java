package io.github.lasimeri.phioffload.mixin;

import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import io.github.lasimeri.phioffload.gfx.PhiFrameGen;
import net.minecraft.client.Minecraft;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Redirect;

/**
 * Hooks Minecraft 26.3 RenderPearl swapchain presentation to insert Card 0 Partition 1
 * Adaptive 2x MVEX Optical-Flow generated mid-frames cleanly ahead of each full-res real frame.
 * Zero-overhead passthrough whenever /phi fg is off, /phi gfx is on, or a menu is open.
 */
@Mixin(Minecraft.class)
public abstract class MinecraftFrameGen {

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
