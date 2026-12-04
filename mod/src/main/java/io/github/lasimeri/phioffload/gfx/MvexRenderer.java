package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;

import com.mojang.blaze3d.pipeline.RenderTarget;
import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.textures.GpuTexture;
import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.MemorySegment;
import java.util.Arrays;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientChunkCache;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.chunk.status.ChunkStatus;
import net.minecraft.world.phys.Vec3;
import org.joml.Vector3fc;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Live 512-Bit, F16-via-F32 MVEX Minecraft Graphics Renderer running exclusively on
 * Xeon Phi 7120A Card 0 Partition 1 (phi-vpu-worker-gfx: 118+1 threads on cores 30..59,
 * disjoint control page -W 16384, disjoint window [512..1024) MiB).
 *
 * When enabled (config gfx=on or /phi gfx on), intercepts GameRenderer.renderLevel(),
 * streams a 128x96x128 ClientLevel voxel volume (extracted via zero-air LevelChunkSection
 * skipping) + camera basis to K_MC_GFX (kind 55) at strictly 16-aligned render resolution,
 * receives 3-plane linear HDR FP16 (CV_F16, 2.00x lighter than FP32 HDR), unpacks + ACES-
 * tonemaps + scales directly into exact full-screen NativeImage.getPointer() across all 8
 * physical Ryzen cores (cpu0..7, futex-idle 0.003% CPU, pure VEX AVX2+FMA3+VEX-SSE3+F16C),
 * and uploads via a single writeToTexture(colorTex, fbImage, 0, 0, 0, 0) blit onto
 * GameRenderer.mainRenderTarget() with zero GPU 3D passes.
 */
public final class MvexRenderer {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-gfx");
    private static final String WINDOW = "/dev/shm/phi-hostmem";
    private static final int GFX_MAGIC = 0x31584647;
    private static final int GFX_OP_VOXEL_DDA = 3;
    private static final int GFX_F_HDR_F16 = 1;
    private static final int VX = 128;
    private static final int VY = 96;
    private static final int VZ = 128;
    private static final int VOX_BYTES = VX * VY * VZ; /* 1,572,864 B = 1.5 MiB */

    private static volatile boolean enabled;
    private static volatile boolean activeThisFrame;
    private static volatile int scaleDiv = 2; /* 2 = 2x upscale (960x544->1920x1080 at ~80-110 FPS); 1 = native */
    private static Pvc gfxCard;
    private static NativeImage fbImage;
    private static int fbW;
    private static int fbH;
    private static int lastRenderW;
    private static int lastRenderH;
    private static int volOx = Integer.MIN_VALUE;
    private static int volOy = Integer.MIN_VALUE;
    private static int volOz = Integer.MIN_VALUE;
    private static int framesSinceVolSync = 999;
    private static int lastNonZeroVoxels;
    private static int ringSlot;
    private static int lastErrStatus;
    private static final byte[] LOCAL_VOX = new byte[VOX_BYTES];

    /* Live telemetry */
    private static volatile long totalFrames;
    private static volatile double lastCompMs;
    private static volatile double lastTonemapMs;
    private static volatile double lastTotalMs;
    private static volatile double lastAvgLanes;
    private static volatile String lastStatus = "mvex-gfx: disabled (use /phi gfx on)";

    private MvexRenderer() {}

    public static boolean isEnabled() {
        return enabled;
    }

    public static boolean wasActiveThisFrame() {
        return activeThisFrame;
    }

    public static long totalFrames() {
        return totalFrames;
    }

    public static synchronized void setScaleDiv(int div) {
        scaleDiv = (div <= 1) ? 1 : 2;
    }

    public static int getScaleDiv() {
        return scaleDiv;
    }

    public static synchronized void setEnabled(boolean on) {
        enabled = on;
        activeThisFrame = false;
        lastErrStatus = 0;
        if (!on) {
            lastStatus = "mvex-gfx: disabled";
            closeResources();
        } else {
            lastStatus = "mvex-gfx: armed (waiting for ClientLevel)";
        }
    }

    public static String statsLine() {
        return String.format(
            "%s | frames=%d knc=%dx%d->win=%dx%d vox=%d knc_comp=%.2f ms (%.1f FPS) 8c_f16c_tm=%.2f ms tot=%.2f ms pmu_lanes=%.2f/16",
            lastStatus, totalFrames, lastRenderW, lastRenderH, fbW, fbH, lastNonZeroVoxels,
            lastCompMs, lastCompMs > 0.01 ? 1000.0 / lastCompMs : 0.0,
            lastTonemapMs, lastTotalMs, lastAvgLanes);
    }

    private static void closeResources() {
        if (fbImage != null) {
            fbImage.close();
            fbImage = null;
        }
        if (gfxCard != null) {
            try {
                gfxCard.close();
            } catch (RuntimeException ignored) {
            }
            gfxCard = null;
        }
        fbW = 0;
        fbH = 0;
        lastRenderW = 0;
        lastRenderH = 0;
        volOx = Integer.MIN_VALUE;
    }

    private static void ensureCard() {
        if (gfxCard != null) {
            return;
        }
        String lib = NativeLib.path();
        if (lib == null) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; libpvc.so missing (" + NativeLib.why() + ")");
        }
        try {
            gfxCard = Pvc.openAt(lib, WINDOW, Pvc.GFX_CTRL_OFF);
            lastStatus = "mvex-gfx: FORCED ON Partition 1 (118+1 MVEX cores 30..59, -W 16384, GPU fallback DISABLED)";
            LOG.info("phioffload-gfx: {}", lastStatus);
        } catch (RuntimeException e) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; Partition 1 worker unavailable at "
                + WINDOW + " ctrlOff=" + Pvc.GFX_CTRL_OFF + ": " + e.getMessage(), e);
        }
    }

    private static byte classifyBlock(BlockState st) {
        if (st.isAir()) {
            return 0;
        }
        Block b = st.getBlock();
        if (b == Blocks.GRASS_BLOCK) return 2;
        if (b == Blocks.DIRT || b == Blocks.COARSE_DIRT || b == Blocks.PODZOL || b == Blocks.MYCELIUM) return 3;
        if (b == Blocks.COBBLESTONE || b == Blocks.DEEPSLATE || b == Blocks.COBBLED_DEEPSLATE) return 4;
        if (b == Blocks.SAND || b == Blocks.SANDSTONE || b == Blocks.RED_SAND) return 5;
        if (b == Blocks.WATER) return 6;
        if (b == Blocks.LAVA) return 7;
        if (b == Blocks.OAK_LOG || b == Blocks.SPRUCE_LOG || b == Blocks.BIRCH_LOG || b == Blocks.DARK_OAK_LOG) return 8;
        if (b == Blocks.OAK_LEAVES || b == Blocks.SPRUCE_LEAVES || b == Blocks.BIRCH_LEAVES || b == Blocks.DARK_OAK_LEAVES) return 9;
        if (b == Blocks.OAK_PLANKS || b == Blocks.SPRUCE_PLANKS || b == Blocks.BIRCH_PLANKS) return 10;
        if (b == Blocks.DIAMOND_BLOCK || b == Blocks.DIAMOND_ORE || b == Blocks.LAPIS_ORE || b == Blocks.ICE) return 11;
        if (b == Blocks.GLOWSTONE || b == Blocks.TORCH || b == Blocks.LANTERN || b == Blocks.GOLD_BLOCK) return 12;
        if (b == Blocks.BEDROCK || b == Blocks.OBSIDIAN) return 13;
        if (b == Blocks.SNOW || b == Blocks.SNOW_BLOCK) return 15;
        return 1; /* stone / default opaque block */
    }

    /**
     * Ultra-fast chunk-section voxel extractor: skips empty LevelChunkSection.hasOnlyAir()
     * 16x16x16 cubes in 1 ns and biases Y downward [cam.y - 64 .. cam.y + 32) so flying
     * players still capture the full overworld terrain below them.
     */
    private static void syncVolumeIfNeeded(ClientLevel level, Vec3 camPos, MemorySegment win, long voxDstOff) {
        int wantOx = ((int) Math.floor(camPos.x) - (VX / 2)) & ~15;
        int wantOy = ((int) Math.floor(camPos.y) - 64) & ~15;
        int wantOz = ((int) Math.floor(camPos.z) - (VZ / 2)) & ~15;
        int minY = level.getMinY();
        if (wantOy < minY) {
            wantOy = minY;
        }
        int dx = Math.abs(wantOx - volOx);
        int dy = Math.abs(wantOy - volOy);
        int dz = Math.abs(wantOz - volOz);
        boolean rescan = (volOx == Integer.MIN_VALUE) || dx >= 16 || dy >= 16 || dz >= 16 || framesSinceVolSync >= 30;
        if (!rescan) {
            framesSinceVolSync++;
            MemorySegment.copy(LOCAL_VOX, 0, win, JAVA_BYTE, voxDstOff, VOX_BYTES);
            return;
        }
        volOx = wantOx;
        volOy = wantOy;
        volOz = wantOz;
        framesSinceVolSync = 0;
        Arrays.fill(LOCAL_VOX, (byte) 0);

        ClientChunkCache chunks = level.getChunkSource();
        int minSecY = minY >> 4;
        int baseCx = volOx >> 4;
        int baseCz = volOz >> 4;
        int baseSecY = volOy >> 4;
        int chunksX = VX >> 4; /* 8 */
        int secsY = VY >> 4;   /* 6 */
        int chunksZ = VZ >> 4; /* 8 */
        int nzCount = 0;

        for (int czOff = 0; czOff < chunksZ; czOff++) {
            int cz = baseCz + czOff;
            int zBase = czOff << 4;
            for (int cxOff = 0; cxOff < chunksX; cxOff++) {
                LevelChunk chunk = chunks.getChunk(baseCx + cxOff, cz, ChunkStatus.FULL, false);
                if (chunk == null) {
                    continue;
                }
                LevelChunkSection[] sections = chunk.getSections();
                int xBase = cxOff << 4;
                for (int syOff = 0; syOff < secsY; syOff++) {
                    int secIdx = (baseSecY + syOff) - minSecY;
                    if (secIdx < 0 || secIdx >= sections.length) {
                        continue;
                    }
                    LevelChunkSection sec = sections[secIdx];
                    if (sec == null || sec.hasOnlyAir()) {
                        continue;
                    }
                    int yBase = syOff << 4;
                    for (int lz = 0; lz < 16; lz++) {
                        int gz = zBase + lz;
                        for (int lx = 0; lx < 16; lx++) {
                            int colBase = (gz * VX + (xBase + lx)) * VY + yBase;
                            for (int ly = 0; ly < 16; ly++) {
                                byte m = classifyBlock(sec.getBlockState(lx, ly, lz));
                                if (m != 0) {
                                    LOCAL_VOX[colBase + ly] = m;
                                    nzCount++;
                                }
                            }
                        }
                    }
                }
            }
        }
        lastNonZeroVoxels = nzCount;
        MemorySegment.copy(LOCAL_VOX, 0, win, JAVA_BYTE, voxDstOff, VOX_BYTES);
    }

    /**
     * Called from GameRendererMvex at HEAD of GameRenderer.renderLevel().
     * When enabled inside a loaded ClientLevel, GPU fallback is DISABLED: any fault throws
     * IllegalStateException so Minecraft writes a full crash report instead of silently using the GPU.
     */
    public static boolean renderLevel(GameRenderer gr) {
        activeThisFrame = false;
        if (!enabled) {
            return false;
        }
        Minecraft mc = Minecraft.getInstance();
        ClientLevel level = mc.level;
        if (level == null) {
            return false;
        }
        Camera cam = gr.mainCamera();
        if (cam == null || !cam.isInitialized()) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; mainCamera is null or uninitialized (cam=" + cam + ")");
        }
        RenderTarget target = gr.mainRenderTarget();
        if (target == null || target.getColorTexture() == null) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; mainRenderTarget or colorTexture is null (target=" + target + ")");
        }
        GpuTexture colorTex = target.getColorTexture();
        if (colorTex.isClosed()
            || (colorTex.usage() & GpuTexture.USAGE_COPY_DST) == 0
            || colorTex.getFormat().componentType() != GpuFormat.ComponentType.UNORM_8) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; incompatible MainRenderTarget format="
                + colorTex.getFormat() + " usage=" + colorTex.usage() + " closed=" + colorTex.isClosed()
                + " label=" + colorTex.getLabel());
        }
        ensureCard();

        int tw = colorTex.getWidth(0);
        int th = colorTex.getHeight(0);
        if (tw < 16 || th < 16) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; invalid MainRenderTarget dims " + tw + "x" + th);
        }
        /* Strictly 16-aligned KNC Partition 1 render resolution (NEVER 1080! max 1920x1072 -> 0 status=-4 ever) */
        int effScale = (scaleDiv >= 2 && (tw > 1280 || th > 720)) ? 2 : 1;
        int rw = Math.max(16, Math.min(1920, (tw / effScale) & ~15));
        int rh = Math.max(16, Math.min(1072, (th / effScale) & ~15));
        if (fbImage == null || fbW != tw || fbH != th) {
            if (fbImage != null) {
                fbImage.close();
            }
            fbImage = new NativeImage(NativeImage.Format.RGBA, tw, th, false);
            fbW = tw;
            fbH = th;
        }
        lastRenderW = rw;
        lastRenderH = rh;

        long tStart = System.nanoTime();
        MemorySegment win = gfxCard.window();
        int slot = ringSlot++ & (Pvc.RING_SLOTS - 1);
        long reqOff = Pvc.GFX_RING_BASE + (long) slot * Pvc.RING_STRIDE;
        long reqLen = 192L + VOX_BYTES;
        long npx = (long) rw * (long) rh;
        long planeBytes = ((npx * 2L) + 63L) & ~63L;
        long outLen = 64L + 3L * planeBytes;
        long outOff = Pvc.roundUp(reqOff + reqLen);

        Vec3 pos = cam.position();
        syncVolumeIfNeeded(level, pos, win, reqOff + 192L);

        Vector3fc fwd = cam.forwardVector();
        Vector3fc left = cam.leftVector();
        Vector3fc up = cam.upVector();
        float aspect = (float) tw / (float) th;
        float tanHalfV = 0.70f;
        float tanHalfH = tanHalfV * aspect;

        win.asSlice(reqOff, 192L).fill((byte) 0);
        win.set(JAVA_INT, reqOff + 0, GFX_MAGIC);
        win.set(JAVA_INT, reqOff + 4, 1);
        win.set(JAVA_INT, reqOff + 8, GFX_OP_VOXEL_DDA);
        win.set(JAVA_INT, reqOff + 12, GFX_F_HDR_F16);
        win.set(JAVA_INT, reqOff + 16, rw);
        win.set(JAVA_INT, reqOff + 20, rh);
        win.set(JAVA_INT, reqOff + 32, (int) reqLen);
        win.set(JAVA_INT, reqOff + 36, (int) outLen);
        win.set(JAVA_INT, reqOff + 56, 192);
        win.set(JAVA_INT, reqOff + 60, VX | (VY << 10) | (VZ << 20));
        /* Local camera origin inside the 128x96x128 volume */
        win.set(JAVA_FLOAT, reqOff + 128, (float) (pos.x - volOx));
        win.set(JAVA_FLOAT, reqOff + 132, (float) (pos.y - volOy));
        win.set(JAVA_FLOAT, reqOff + 136, (float) (pos.z - volOz));
        /* Camera basis (right = -left; negate cam_up for OpenGL bottom-up glTexSubImage2D) */
        win.set(JAVA_FLOAT, reqOff + 144, fwd.x());
        win.set(JAVA_FLOAT, reqOff + 148, fwd.y());
        win.set(JAVA_FLOAT, reqOff + 152, fwd.z());
        win.set(JAVA_FLOAT, reqOff + 160, -left.x() * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 164, -left.y() * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 168, -left.z() * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 176, -up.x() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 180, -up.y() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 184, -up.z() * tanHalfV);

        long seq = gfxCard.ringSubmit(slot, Pvc.K_MC_GFX, 119, 65536L, outLen, outOff, reqOff, reqLen);
        Pvc.Reply rep = gfxCard.ringWait(slot, seq, 2.0);
        if (rep.status() != 0) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; K_MC_GFX failed status=" + rep.status()
                + " knc=" + rw + "x" + rh + " win=" + tw + "x" + th
                + " reqLen=" + reqLen + " outLen=" + outLen + " slices=" + rep.slices()
                + " slot=" + slot + " seq=" + seq);
        }
        lastErrStatus = 0;

        long tTm0 = System.nanoTime();
        MemorySegment rPlane = win.asSlice(outOff + 64L, planeBytes);
        MemorySegment gPlane = win.asSlice(outOff + 64L + planeBytes, planeBytes);
        MemorySegment bPlane = win.asSlice(outOff + 64L + 2L * planeBytes, planeBytes);
        gfxCard.hdrF16ToRgba8Scaled(fbImage.getPointer(), rPlane, gPlane, bPlane, rw, rh, tw, th, 1.15f, true);
        long tTm1 = System.nanoTime();

        /* Single zero-3D-shader full-screen upload onto Minecraft's MainRenderTarget at (mip=0, layer=0, x=0, y=0) */
        CommandEncoder enc = RenderSystem.getDevice().createCommandEncoder();
        enc.writeToTexture(colorTex, fbImage, 0, 0, 0, 0);

        totalFrames++;
        activeThisFrame = true;
        lastCompMs = rep.computeNs() / 1e6;
        lastTonemapMs = (tTm1 - tTm0) / 1e6;
        lastTotalMs = (System.nanoTime() - tStart) / 1e6;
        if (totalFrames == 1L) {
            LOG.info("phioffload-gfx: FIRST LIVE MVEX FRAME BLITTED! knc={}x{} -> win={}x{} vox={} comp={}ms 8c_tm={}ms tot={}ms tex={} usage={}",
                rw, rh, tw, th, lastNonZeroVoxels,
                String.format("%.2f", lastCompMs), String.format("%.3f", lastTonemapMs), String.format("%.2f", lastTotalMs),
                colorTex.getFormat(), colorTex.usage());
        }
        if ((totalFrames & 15L) == 0L) {
            lastAvgLanes = gfxCard.readPmu().avgActiveLanes();
        }
        return true;
    }
}
