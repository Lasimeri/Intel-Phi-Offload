package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.gameplay.PhiGameplayOffload;
import net.minecraft.server.level.ServerLevel;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** Dispatches each ServerLevel tick's live mob, entity AABB, and fluid work to Card 0 (K_MC_GAMEPLAY = 52). */
@Mixin(ServerLevel.class)
public abstract class ServerLevelGameplayMixin {
    @Inject(method = "tick", at = @At("HEAD"))
    private void phioffload$gameplayTickHead(CallbackInfo ci) {
        PhiGameplayOffload.onServerLevelTick((ServerLevel) (Object) this);
    }
}
