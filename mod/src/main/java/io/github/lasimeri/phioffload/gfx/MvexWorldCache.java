package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_INT;

import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.MemorySegment;
import java.util.Arrays;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientChunkCache;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.core.SectionPos;
import net.minecraft.world.level.LightLayer;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.DataLayer;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.status.ChunkStatus;
import net.minecraft.world.level.lighting.LayerLightEventListener;
import net.minecraft.world.level.lighting.LevelLightEngine;
import net.minecraft.world.phys.Vec3;

/**
 * Stage 3: Persistent 269 MiB GDDR5 Toroidal 32x16x32 Chunk-Section Ring Synchronizer.
 * Streams ONLY newly entered or periodically refreshed 16x16x16 sections (packed u32:
 * mat:12 | blkLight:4 | skyLight:4 | biomeTint:8 | flags:4) via GFX_OP_WORLD_DELTA (op 6)
 * so steady-state camera movement transfers ~0 bytes over PCIe Gen2 while delivering
 * 128..256 block (8..16 chunk) view distance on Card 0 Partition 1!
 */
public final class MvexWorldCache {
    private static final int GFX_MAGIC = 0x31584647;
    private static final int GFX_OP_WORLD_DELTA = 6;
    private static final int RING_SX = 32;
    private static final int RING_SY = 16;
    private static final int RING_SZ = 32;
    private static final int RING_SECS = RING_SX * RING_SY * RING_SZ; /* 16,384 */
    private static final int MAX_DELTA_PER_FRAME = 96; /* ~1.5 MiB/frame burst during initial load */

    private final int[] slotCx = new int[RING_SECS];
    private final int[] slotSy = new int[RING_SECS];
    private final int[] slotCz = new int[RING_SECS];
    private final int[] slotAge = new int[RING_SECS];
    private final boolean[] slotValid = new boolean[RING_SECS];
    private final int[] secBuf = new int[4096];

    private int lastDimHash = Integer.MIN_VALUE;
    private int frameCounter = 0;
    private int ringRadiusChunks = 10; /* default 10 chunks = 160 blocks radius (320 diameter); adjustable 6..15 */
    private int lastUploadedCount = 0;
    private int activeRingSections = 0;

    public MvexWorldCache() {
        Arrays.fill(slotValid, false);
    }

    public void setRadiusChunks(int chunks) {
        this.ringRadiusChunks = Math.max(6, Math.min(15, chunks));
    }

    public int getRadiusChunks() {
        return ringRadiusChunks;
    }

    public int lastUploadedCount() {
        return lastUploadedCount;
    }

    public int activeRingSections() {
        return activeRingSections;
    }

    public void reset() {
        Arrays.fill(slotValid, false);
        lastDimHash = Integer.MIN_VALUE;
        activeRingSections = 0;
    }

    private static int ringSlot(int cx, int sy, int cz) {
        return ((cz & 31) << 9) | ((cx & 31) << 4) | (sy & 15);
    }

    /** Scans loaded sections within ringRadiusChunks and uploads only missing/dirty sections via GFX_OP_WORLD_DELTA. */
    public void syncDirtySections(Pvc gfxCard, ClientLevel level, Minecraft mc, Vec3 camPos, MvexAtlasPacker atlas) {
        frameCounter++;
        int dimId = dimensionId(level);
        int dimHash = level.dimension().identifier().hashCode();
        boolean clearAll = (dimHash != lastDimHash);
        if (clearAll) {
            Arrays.fill(slotValid, false);
            lastDimHash = dimHash;
        }

        int camCx = ((int) Math.floor(camPos.x)) >> 4;
        int camSy = ((int) Math.floor(camPos.y)) >> 4;
        int camCz = ((int) Math.floor(camPos.z)) >> 4;
        int minSecY = level.getMinY() >> 4;
        int maxSecY = (level.getMaxY() - 1) >> 4;
        int syLo = Math.max(minSecY, camSy - 6);
        int syHi = Math.min(maxSecY, syLo + 13);
        int rad = ringRadiusChunks;

        ClientChunkCache chunks = level.getChunkSource();
        LevelLightEngine light = level.getLightEngine();
        LayerLightEventListener skyLayer = light.getLayerListener(LightLayer.SKY);
        LayerLightEventListener blkLayer = light.getLayerListener(LightLayer.BLOCK);

        /* Stage delta request in dedicated Partition 1 [512..640) MiB staging area */
        MemorySegment win = gfxCard.window();
        long reqOff = Pvc.GFX_DATA_BASE + (48L << 20); /* [560..640) MiB clear of atlas staging */
        long entsBase = reqOff + 192L + 64L;           /* gfx_head (192) + gfx_world_delta_hdr (64) */
        long maxPayloadBase = entsBase + (long) MAX_DELTA_PER_FRAME * 64L;
        long payCur = (maxPayloadBase + 63L) & ~63L;

        int nEmit = 0;
        /* Spiral outward from player chunk so closest terrain always streams first! */
        outer:
        for (int r = 0; r <= rad; r++) {
            for (int dz = -r; dz <= r; dz++) {
                for (int dx = -r; dx <= r; dx++) {
                    if (Math.max(Math.abs(dx), Math.abs(dz)) != r) continue;
                    int cx = camCx + dx;
                    int cz = camCz + dz;
                    LevelChunk chunk = chunks.getChunk(cx, cz, ChunkStatus.FULL, false);
                    if (chunk == null) continue;
                    LevelChunkSection[] sections = chunk.getSections();

                    for (int sy = syLo; sy <= syHi; sy++) {
                        int secIdx = sy - minSecY;
                        if (secIdx < 0 || secIdx >= sections.length) continue;
                        int slot = ringSlot(cx, sy, cz);

                        /* Refresh nearby chunks periodically (~180 frames) to pick up block edits; immediate load on miss */
                        boolean match = slotValid[slot] && slotCx[slot] == cx && slotSy[slot] == sy && slotCz[slot] == cz;
                        int refreshPeriod = (r <= 2) ? 45 : ((r <= 5) ? 180 : 600);
                        if (match && (frameCounter - slotAge[slot]) < refreshPeriod) {
                            continue;
                        }

                        LevelChunkSection sec = sections[secIdx];
                        boolean isAir = (sec == null || sec.hasOnlyAir());
                        long entOff = entsBase + (long) nEmit * 64L;
                        win.asSlice(entOff, 64L).fill((byte) 0);
                        win.set(JAVA_INT, entOff + 0, cx);
                        win.set(JAVA_INT, entOff + 4, sy);
                        win.set(JAVA_INT, entOff + 8, cz);

                        if (isAir) {
                            win.set(JAVA_INT, entOff + 12, 1); /* is_air = 1 */
                            win.set(JAVA_INT, entOff + 16, 0);
                        } else {
                            SectionPos spos = SectionPos.of(cx, sy, cz);
                            DataLayer skyDl = skyLayer.getDataLayerData(spos);
                            DataLayer blkDl = blkLayer.getDataLayerData(spos);
                            byte[] skyRaw = (skyDl != null && !skyDl.isEmpty()) ? skyDl.getData() : null;
                            byte[] blkRaw = (blkDl != null && !blkDl.isEmpty()) ? blkDl.getData() : null;
                            int defaultSky = (dimId == 0) ? 15 : 0;

                            for (int lz = 0; lz < 16; lz++) {
                                for (int lx = 0; lx < 16; lx++) {
                                    int col = (lz << 8) | (lx << 4);
                                    for (int ly = 0; ly < 16; ly++) {
                                        BlockState st = sec.getBlockState(lx, ly, lz);
                                        int mat = atlas.matIdOf(st, mc);
                                        if (mat == 0) {
                                            secBuf[col | ly] = 0;
                                        } else {
                                            int lidx = (ly << 8) | (lz << 4) | lx;
                                            int sl = skyRaw != null ? nibble(skyRaw, lidx) : defaultSky;
                                            int bl = blkRaw != null ? nibble(blkRaw, lidx) : 0;
                                            if (st.getLightEmission() > bl) bl = st.getLightEmission();
                                            int flg = st.getFluidState().isEmpty() ? 0 : 1;
                                            secBuf[col | ly] = (mat & 0xFFF) | ((bl & 0xF) << 12) | ((sl & 0xF) << 16) | (flg << 28);
                                        }
                                    }
                                }
                            }
                            long relPay = payCur - reqOff;
                            MemorySegment.copy(secBuf, 0, win, JAVA_INT, payCur, 4096);
                            win.set(JAVA_INT, entOff + 12, 0); /* is_air = 0 */
                            win.set(JAVA_INT, entOff + 16, (int) relPay);
                            payCur += 16384L;
                        }

                        slotCx[slot] = cx;
                        slotSy[slot] = sy;
                        slotCz[slot] = cz;
                        slotAge[slot] = frameCounter;
                        slotValid[slot] = true;
                        nEmit++;
                        if (nEmit >= MAX_DELTA_PER_FRAME) break outer;
                    }
                }
            }
        }

        lastUploadedCount = nEmit;
        if (nEmit == 0 && !clearAll) {
            return;
        }

        /* Ensure any newly encountered blocks are uploaded to Partition 1 atlas before delta is rendered */
        atlas.syncToCard(gfxCard);

        long totalBytes = ((payCur - reqOff) + 63L) & ~63L;
        long outOff = Pvc.roundUp(reqOff + totalBytes);

        win.asSlice(reqOff, 192L + 64L).fill((byte) 0);
        win.set(JAVA_INT, reqOff + 0, GFX_MAGIC);
        win.set(JAVA_INT, reqOff + 4, 1);
        win.set(JAVA_INT, reqOff + 8, GFX_OP_WORLD_DELTA);
        win.set(JAVA_INT, reqOff + 12, 0);
        win.set(JAVA_INT, reqOff + 32, (int) totalBytes);
        win.set(JAVA_INT, reqOff + 36, 64);

        win.set(JAVA_INT, reqOff + 192 + 0, nEmit);
        win.set(JAVA_INT, reqOff + 192 + 4, dimId);
        win.set(JAVA_INT, reqOff + 192 + 8, clearAll ? 1 : 0);

        /* worker.S .Lreq_gfx: n=scratchBytes (>0), in_off=outLen, out_off=outOff, aux_off=reqOff, aux_len=totalBytes */
        Pvc.Reply rep = gfxCard.call(Pvc.K_MC_GFX, 119, 4096L, 64L, outOff, reqOff, totalBytes, 5.0);
        if (rep.status() != 0) {
            throw new IllegalStateException("mvex-gfx: GFX_OP_WORLD_DELTA failed status=" + rep.status());
        }
        activeRingSections = win.get(JAVA_INT, outOff + 36);
    }

    private static int nibble(byte[] arr, int idx) {
        int b = arr[idx >> 1] & 0xFF;
        return ((idx & 1) == 0) ? (b & 0xF) : (b >>> 4);
    }

    public static int dimensionId(ClientLevel level) {
        String path = level.dimension().identifier().getPath();
        if (path.contains("nether")) return 1;
        if (path.contains("end")) return 2;
        return 0;
    }
}
