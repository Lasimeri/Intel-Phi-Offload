package io.github.lasimeri.phioffload.limits;

/**
 * The view distance the server may be asked for. The game stops at 32 in two places (the clamp in
 * ChunkMap.setServerViewDistance and the reach of DistanceManager's player tracker); the mixins put
 * this value there instead. A third structure is sized for the game's own reach: the chunk task
 * queue has one lane per chunk level (46), and the player tracker files tasks under the chunk's
 * distance from the nearest player, so a longer reach needs that distance folded into the last
 * lane, which is what the game itself does at its other call site (ChunkMap.getChunkQueueLevel).
 * 124 is the ceiling: the tracker stores a chunk's distance in a byte and uses the reach plus two.
 */
public final class Limits {
    public static final int VANILLA = 32;
    public static final int CEILING = 124;
    /** For the build's own control run only: leaves the queue lanes unfolded, to reproduce the crash. */
    private static final boolean LANES_UNFOLDED = Boolean.getBoolean("phioffload.audit.noQueueClamp");
    private static volatile int maxViewDistance = VANILLA;

    private Limits() {}

    /** Sets the limit; a value outside [32, 124] is pulled inside. Returns what was set. */
    public static int setMaxViewDistance(int wanted) {
        maxViewDistance = Math.max(VANILLA, Math.min(CEILING, wanted));
        return maxViewDistance;
    }

    public static int maxViewDistance() {
        return maxViewDistance;
    }

    /** The queue lane for a task filed under level; the level itself while the game's own limit holds. */
    public static int lane(int level, int lanes) {
        if (maxViewDistance <= VANILLA || LANES_UNFOLDED) {
            return level;
        }
        return Math.min(level, lanes - 1);
    }
}
