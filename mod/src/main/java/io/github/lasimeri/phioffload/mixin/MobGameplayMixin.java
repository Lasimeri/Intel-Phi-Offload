package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.gameplay.PhiGameplayOffload;
import net.minecraft.world.entity.Mob;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** Consumes Card 0's 16-lane MVEX sim_mob despawn & target matrix verdicts inside Mob.checkDespawn(). */
@Mixin(Mob.class)
public abstract class MobGameplayMixin {
    @Inject(method = "checkDespawn", at = @At("HEAD"), cancellable = true)
    private void phioffload$mobCheckDespawn(CallbackInfo ci) {
        PhiGameplayOffload.onMobCheckDespawn((Mob) (Object) this, ci);
    }
}
