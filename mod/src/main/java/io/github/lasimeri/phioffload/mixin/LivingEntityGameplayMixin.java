package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.gameplay.PhiGameplayOffload;
import net.minecraft.world.entity.LivingEntity;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** Consumes Card 0's 16-way MVEX sim_entity AABB overlap proof to short-circuit empty pushEntities() tree scans. */
@Mixin(LivingEntity.class)
public abstract class LivingEntityGameplayMixin {
    @Inject(method = "pushEntities", at = @At("HEAD"), cancellable = true)
    private void phioffload$livingPushEntities(CallbackInfo ci) {
        PhiGameplayOffload.onLivingPushEntities((LivingEntity) (Object) this, ci);
    }
}
