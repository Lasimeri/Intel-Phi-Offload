package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

import io.github.lasimeri.phioffload.mixin.ParticleAccessor;
import io.github.lasimeri.phioffload.mixin.ParticleEngineAccessor;
import io.github.lasimeri.phioffload.mixin.ParticleGroupAccessor;
import io.github.lasimeri.phioffload.mixin.SingleQuadParticleAccessor;
import java.lang.foreign.MemorySegment;
import java.util.Map;
import java.util.Queue;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.particle.Particle;
import net.minecraft.client.particle.ParticleGroup;
import net.minecraft.client.particle.ParticleRenderType;
import net.minecraft.client.particle.SingleQuadParticle;
import net.minecraft.client.player.LocalPlayer;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.core.BlockPos;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.entity.animal.Animal;
import net.minecraft.world.entity.item.ItemEntity;
import net.minecraft.world.entity.monster.Monster;
import net.minecraft.world.entity.player.Player;
import net.minecraft.world.item.ItemStack;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.phys.AABB;
import net.minecraft.world.phys.Vec3;
import org.joml.Vector3fc;

/**
 * Stage 4 & Stage 5 Dynamic Overlay Extractor:
 *   1. Nearby non-cube blocks (flowers, tall grass, torches, fences, stairs, slabs) as textured quads
 *   2. Live world entities & mobs (ClientLevel.entitiesForRendering()) as articulated 3D boxes
 *   3. First-person held item / arm in camera space
 *   4. Live Minecraft ParticleEngine billboards (SingleQuadParticle pos, size, RGBA, sprite UV)
 * Packs everything directly into 64-byte-aligned IEEE-754 FP16 SoA arrays for Card 0 Partition 1!
 */
public final class MvexOverlayExtractor {
    private static final int MAX_QUADS = 8192;
    private static final int MAX_PARTS = 4096;

    /* Staging SoA arrays (reused every frame -> zero GC pressure!) */
    private final short[][] qx = new short[4][MAX_QUADS];
    private final short[][] qy = new short[4][MAX_QUADS];
    private final short[][] qz = new short[4][MAX_QUADS];
    private final int[] qcol = new int[MAX_QUADS];
    private final int[] qtex = new int[MAX_QUADS];
    private int nQuads;

    private final short[] ppx = new short[MAX_PARTS];
    private final short[] ppy = new short[MAX_PARTS];
    private final short[] ppz = new short[MAX_PARTS];
    private final short[] psz = new short[MAX_PARTS];
    private final int[] prgba = new int[MAX_PARTS];
    private final int[] puv = new int[MAX_PARTS];
    private final int[] pflg = new int[MAX_PARTS];
    private int nParts;

    private final BlockPos.MutableBlockPos mpos = new BlockPos.MutableBlockPos();

    public record PackedOffsets(long quadsOff, int nQuads, long partsOff, int nParts, long endOff) {}

    public PackedOffsets extractAndStage(Minecraft mc, ClientLevel level, Camera cam, MvexAtlasPacker atlas,
                                         int originBx, int originBy, int originBz,
                                         MemorySegment win, long reqBase, long writeOff) {
        nQuads = 0;
        nParts = 0;

        Vec3 camPos = cam.position();
        extractNonCubeBlocks(mc, level, atlas, originBx, originBy, originBz, camPos);
        extractEntities(mc, level, originBx, originBy, originBz, camPos);
        extractHeldItem(mc, cam, originBx, originBy, originBz);
        extractParticles(mc, atlas, originBx, originBy, originBz, camPos);

        long cur = (writeOff + 63L) & ~63L;
        long qOff = 0L;
        if (nQuads > 0) {
            qOff = cur - reqBase;
            cur = writeQuadSoa(win, cur);
        }
        long pOff = 0L;
        if (nParts > 0) {
            cur = (cur + 63L) & ~63L;
            pOff = cur - reqBase;
            cur = writePartSoa(win, cur);
        }
        cur = (cur + 63L) & ~63L;
        return new PackedOffsets(qOff, nQuads, pOff, nParts, cur);
    }

    private void addQuad(float x0, float y0, float z0, float x1, float y1, float z1,
                         float x2, float y2, float z2, float x3, float y3, float z3,
                         int abgr, int texMeta) {
        if (nQuads >= MAX_QUADS) return;
        int i = nQuads++;
        qx[0][i] = Float.floatToFloat16(x0); qy[0][i] = Float.floatToFloat16(y0); qz[0][i] = Float.floatToFloat16(z0);
        qx[1][i] = Float.floatToFloat16(x1); qy[1][i] = Float.floatToFloat16(y1); qz[1][i] = Float.floatToFloat16(z1);
        qx[2][i] = Float.floatToFloat16(x2); qy[2][i] = Float.floatToFloat16(y2); qz[2][i] = Float.floatToFloat16(z2);
        qx[3][i] = Float.floatToFloat16(x3); qy[3][i] = Float.floatToFloat16(y3); qz[3][i] = Float.floatToFloat16(z3);
        qcol[i] = abgr;
        qtex[i] = texMeta;
    }

    private void addBox(float x0, float y0, float z0, float x1, float y1, float z1, int baseAbgr, int texMeta) {
        int topCol  = shadeAbgr(baseAbgr, 1.00f);
        int sideCol = shadeAbgr(baseAbgr, 0.80f);
        int zCol    = shadeAbgr(baseAbgr, 0.70f);
        int botCol  = shadeAbgr(baseAbgr, 0.55f);
        /* +Y */ addQuad(x0, y1, z0, x1, y1, z0, x1, y1, z1, x0, y1, z1, topCol, texMeta);
        /* -Y */ addQuad(x0, y0, z1, x1, y0, z1, x1, y0, z0, x0, y0, z0, botCol, texMeta);
        /* +X */ addQuad(x1, y0, z0, x1, y1, z0, x1, y1, z1, x1, y0, z1, sideCol, texMeta);
        /* -X */ addQuad(x0, y0, z1, x0, y1, z1, x0, y1, z0, x0, y0, z0, sideCol, texMeta);
        /* +Z */ addQuad(x0, y0, z1, x1, y0, z1, x1, y1, z1, x0, y1, z1, zCol, texMeta);
        /* -Z */ addQuad(x1, y0, z0, x0, y0, z0, x0, y1, z0, x1, y1, z0, zCol, texMeta);
    }

    private void extractNonCubeBlocks(Minecraft mc, ClientLevel level, MvexAtlasPacker atlas,
                                      int obx, int oby, int obz, Vec3 camPos) {
        int cx = (int) Math.floor(camPos.x);
        int cy = (int) Math.floor(camPos.y);
        int cz = (int) Math.floor(camPos.z);
        int rad = 18;
        int yrad = 10;
        for (int dz = -rad; dz <= rad && nQuads < MAX_QUADS - 512; dz++) {
            for (int dx = -rad; dx <= rad && nQuads < MAX_QUADS - 512; dx++) {
                for (int dy = -yrad; dy <= yrad; dy++) {
                    mpos.set(cx + dx, cy + dy, cz + dz);
                    BlockState st = level.getBlockState(mpos);
                    if (st.isAir() || st.canOcclude() || !st.getFluidState().isEmpty()) continue;
                    int mat = atlas.matIdOf(st, mc);
                    if (!atlas.isNonCube(mat)) continue;
                    int tid = atlas.tileForFace(mat, 2);
                    int waveBit = atlas.isWaving(mat) ? (1 << 13) : 0;
                    int texMeta = (tid & 0xFFF) | (1 << 12) | waveBit; /* textured cutout + Lux waving.glsl bit */
                    float lx = (cx + dx) - obx;
                    float ly = (cy + dy) - oby;
                    float lz = (cz + dz) - obz;
                    /* Crossed billboard quads for flowers/grass/torches/saplings (exact vanilla cross model!) */
                    int col = (st.getLightEmission() > 0) ? 0xFFE8F4FF : 0xFF90D888;
                    addQuad(lx + 0.15f, ly, lz + 0.15f, lx + 0.85f, ly, lz + 0.85f,
                            lx + 0.85f, ly + 0.90f, lz + 0.85f, lx + 0.15f, ly + 0.90f, lz + 0.15f, col, texMeta);
                    addQuad(lx + 0.85f, ly, lz + 0.15f, lx + 0.15f, ly, lz + 0.85f,
                            lx + 0.15f, ly + 0.90f, lz + 0.85f, lx + 0.85f, ly + 0.90f, lz + 0.15f, col, texMeta);
                }
            }
        }
    }

    private void extractEntities(Minecraft mc, ClientLevel level, int obx, int oby, int obz, Vec3 camPos) {
        LocalPlayer self = mc.player;
        for (Entity e : level.entitiesForRendering()) {
            if (e == self && mc.options.getCameraType().isFirstPerson()) continue;
            if (nQuads >= MAX_QUADS - 24) break;
            double d2 = e.distanceToSqr(camPos);
            if (d2 > 80.0 * 80.0) continue;

            AABB bb = e.getBoundingBox();
            float x0 = (float) (bb.minX - obx);
            float y0 = (float) (bb.minY - oby);
            float z0 = (float) (bb.minZ - obz);
            float x1 = (float) (bb.maxX - obx);
            float y1 = (float) (bb.maxY - oby);
            float z1 = (float) (bb.maxZ - obz);
            float h = y1 - y0;

            int bodyCol;
            int headCol;
            if (e instanceof Monster) {
                bodyCol = 0xFF487A3C; headCol = 0xFF5CA04E; /* hostile mob green/slate */
            } else if (e instanceof Animal) {
                bodyCol = 0xFFD8D0C8; headCol = 0xFFC0A890; /* passive animal warm coat */
            } else if (e instanceof Player) {
                bodyCol = 0xFFC87830; headCol = 0xFF98B4D8; /* player tunic + skin */
            } else if (e instanceof ItemEntity) {
                bodyCol = 0xFF40E0F0; headCol = 0xFF40E0F0; /* glowing item cube */
            } else {
                bodyCol = 0xFFB0A090; headCol = 0xFFD0C0B0;
            }

            if (e instanceof LivingEntity && h > 0.65f) {
                /* Articulated 2-part torso + head mesh for crisp mob silhouettes! */
                float splitY = y0 + h * 0.68f;
                float cx = 0.5f * (x0 + x1), cz = 0.5f * (z0 + z1);
                float hw = 0.38f * (x1 - x0), hd = 0.38f * (z1 - z0);
                addBox(x0 + (x1 - x0) * 0.12f, y0, z0 + (z1 - z0) * 0.12f,
                       x1 - (x1 - x0) * 0.12f, splitY, z1 - (z1 - z0) * 0.12f, bodyCol, 0);
                addBox(cx - hw, splitY, cz - hd, cx + hw, y1, cz + hd, headCol, 0);
            } else {
                addBox(x0, y0, z0, x1, y1, z1, bodyCol, 0);
            }
        }
    }

    private void extractHeldItem(Minecraft mc, Camera cam, int obx, int oby, int obz) {
        LocalPlayer player = mc.player;
        if (player == null || !mc.options.getCameraType().isFirstPerson()) return;
        ItemStack held = player.getMainHandItem();
        Vec3 cp = cam.position();
        Vector3fc fwd = cam.forwardVector();
        Vector3fc left = cam.leftVector();
        Vector3fc up = cam.upVector();

        /* Place compact first-person arm / held block in lower-right foreground */
        float rx = -left.x(), ry = -left.y(), rz = -left.z();
        float cx = (float) (cp.x - obx) + fwd.x() * 0.55f + rx * 0.30f - up.x() * 0.28f;
        float cy = (float) (cp.y - oby) + fwd.y() * 0.55f + ry * 0.30f - up.y() * 0.28f;
        float cz = (float) (cp.z - obz) + fwd.z() * 0.55f + rz * 0.30f - up.z() * 0.28f;
        float r = held.isEmpty() ? 0.07f : 0.11f;
        int col = held.isEmpty() ? 0xFF9AB8DE : 0xFFE8D8B0;
        addBox(cx - r, cy - r, cz - r, cx + r, cy + r, cz + r, col, 0);
    }

    private void extractParticles(Minecraft mc, MvexAtlasPacker atlas, int obx, int oby, int obz, Vec3 camPos) {
        if (mc.particleEngine == null) return;
        Map<ParticleRenderType, ParticleGroup<?>> groups =
            ((ParticleEngineAccessor) (Object) mc.particleEngine).phioffload$getParticles();
        if (groups == null || groups.isEmpty()) return;

        for (ParticleGroup<?> group : groups.values()) {
            if (group == null) continue;
            Queue<?> q = ((ParticleGroupAccessor) (Object) group).phioffload$getQueue();
            if (q == null || q.isEmpty()) continue;
            for (Object obj : q) {
                if (nParts >= MAX_PARTS) return;
                if (!(obj instanceof Particle p) || !p.isAlive()) continue;
                ParticleAccessor pa = (ParticleAccessor) (Object) p;
                double px = pa.phioffload$getX();
                double py = pa.phioffload$getY();
                double pz = pa.phioffload$getZ();
                double dx = px - camPos.x, dy = py - camPos.y, dz = pz - camPos.z;
                if (dx * dx + dy * dy + dz * dz > 64.0 * 64.0) continue;

                float size = 0.15f;
                int cr = 255, cg = 255, cb = 255, ca = 230;
                int uvPack = 0;
                int flg = 0;
                if (p instanceof SingleQuadParticle sqp) {
                    SingleQuadParticleAccessor sq = (SingleQuadParticleAccessor) (Object) sqp;
                    size = Math.max(0.05f, Math.min(2.5f, sq.phioffload$getQuadSize()));
                    cr = clamp255((int) (sq.phioffload$getRCol() * 255.0f));
                    cg = clamp255((int) (sq.phioffload$getGCol() * 255.0f));
                    cb = clamp255((int) (sq.phioffload$getBCol() * 255.0f));
                    ca = clamp255((int) (sq.phioffload$getAlpha() * 255.0f));
                    TextureAtlasSprite sp = sq.phioffload$getSprite();
                    if (sp != null) {
                        uvPack = atlas.packParticleSprite(sp);
                        String nm = sp.contents() != null ? sp.contents().name().getPath() : "";
                        if (nm.contains("flame") || nm.contains("lava") || nm.contains("glow") || nm.contains("spark")
                            || nm.contains("flash") || nm.contains("crit") || nm.contains("soul")) {
                            flg = 1; /* additive HDR emissive! */
                        }
                    }
                }
                int idx = nParts++;
                ppx[idx] = Float.floatToFloat16((float) (px - obx));
                ppy[idx] = Float.floatToFloat16((float) (py - oby));
                ppz[idx] = Float.floatToFloat16((float) (pz - obz));
                psz[idx] = Float.floatToFloat16(size);
                prgba[idx] = (ca << 24) | (cb << 16) | (cg << 8) | cr;
                puv[idx] = uvPack;
                pflg[idx] = flg;
            }
        }
    }

    private long writeQuadSoa(MemorySegment win, long base) {
        int np32 = (nQuads + 31) & ~31;
        int np16 = (nQuads + 15) & ~15;
        int chF16 = np32 * 2;
        int chU32 = np16 * 4;
        win.asSlice(base, 64L).fill((byte) 0);
        win.set(JAVA_INT, base + 0, nQuads);
        win.set(JAVA_INT, base + 4, np32);
        win.set(JAVA_INT, base + 8, np16);
        win.set(JAVA_INT, base + 12, chF16);
        win.set(JAVA_INT, base + 16, chU32);
        long cur = base + 64L;
        for (int c = 0; c < 4; c++) {
            MemorySegment.copy(qx[c], 0, win, JAVA_SHORT, cur, nQuads); cur += chF16;
            MemorySegment.copy(qy[c], 0, win, JAVA_SHORT, cur, nQuads); cur += chF16;
            MemorySegment.copy(qz[c], 0, win, JAVA_SHORT, cur, nQuads); cur += chF16;
        }
        MemorySegment.copy(qcol, 0, win, JAVA_INT, cur, nQuads); cur += chU32;
        MemorySegment.copy(qtex, 0, win, JAVA_INT, cur, nQuads); cur += chU32;
        return cur;
    }

    private long writePartSoa(MemorySegment win, long base) {
        int np32 = (nParts + 31) & ~31;
        int np16 = (nParts + 15) & ~15;
        int chF16 = np32 * 2;
        int chU32 = np16 * 4;
        win.asSlice(base, 64L).fill((byte) 0);
        win.set(JAVA_INT, base + 0, nParts);
        win.set(JAVA_INT, base + 4, np32);
        win.set(JAVA_INT, base + 8, np16);
        win.set(JAVA_INT, base + 12, chF16);
        win.set(JAVA_INT, base + 16, chU32);
        long cur = base + 64L;
        MemorySegment.copy(ppx, 0, win, JAVA_SHORT, cur, nParts); cur += chF16;
        MemorySegment.copy(ppy, 0, win, JAVA_SHORT, cur, nParts); cur += chF16;
        MemorySegment.copy(ppz, 0, win, JAVA_SHORT, cur, nParts); cur += chF16;
        MemorySegment.copy(psz, 0, win, JAVA_SHORT, cur, nParts); cur += chF16;
        MemorySegment.copy(prgba, 0, win, JAVA_INT, cur, nParts); cur += chU32;
        MemorySegment.copy(puv, 0, win, JAVA_INT, cur, nParts); cur += chU32;
        MemorySegment.copy(pflg, 0, win, JAVA_INT, cur, nParts); cur += chU32;
        return cur;
    }

    private static int clamp255(int v) { return Math.max(0, Math.min(255, v)); }

    private static int shadeAbgr(int abgr, float s) {
        int r = clamp255((int) ((abgr & 0xFF) * s));
        int g = clamp255((int) (((abgr >>> 8) & 0xFF) * s));
        int b = clamp255((int) (((abgr >>> 16) & 0xFF) * s));
        return (abgr & 0xFF000000) | (b << 16) | (g << 8) | r;
    }
}
