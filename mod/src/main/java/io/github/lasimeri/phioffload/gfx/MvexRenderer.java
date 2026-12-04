package io.github.lasimeri.phioffload.gfx;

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
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.core.BlockPos;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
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
 * streams the player's live ClientLevel voxel volume + camera basis to K_MC_GFX (kind 55),
 * receives 3-plane linear HDR FP16 (CV_F16, 2.00x lighter than FP32 HDR), unpacks and
 * ACES-tonemaps directly into NativeImage.getPointer() on all 8 physical Ryzen cores
 * (cpu0..7, pure VEX AVX2+FMA3+VEX-SSE3+F16C), and uploads via a single texture blit
 * onto GameRenderer.mainRenderTarget() with zero 3D GPU shader passes.
 */
public final class MvexRenderer {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-gfx");
    private static final String WINDOW = "/dev/shm/phi-hostmem";
    private static final int GFX_MAGIC = 0x31584647;
    private static final int GFX_OP_VOXEL_DDA = 3;
    private static final int GFX_F_HDR_F16 = 1;
    private static final int VX = 96;
    private static final int VY = 64;
    private static final int VZ = 96;
    private static final int VOX_BYTES = VX * VY * VZ;

    private static volatile boolean enabled;
    private static Pvc gfxCard;
    private static NativeImage fbImage;
    private static int fbW;
    private static int fbH;
    private static int volOx = Integer.MIN_VALUE;
    private static int volOy = Integer.MIN_VALUE;
    private static int volOz = Integer.MIN_VALUE;
    private static int framesSinceVolSync = 999;
    private static int ringSlot;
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

    public static synchronized void setEnabled(boolean on) {
        enabled = on;
        if (!on) {
            lastStatus = "mvex-gfx: disabled";
            closeResources();
        } else {
            lastStatus = "mvex-gfx: armed (waiting for ClientLevel)";
        }
    }

    public static String statsLine() {
        return String.format("%s | frames=%d res=%dx%d knc_comp=%.2f ms (%.1f FPS) 8c_f16c_tm=%.2f ms tot=%.2f ms pmu_lanes=%.2f/16",
            lastStatus, totalFrames, fbW, fbH, lastCompMs,
            lastCompMs > 0.01 ? 1000.0 / lastCompMs : 0.0,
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
        volOx = Integer.MIN_VALUE;
    }

    private static boolean ensureCard() {
        if (gfxCard != null) {
            return true;
        }
        String lib = NativeLib.path();
        if (lib == null) {
            lastStatus = "mvex-gfx: libpvc.so missing (" + NativeLib.why() + ")";
            enabled = false;
            return false;
        }
        try {
            gfxCard = Pvc.openAt(lib, WINDOW, Pvc.GFX_CTRL_OFF);
            lastStatus = "mvex-gfx: live on Partition 1 (118+1 MVEX cores 30..59, -W 16384)";
            return true;
        } catch (RuntimeException e) {
            lastStatus = "mvex-gfx: Partition 1 worker unavailable (" + e.getMessage() + ")";
            LOG.warn("phioffload-gfx: disabling MVEX renderer: {}", e.getMessage());
            enabled = false;
            return false;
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

    private static void syncVolumeIfNeeded(ClientLevel level, Vec3 camPos, MemorySegment win, long voxDstOff) {
        int wantOx = ((int) Math.floor(camPos.x) - (VX / 2)) & ~3;
        int wantOy = ((int) Math.floor(camPos.y) - (VY / 2)) & ~3;
        int wantOz = ((int) Math.floor(camPos.z) - (VZ / 2)) & ~3;
        int dx = Math.abs(wantOx - volOx);
        int dy = Math.abs(wantOy - volOy);
        int dz = Math.abs(wantOz - volOz);
        if (dx < 8 && dy < 8 && dz < 8 && framesSinceVolSync < 20) {
            framesSinceVolSync++;
            return;
        }
        volOx = wantOx;
        volOy = wantOy;
        volOz = wantOz;
        framesSinceVolSync = 0;
        BlockPos.MutableBlockPos bp = new BlockPos.MutableBlockPos();
        for (int z = 0; z < VZ; z++) {
            int wz = volOz + z;
            for (int x = 0; x < VX; x++) {
                int wx = volOx + x;
                int colBase = (z * VX + x) * VY;
                for (int y = 0; y < VY; y++) {
                    bp.set(wx, volOy + y, wz);
                    LOCAL_VOX[colBase + y] = classifyBlock(level.getBlockState(bp));
                }
            }
        }
        MemorySegment.copy(LOCAL_VOX, 0, win, java.lang.foreign.ValueLayout.JAVA_BYTE, voxDstOff, VOX_BYTES);
    }

    /**
     * Called from GameRendererMvex at HEAD of GameRenderer.renderLevel().
     * Returns true when KNC Partition 1 rendered and blitted the frame (skipping GPU 3D world passes).
     */
    public static boolean renderLevel(GameRenderer gr) {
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
            return false;
        }
        RenderTarget target = gr.mainRenderTarget();
        if (target == null || target.getColorTexture() == null) {
            return false;
        }
        GpuTexture colorTex = target.getColorTexture();
        if (colorTex.isClosed()
            || (colorTex.usage() & GpuTexture.USAGE_COPY_DST) == 0
            || colorTex.getFormat().componentType() != GpuFormat.ComponentType.UNORM_8) {
            lastStatus = "mvex-gfx: incompatible MainRenderTarget format/usage (" + colorTex.getFormat() + ", usage=" + colorTex.usage() + ")";
            LOG.warn("phioffload-gfx: {}", lastStatus);
            enabled = false;
            return false;
        }
        if (!ensureCard()) {
            return false;
        }

        int tw = colorTex.getWidth(0);
        int th = colorTex.getHeight(0);
        int w = Math.max(16, Math.min(1920, tw & ~15));
        int h = Math.max(16, Math.min(1080, th & ~15));
        if (w > tw || h > th) {
            return false;
        }
        if (fbImage == null || fbW != w || fbH != h) {
            if (fbImage != null) {
                fbImage.close();
            }
            fbImage = new NativeImage(NativeImage.Format.RGBA, w, h, false);
            fbW = w;
            fbH = h;
        }

        long tStart = System.nanoTime();
        MemorySegment win = gfxCard.window();
        int slot = ringSlot++ & (Pvc.RING_SLOTS - 1);
        long reqOff = Pvc.GFX_RING_BASE + (long) slot * Pvc.RING_STRIDE;
        long reqLen = 192L + VOX_BYTES;
        long npx = (long) w * (long) h;
        long planeBytes = ((npx * 2L) + 63L) & ~63L;
        long outLen = 64L + 3L * planeBytes;
        long outOff = Pvc.roundUp(reqOff + reqLen);

        Vec3 pos = cam.position();
        syncVolumeIfNeeded(level, pos, win, reqOff + 192L);

        Vector3fc fwd = cam.forwardVector();
        Vector3fc left = cam.leftVector();
        Vector3fc up = cam.upVector();
        float aspect = (float) w / (float) h;
        float tanHalfV = 0.70f; /* ~70 deg vertical FOV */
        float tanHalfH = tanHalfV * aspect;

        win.asSlice(reqOff, 192L).fill((byte) 0);
        win.set(JAVA_INT, reqOff + 0, GFX_MAGIC);
        win.set(JAVA_INT, reqOff + 4, 1);
        win.set(JAVA_INT, reqOff + 8, GFX_OP_VOXEL_DDA);
        win.set(JAVA_INT, reqOff + 12, GFX_F_HDR_F16);
        win.set(JAVA_INT, reqOff + 16, w);
        win.set(JAVA_INT, reqOff + 20, h);
        win.set(JAVA_INT, reqOff + 32, (int) reqLen);
        win.set(JAVA_INT, reqOff + 36, (int) outLen);
        win.set(JAVA_INT, reqOff + 56, 192);
        win.set(JAVA_INT, reqOff + 60, VX | (VY << 10) | (VZ << 20));
        /* Local camera origin inside the 96x64x96 volume */
        win.set(JAVA_FLOAT, reqOff + 128, (float) (pos.x - volOx));
        win.set(JAVA_FLOAT, reqOff + 132, (float) (pos.y - volOy));
        win.set(JAVA_FLOAT, reqOff + 136, (float) (pos.z - volOz));
        /* Camera basis (right = -left) */
        win.set(JAVA_FLOAT, reqOff + 144, fwd.x());
        win.set(JAVA_FLOAT, reqOff + 148, fwd.y());
        win.set(JAVA_FLOAT, reqOff + 152, fwd.z());
        win.set(JAVA_FLOAT, reqOff + 160, -left.x() * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 164, -left.y() * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 168, -left.z() * tanHalfH);
        /* Negate cam_up because GlCommandEncoder.writeToTexture uploads row 0 to OpenGL v=0 (bottom) */
        win.set(JAVA_FLOAT, reqOff + 176, -up.x() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 180, -up.y() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 184, -up.z() * tanHalfV);

        long seq = gfxCard.ringSubmit(slot, Pvc.K_MC_GFX, 119, 65536L, outLen, outOff, reqOff, reqLen);
        Pvc.Reply rep = gfxCard.ringWait(slot, seq, 2.0);
        if (rep.status() != 0) {
            return false;
        }

        long tTm0 = System.nanoTime();
        MemorySegment rPlane = win.asSlice(outOff + 64L, planeBytes);
        MemorySegment gPlane = win.asSlice(outOff + 64L + planeBytes, planeBytes);
        MemorySegment bPlane = win.asSlice(outOff + 64L + 2L * planeBytes, planeBytes);
        gfxCard.hdrF16ToRgba8(fbImage.getPointer(), rPlane, gPlane, bPlane, npx, 1.15f, true);
        long tTm1 = System.nanoTime();

        /* Single zero-3D-shader display upload onto Minecraft's MainRenderTarget at (mip=0, layer=0, x=0, y=0) */
        CommandEncoder enc = RenderSystem.getDevice().createCommandEncoder();
        enc.writeToTexture(colorTex, fbImage, 0, 0, 0, 0);

        totalFrames++;
        lastCompMs = rep.computeNs() / 1e6;
        lastTonemapMs = (tTm1 - tTm0) / 1e6;
        lastTotalMs = (System.nanoTime() - tStart) / 1e6;
        if ((totalFrames & 15L) == 0L) {
            lastAvgLanes = gfxCard.readPmu().avgActiveLanes();
        }
        return true;
    }
}
