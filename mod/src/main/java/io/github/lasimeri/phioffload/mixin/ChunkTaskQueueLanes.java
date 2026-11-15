package io.github.lasimeri.phioffload.mixin;

import io.github.lasimeri.phioffload.limits.Limits;
import net.minecraft.server.level.ChunkTaskPriorityQueue;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyVariable;

/**
 * The chunk task queue indexes a list of PRIORITY_LEVEL_COUNT lanes with the level a task is filed
 * under. With a view distance limit above the game's 32 the player tracker files tasks under
 * distances past the last lane; those go into the last lane (Limits.lane), in submit and for both
 * the old and the new level of a resort, so a task is always looked for where it was put.
 */
@Mixin(ChunkTaskPriorityQueue.class)
public abstract class ChunkTaskQueueLanes {
    @ModifyVariable(method = "submit", at = @At("HEAD"), argsOnly = true)
    private int phioffload$submitLane(int level) {
        return Limits.lane(level, ChunkTaskPriorityQueue.PRIORITY_LEVEL_COUNT);
    }

    @ModifyVariable(method = "resortChunkTasks", at = @At("HEAD"), argsOnly = true, ordinal = 0)
    private int phioffload$resortFromLane(int level) {
        return Limits.lane(level, ChunkTaskPriorityQueue.PRIORITY_LEVEL_COUNT);
    }

    @ModifyVariable(method = "resortChunkTasks", at = @At("HEAD"), argsOnly = true, ordinal = 1)
    private int phioffload$resortToLane(int level) {
        return Limits.lane(level, ChunkTaskPriorityQueue.PRIORITY_LEVEL_COUNT);
    }
}
