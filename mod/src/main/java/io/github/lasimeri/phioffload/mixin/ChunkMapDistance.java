package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.limits.Limits;
import net.minecraft.server.level.ChunkMap;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.Constant;
import org.spongepowered.asm.mixin.injection.ModifyConstant;

/** The server's view distance clamp, Mth.clamp(distance, 2, 32): its upper bound becomes the configured one. */
@Mixin(ChunkMap.class)
public abstract class ChunkMapDistance {
    @ModifyConstant(method = "setServerViewDistance", constant = @Constant(intValue = 32))
    private int phioffload$viewDistanceCeiling(int vanilla) {
        return Limits.maxViewDistance();
    }
}
