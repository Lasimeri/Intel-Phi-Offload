package io.github.lasimeri.phioffload.dp.card;

import it.unimi.dsi.fastutil.longs.LongSet;
import java.util.List;
import java.util.Map;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.StructureManager;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.levelgen.structure.PoolElementStructurePiece;
import net.minecraft.world.level.levelgen.structure.Structure;
import net.minecraft.world.level.levelgen.structure.StructurePiece;
import net.minecraft.world.level.levelgen.structure.StructureStart;
import net.minecraft.world.level.levelgen.structure.TerrainAdjustment;
import net.minecraft.world.level.levelgen.structure.pools.JigsawJunction;
import net.minecraft.world.level.levelgen.structure.pools.StructureTemplatePool;

/**
 * Whether a chunk has a structure beard, decided before the chunk's NoiseChunk exists, the way the game decides it. Read from the
 * bytecode of Beardifier.forStructuresInChunk(StructureManager, ChunkPos) (26.3):
 * <ol>
 * <li>starts = structureManager.startsForStructure(x, z, structure -> structure.terrainAdaptation() != NONE); the starts come from the
 *     chunk's own structure REFERENCES (ChunkAccess.getAllReferences: structure to the set of start chunks) and the starts those
 *     chunks hold. No such start: Beardifier.EMPTY.</li>
 * <li>for every start, every piece with piece.isCloseToChunk(pos, 12): a piece that is not a pool element piece, or a pool element piece
 *     whose element projection is RIGID, makes a beard box; for a pool element piece every junction with sourceX in
 *     (minX - 12, minX + 27) and sourceZ in (minZ - 12, minZ + 27) (exclusive) also makes one.</li>
 * <li>no box at all: Beardifier.EMPTY. Otherwise a Beardifier holds the pieces.</li>
 * </ol>
 * {@link #adaptingReferences} is step 1 from the references alone (no structure manager yet, at the end of the biome stage): false is
 * exact, a chunk without such a reference cannot have a beard. {@link #beard} is steps 1 to 3, called where the structure manager is at
 * hand (the terrain task being queued). A fault in either says "beard" (the chunk then takes the 0.5.2 path and the serving point
 * decides, as ever, from the real context).
 */
final class BeardPredict {
    /** Beardifier's constants: a piece counts within 12 blocks of the chunk, a junction within 12 of the chunk's block range [minX, minX + 15]. */
    private static final int REACH = 12;

    private BeardPredict() {}

    /** True when the chunk holds a reference to a start of a structure that adapts the terrain (so a beard is possible). */
    static boolean adaptingReferences(ChunkAccess chunk) {
        try {
            for (Map.Entry<Structure, LongSet> e : chunk.getAllReferences().entrySet()) {
                if (e.getKey().terrainAdaptation() != TerrainAdjustment.NONE && !e.getValue().isEmpty()) {
                    return true;
                }
            }
            return false;
        } catch (RuntimeException e) {
            return true;
        }
    }

    /** True when Beardifier.forStructuresInChunk(structureManager, pos) would not return EMPTY. */
    static boolean beard(StructureManager structureManager, ChunkPos pos) {
        try {
            List<StructureStart> starts = structureManager.startsForStructure(pos.x(), pos.z(), s -> s.terrainAdaptation() != TerrainAdjustment.NONE);
            if (starts.isEmpty()) {
                return false;
            }
            int minX = pos.getMinBlockX();
            int minZ = pos.getMinBlockZ();
            for (StructureStart start : starts) {
                for (StructurePiece piece : start.getPieces()) {
                    if (!piece.isCloseToChunk(pos, REACH)) {
                        continue;
                    }
                    if (!(piece instanceof PoolElementStructurePiece pool)) {
                        return true;
                    }
                    if (pool.getElement().getProjection() == StructureTemplatePool.Projection.RIGID) {
                        return true;
                    }
                    for (JigsawJunction j : pool.getJunctions()) {
                        int jx = j.getSourceX();
                        int jz = j.getSourceZ();
                        if (jx > minX - REACH && jz > minZ - REACH && jx < minX + 15 + REACH && jz < minZ + 15 + REACH) {
                            return true;
                        }
                    }
                }
            }
            return false;
        } catch (RuntimeException e) {
            return true;
        }
    }
}
