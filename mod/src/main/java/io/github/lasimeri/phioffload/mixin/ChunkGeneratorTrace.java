package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.dp.card.DensityCard;
import io.github.lasimeri.phioffload.offload.Offload;
import io.github.lasimeri.phioffload.trace.Trace;
import java.util.OptionalInt;
import java.util.Set;
import java.util.concurrent.CompletableFuture;
import java.util.function.Predicate;
import net.minecraft.core.Holder;
import net.minecraft.server.level.WorldGenRegion;
import net.minecraft.world.level.LevelHeightAccessor;
import net.minecraft.world.level.NoiseColumn;
import net.minecraft.world.level.StructureManager;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.BiomeManager;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.blending.Blender;
import org.apache.commons.lang3.mutable.MutableObject;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * The generator's terrain task. buildTerrain only queues it, so that is where the card is asked for
 * the chunk's noise, ahead of the thread that will run the task; the task itself (the noise chunk,
 * the fill, the surface, the carvers, all on one thread) is the offload's terrain stage. The three
 * parts are timed as before.
 */
@Mixin(NoiseBasedChunkGenerator.class)
public abstract class ChunkGeneratorTrace {
    @Inject(method = "buildTerrain", at = @At("HEAD"))
    private void phioffload$buildTerrainQueued(ChunkAccess chunk, Blender blender, RandomState randomState, StructureManager structureManager,
        BiomeManager biomeManager, WorldGenRegion region, Set<Holder<Biome>> possibleBiomes, CallbackInfoReturnable<CompletableFuture<ChunkAccess>> cir) {
        // The density from the card first: a chunk whose density is asked from it asks the terrain stage's short recipe (no density lattices), any other the full terrain lattices.
        boolean card = DensityCard.aheadFor(this, randomState, chunk, structureManager);
        Offload.prefetch(card ? Offload.TERRAIN_DP : Offload.TERRAIN, this, chunk.getPos().getMinBlockX(), chunk.getPos().getMinBlockZ());
    }

    @Inject(method = "lambda$buildTerrain$0", at = @At("HEAD"))
    private void phioffload$terrainHead(ChunkAccess chunk, StructureManager structureManager, Blender blender, RandomState randomState,
        NoiseSettings settings, BiomeManager biomeManager, Set<Holder<Biome>> possibleBiomes, WorldGenRegion region, CallbackInfoReturnable<ChunkAccess> cir) {
        Offload.begin(Offload.TERRAIN, this, chunk.getPos().getMinBlockX(), chunk.getPos().getMinBlockZ());
    }

    @Inject(method = "lambda$buildTerrain$0", at = @At("RETURN"))
    private void phioffload$terrainReturn(CallbackInfoReturnable<ChunkAccess> cir) {
        Offload.end(Offload.TERRAIN);
    }

    /** A height query: one column of terrain by itself, from structure placement. A stage of its own, so its fills travel as one request. */
    @Inject(method = "iterateNoiseColumn", at = @At("HEAD"))
    private void phioffload$columnHead(LevelHeightAccessor heightAccessor, RandomState randomState, int blockX, int blockZ,
        MutableObject<NoiseColumn> columnReference, Predicate<BlockState> tester, CallbackInfoReturnable<OptionalInt> cir) {
        Offload.begin(Offload.COLUMN, this, blockX, blockZ);
    }

    @Inject(method = "iterateNoiseColumn", at = @At("RETURN"))
    private void phioffload$columnReturn(CallbackInfoReturnable<OptionalInt> cir) {
        Offload.end(Offload.COLUMN);
    }

    @Inject(method = "doFill", at = @At("HEAD"))
    private void phioffload$doFillHead(CallbackInfo ci) {
        Trace.enter(Trace.FILL);
    }

    @Inject(method = "doFill", at = @At("RETURN"))
    private void phioffload$doFillReturn(CallbackInfo ci) {
        Trace.exit(Trace.FILL);
    }

    @Inject(method = "buildSurface", at = @At("HEAD"))
    private void phioffload$buildSurfaceHead(CallbackInfo ci) {
        Trace.enter(Trace.SURFACE);
    }

    @Inject(method = "buildSurface", at = @At("RETURN"))
    private void phioffload$buildSurfaceReturn(CallbackInfo ci) {
        Trace.exit(Trace.SURFACE);
    }

    @Inject(method = "generateCarvers", at = @At("HEAD"))
    private void phioffload$generateCarversHead(CallbackInfo ci) {
        Trace.enter(Trace.CARVERS);
    }

    @Inject(method = "generateCarvers", at = @At("RETURN"))
    private void phioffload$generateCarversReturn(CallbackInfo ci) {
        Trace.exit(Trace.CARVERS);
    }
}
