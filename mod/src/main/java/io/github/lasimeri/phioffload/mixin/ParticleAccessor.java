package io.github.lasimeri.phioffload.mixin;

import net.minecraft.client.particle.Particle;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

@Mixin(Particle.class)
public interface ParticleAccessor {
    @Accessor("x")
    double phioffload$getX();

    @Accessor("y")
    double phioffload$getY();

    @Accessor("z")
    double phioffload$getZ();
}
