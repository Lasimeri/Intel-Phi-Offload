package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.limits.Limits;
import net.minecraft.server.level.DistanceManager;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.Constant;
import org.spongepowered.asm.mixin.injection.ModifyConstant;

/**
 * The player ticket tracker is built with a reach of 32 chunks: beyond it no chunk gets a loading
 * ticket, whatever the view distance says. The reach becomes the configured view distance limit.
 */
@Mixin(DistanceManager.class)
public abstract class DistanceManagerDistance {
    @ModifyConstant(method = "<init>", constant = @Constant(intValue = 32))
    private int phioffload$trackerReach(int vanilla) {
        return Limits.maxViewDistance();
    }
}
