package io.github.lasimeri.phioffload.mixin;

import net.minecraft.client.particle.SingleQuadParticle;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

@Mixin(SingleQuadParticle.class)
public interface SingleQuadParticleAccessor {
    @Accessor("quadSize")
    float phioffload$getQuadSize();

    @Accessor("rCol")
    float phioffload$getRCol();

    @Accessor("gCol")
    float phioffload$getGCol();

    @Accessor("bCol")
    float phioffload$getBCol();

    @Accessor("alpha")
    float phioffload$getAlpha();

    @Accessor("sprite")
    TextureAtlasSprite phioffload$getSprite();
}
