package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_INT;

import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.commands.RenderPass;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.textures.FilterMode;
import com.mojang.renderpearl.api.textures.GpuTexture;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import com.mojang.renderpearl.backend.opengl.GlTexture;
import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.MemorySegment;
import java.util.Optional;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.RenderPipelines;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * MVEX-OpticalFLow Vectors-Only Architecture for Minecraft 26.3 on Xeon Phi 7120A Card 0 Partition 1
 * (phi-vpu-worker-gfx: 118+1 KNC MVEX threads on cores 30..59, -W 16384, GFX_OP_OPTICAL_FLOW = 8):
 *
 *   - Full-resolution native frames (e.g. 3840x2104) STAY 100% ON THE GPU in realHoldTex[6] (GL_RGBA8).
 *   - GPU FS_LUMA packs 4 BT.601 luma bytes/texel -> async PBO reads ONLY 8-bit luma (127.5 KiB for 480x272)
 *     via non-blocking glFenceSync straight into /dev/shm/phi-hostmem Partition 1.
 *   - Card 0 Partition 1 computes 7-level AMD FSR 3 MVEX optical flow (~6 ms) in parallel with GPU render
 *     and returns ONLY compact int16 (vx, vy) vectors (8..32 KiB).
 *   - GPU FS_MID uploads vectors into GL_RG16I and synthesizes FULL-RESOLUTION NATIVE mid-frame F_{N-2.5}
 *     directly into FBO 0 (<0.15 ms on 3090 Ti) with Static-HUD Pixel Rescue + Ghost-Echo Suppression,
 *     then presents via SDL_GL_SwapWindow WITHOUT calling GlCommandEncoder.submit() or rotating
 *     GlTransientMemory!
 *   - Strict monotonic half-frame cursor (lastPresentedHalf) guarantees zero backwards camera jumps.
 */
public final class PhiFrameGen {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-fg");
    private static final String WINDOW = "/dev/shm/phi-hostmem";

    private static final int GFX_MAGIC = 0x31584647;
    private static final int GFX_VERSION = 1;
    private static final int GFX_OP_OPTICAL_FLOW = 8;

    private static final int FLOW_F_RESET    = 1 << 0;
    private static final int FLOW_F_SMOOTH   = 1 << 1;
    private static final int FLOW_F_ADAPTIVE = 1 << 2;

    /* Disjoint Partition 1 DMA window for optical-flow ring slots (4 x 8 MiB in [514..546) MiB) */
    private static final long FLOW_SLOT_BASE   = (512L << 20) + (2L << 20);
    private static final long FLOW_SLOT_STRIDE = 8L << 20;
    private static final long FLOW_OUT_DELTA   = 4L << 20;
    private static final int  FLOW_LUMA_OFF    = 256; /* sizeof(gfx_head)=192 + sizeof(gfx_flow_req)=64 */

    /* 6-slot full-res GPU texture ring (matching MVEX-OpticalFLow FR_N = 6) */
    private static final int REAL_SLOTS = 6;

    private static volatile boolean enabled = false;
    private static volatile boolean smoothEnabled = true;
    private static volatile boolean highQuality = false; /* false = 480x272 luma (~6 ms); true = 960x544 (~10 ms) */
    private static volatile boolean adaptiveMode = true;
    private static volatile double  adaptiveMinRealMs = 3.5;

    private static Pvc card;
    private static boolean cardFailed;
    private static long lastCardRetryNs;

    private static final PhiFrameGenGl GL = new PhiFrameGenGl();

    /* Full-res native GPU ring (realHoldTex[i] is a RenderPearl GlTexture with USAGE_COPY_SRC!) */
    private static int winW, winH;
    private static int lumaW, lumaH;
    private static final GpuTexture[]     realHoldTex  = new GpuTexture[REAL_SLOTS];
    private static final GpuTextureView[] realHoldView = new GpuTextureView[REAL_SLOTS];
    private static final int[]            realHoldGlId = new int[REAL_SLOTS];
    private static final long[]           realHoldId   = new long[REAL_SLOTS];

    /* Card 0 Partition 1 async optical-flow state */
    private static boolean flowInFlight;
    private static int     flowRingSlot;
    private static long    flowSeq;
    private static long    flowFrameAId;
    private static long    flowFrameBId;
    private static long    lastSentFrameId;
    private static boolean needCardReset = true;

    /* Strictly monotonic half-frame presentation cursor */
    private static long frameSeq;
    private static long lastPresentedHalf;
    private static long pendingRealFrameId;
    private static boolean activePipeline;
    private static long lastRealPresentNs;
    private static long lastAnyPresentNs;
    private static double emaRealMs = 16.67;
    private static double emaDisplayMs = 16.67;
    private static double maxDisplayMs = 0.0;

    private static volatile long totalRealFrames;
    private static volatile long totalGenFrames;
    private static volatile long totalSceneCuts;
    private static volatile long totalStaticSkips;
    private static volatile long totalCardBusySkips;
    private static volatile long totalFastSkips;
    private static volatile double lastCardMs;
    private static volatile double lastLumaMs;
    private static volatile double lastWarpMs;
    private static volatile double lastAvgLanes;
    private static volatile int    lastMovedBlocks;
    private static volatile int    lastTotalBlocks;
    private static volatile String lastStatus = "phi-fg: armed (MVEX-OpticalFLow Native-4K GPU Vectors-Only)";

    private PhiFrameGen() {}

    public static boolean isEnabled() { return enabled; }
    public static boolean isSmoothEnabled() { return smoothEnabled; }
    public static boolean isHighQuality() { return highQuality; }
    public static boolean isAdaptiveMode() { return adaptiveMode; }

    public static synchronized void setEnabled(boolean on) {
        enabled = on;
        if (!on) {
            lastStatus = "phi-fg: disabled";
            needCardReset = true;
            activePipeline = false;
            flowInFlight = false;
        } else {
            cardFailed = false;
            needCardReset = true;
            lastStatus = "phi-fg: armed (MVEX-OpticalFLow Native-4K GPU Vectors-Only)";
        }
    }

    public static synchronized void setSmoothEnabled(boolean on) { smoothEnabled = on; }
    public static synchronized void setAdaptiveMode(boolean on) { adaptiveMode = on; }

    public static synchronized void setHighQuality(boolean high) {
        if (highQuality != high) {
            highQuality = high;
            needCardReset = true;
            lumaW = 0;
            lumaH = 0;
        }
    }

    public static String statsLine() {
        double realFps = emaRealMs > 0.05 ? 1000.0 / emaRealMs : 0.0;
        double dispFps = emaDisplayMs > 0.05 ? 1000.0 / emaDisplayMs : realFps;
        double ratio = realFps > 0.1 ? dispFps / realFps : 1.0;
        double maxGap = maxDisplayMs;
        maxDisplayMs = 0.0;
        return String.format(
            "%s | real=%.1f FPS -> display=%.1f FPS (%.2fx, gap_max=%.1f ms) | native=%dx%d flow=%dx%d smooth=%s mode=%s | gen=%d real=%d cuts=%d static=%d busy=%d fast=%d | card=%.2f ms pbo=%.2f ms gl_mid=%.2f ms moved=%d/%d lanes=%.2f/16",
            lastStatus, realFps, dispFps, ratio, maxGap,
            winW, winH, lumaW, lumaH, smoothEnabled ? "on" : "off", adaptiveMode ? "adaptive" : "always",
            totalGenFrames, totalRealFrames, totalSceneCuts, totalStaticSkips, totalCardBusySkips, totalFastSkips,
            lastCardMs, lastLumaMs, lastWarpMs, lastMovedBlocks, lastTotalBlocks, lastAvgLanes);
    }

    private static boolean shouldRun(Minecraft mc, GpuSurface surface) {
        return enabled && !MvexRenderer.isEnabled() && !GL.isFailed()
            && mc.level != null && !mc.isPaused() && mc.mouseHandler.isMouseGrabbed()
            && surface != null && surface.isAcquired();
    }

    /**
     * Hook 1: Immediately before GameRenderer.render() (right after RenderSystem.executePendingTasks()).
     *   1) Polls previous frame's Card 0 optical flow (already done while GPU rendered last frame!)
     *   2) Synthesizes native full-res mid-frame F_{N-2.5} on GPU via FS_MID (<0.15 ms) and presents
     *      directly via SDL_GL_SwapWindow (ZERO GlCommandEncoder.submit(), ZERO GlTransientMemory.rotate()!)
     *   3) Harvests completed 127 KiB async luma PBO -> submits next Card 0 optical flow BEFORE GPU render!
     */
    public static void beforeGameRender(Minecraft mc, GpuSurface surface) {
        if (!shouldRun(mc, surface) || !activePipeline || card == null || winW < 128) {
            return;
        }

        /* Step 1: Poll already-in-flight Card 0 optical flow from previous frame */
        if (flowInFlight) {
            Pvc.Reply rep = card.ringPoll(flowRingSlot, flowSeq);
            if (rep == null) {
                long deadline = System.nanoTime() + 1_500_000L;
                while (rep == null && System.nanoTime() < deadline) {
                    Thread.onSpinWait();
                    rep = card.ringPoll(flowRingSlot, flowSeq);
                }
            }
            if (rep != null) {
                flowInFlight = false;
                lastCardMs = rep.computeNs() * 1e-6;
                if ((totalRealFrames & 31L) == 1L) {
                    lastAvgLanes = card.readPmu().avgActiveLanes();
                }

                long outOff = slotBase(flowRingSlot) + FLOW_OUT_DELTA;
                MemorySegment win = card.window();
                int st       = win.get(JAVA_INT, outOff + 0);
                int hasPrev  = win.get(JAVA_INT, outOff + 20);
                int sceneCut = win.get(JAVA_INT, outOff + 24);
                int moved    = win.get(JAVA_INT, outOff + 28);
                int totalBlk = win.get(JAVA_INT, outOff + 32);
                int recGen   = win.get(JAVA_INT, outOff + 40);
                lastMovedBlocks = moved;
                lastTotalBlocks = totalBlk;

                int holdIdxA = findRealHold(flowFrameAId);
                int holdIdxB = findRealHold(flowFrameBId);
                long midHalf = flowFrameBId * 2L - 1L;
                boolean monotonicOk = (midHalf > lastPresentedHalf);
                boolean fastSkip = adaptiveMode && (emaRealMs < adaptiveMinRealMs);
                boolean canGen = (rep.status() == 0) && (st == 0) && (hasPrev == 1)
                    && (sceneCut == 0) && (recGen == 1) && !fastSkip
                    && monotonicOk && (holdIdxA >= 0) && (holdIdxB >= 0);

                if (canGen) {
                    long bw = (lumaW + 7) / 8;
                    long bh = (lumaH + 7) / 8;
                    MemorySegment vecs = win.asSlice(outOff + 64L, bw * bh * 4L);

                    long tw0 = System.nanoTime();
                    GL.renderAndPresentMid(realHoldGlId[holdIdxA], realHoldGlId[holdIdxB], vecs, mc.getWindow().handle());
                    long tw1 = System.nanoTime();
                    lastWarpMs = (tw1 - tw0) * 1e-6;

                    recordDisplayPresent(tw1);
                    lastPresentedHalf = midHalf;
                    pendingRealFrameId = flowFrameBId;
                    totalGenFrames++;
                    if (totalGenFrames == 1L) {
                        LOG.info("phioffload-fg: FIRST NATIVE-RES GPU MVEX FRAME PRESENTED! native={}x{} flow={}x{} card={}ms gl_mid={}ms moved={}/{}",
                            winW, winH, lumaW, lumaH, String.format("%.2f", lastCardMs), String.format("%.2f", lastWarpMs),
                            moved, totalBlk);
                    }
                } else {
                    if (hasPrev == 1) {
                        if (sceneCut != 0) totalSceneCuts++;
                        else if (fastSkip) totalFastSkips++;
                        else totalStaticSkips++;
                    }
                    if (holdIdxB >= 0 && flowFrameBId * 2L > lastPresentedHalf) {
                        pendingRealFrameId = flowFrameBId;
                    }
                }
            } else {
                totalCardBusySkips++;
            }
        }

        /* Step 2: Harvest completed async 8-bit luma PBO & launch NEXT Card 0 optical flow BEFORE GPU render! */
        if (!flowInFlight) {
            harvestLumaAndLaunchFlow();
        }
    }

    /**
     * Hook 2: @Redirect on GpuSurface.blitFromTexture at the END of Minecraft.renderFrame(boolean).
     * Captures full-res native real frame F_N into realHoldTex[6] + async GPU FS_LUMA PBO readback,
     * and presents strictly monotonic full-res real frame F_{N-2.0}.
     */
    public static void onSwapchainBlit(Minecraft mc, GpuSurface surface, CommandEncoder encoder, GpuTextureView srcView) {
        if (!shouldRun(mc, surface)) {
            if (activePipeline) {
                resetHistory();
            }
            if (!enabled || MvexRenderer.isEnabled()) {
                closeCardOnly();
            }
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        if (!(srcView.texture() instanceof GlTexture)) {
            /* Non-OpenGL backend safety passthrough */
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        if (!ensureCard()) {
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        int sw = srcView.getWidth(0);
        int sh = srcView.getHeight(0);
        if (sw < 128 || sh < 128 || !ensureGpuResources(sw, sh)) {
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        long nowNs = System.nanoTime();
        if (lastRealPresentNs != 0L) {
            double dtMs = (nowNs - lastRealPresentNs) * 1e-6;
            if (dtMs > 0.2 && dtMs < 500.0) {
                emaRealMs = emaRealMs * 0.85 + dtMs * 0.15;
            }
        }
        lastRealPresentNs = nowNs;
        recordDisplayPresent(nowNs);
        activePipeline = true;
        totalRealFrames++;

        /* Step 3: Capture full-res native real frame F_N into realHoldTex[6] + launch 127 KiB GPU FS_LUMA PBO */
        long curId = ++frameSeq;
        int curHold = (int) (curId % REAL_SLOTS);
        blitWithTracy(encoder, srcView, realHoldView[curHold]);
        realHoldId[curHold] = curId;
        GL.enqueueLumaReadback(realHoldGlId[curHold], curId);

        /* Step 4: Present strictly monotonic full-res real frame (ZERO backwards jumps!) */
        GpuTextureView realToPresent = null;

        if (pendingRealFrameId > 0L) {
            int idx = findRealHold(pendingRealFrameId);
            if (idx >= 0 && pendingRealFrameId * 2L > lastPresentedHalf) {
                realToPresent = realHoldView[idx];
                lastPresentedHalf = pendingRealFrameId * 2L;
            }
            pendingRealFrameId = 0L;
        }

        if (realToPresent == null) {
            long holdTarget = lastPresentedHalf / 2L;
            if (holdTarget <= 0L) {
                realToPresent = realHoldView[curHold];
                lastPresentedHalf = curId * 2L;
            } else {
                int idx = findRealHold(holdTarget);
                if (idx >= 0) {
                    realToPresent = realHoldView[idx];
                } else {
                    long oldestId = findOldestHeldAfter(holdTarget);
                    int oidx = findRealHold(oldestId);
                    if (oidx >= 0) {
                        realToPresent = realHoldView[oidx];
                        lastPresentedHalf = oldestId * 2L;
                    } else {
                        realToPresent = srcView;
                        lastPresentedHalf = curId * 2L;
                    }
                }
            }
        }

        surface.blitFromTexture(encoder, realToPresent);
    }

    private static void recordDisplayPresent(long nowNs) {
        if (lastAnyPresentNs != 0L) {
            double dtMs = (nowNs - lastAnyPresentNs) * 1e-6;
            if (dtMs > 0.2 && dtMs < 500.0) {
                emaDisplayMs = emaDisplayMs * 0.85 + dtMs * 0.15;
                if (dtMs > maxDisplayMs) maxDisplayMs = dtMs;
            }
        }
        lastAnyPresentNs = nowNs;
    }

    private static void harvestLumaAndLaunchFlow() {
        int nextRing = (flowRingSlot + 1) & 3;
        long baseOff = slotBase(nextRing);
        long outOff  = baseOff + FLOW_OUT_DELTA;
        int bw = (lumaW + 7) / 8;
        int bh = (lumaH + 7) / 8;
        int lumaBytes = lumaW * lumaH;
        int totalIn  = (FLOW_LUMA_OFF + lumaBytes + 63) & ~63;
        int totalOut = (64 + bw * bh * 4 + 63) & ~63;

        MemorySegment win = card.window();
        long tl0 = System.nanoTime();
        long fId = GL.harvestReadyLuma(win.asSlice(baseOff + FLOW_LUMA_OFF, lumaBytes));
        if (fId <= 0L) return;
        long tl1 = System.nanoTime();
        lastLumaMs = (tl1 - tl0) * 1e-6;

        win.asSlice(baseOff, FLOW_LUMA_OFF).fill((byte) 0);
        win.set(JAVA_INT, baseOff + 0,  GFX_MAGIC);
        win.set(JAVA_INT, baseOff + 4,  GFX_VERSION);
        win.set(JAVA_INT, baseOff + 8,  GFX_OP_OPTICAL_FLOW);
        win.set(JAVA_INT, baseOff + 16, lumaW);
        win.set(JAVA_INT, baseOff + 20, lumaH);
        win.set(JAVA_INT, baseOff + 32, totalIn);
        win.set(JAVA_INT, baseOff + 36, totalOut);

        boolean doReset = needCardReset || lastSentFrameId <= 0L;
        int fFlags = FLOW_F_ADAPTIVE
            | (smoothEnabled ? FLOW_F_SMOOTH : 0)
            | (doReset ? FLOW_F_RESET : 0);
        win.set(JAVA_INT, baseOff + 192 + 0,  lumaW);
        win.set(JAVA_INT, baseOff + 192 + 4,  lumaH);
        win.set(JAVA_INT, baseOff + 192 + 8,  fFlags);
        win.set(JAVA_INT, baseOff + 192 + 12, FLOW_LUMA_OFF);

        flowRingSlot = nextRing;
        flowSeq = card.ringSubmit(flowRingSlot, Pvc.K_MC_GFX, 119, 65536L,
            totalOut, outOff, baseOff, totalIn);
        flowFrameAId = doReset ? fId : lastSentFrameId;
        flowFrameBId = fId;
        lastSentFrameId = fId;
        flowInFlight = true;
        needCardReset = false;
    }

    private static void blitWithTracy(CommandEncoder encoder, GpuTextureView src, GpuTextureView dst) {
        try (RenderPass pass = encoder.createRenderPass(() -> "PhiFrameGen blit", dst, Optional.empty())) {
            RenderSystem.bindDefaultUniforms(pass);
            pass.setPipeline(RenderSystem.getCompiledPipeline(RenderPipelines.TRACY_BLIT));
            pass.setUniform("InSampler", src, RenderSystem.getSamplerCache().getClampToEdge(FilterMode.LINEAR));
            pass.draw(3, 1, 0, 0);
        }
    }

    private static int findRealHold(long id) {
        if (id <= 0L) return -1;
        for (int i = 0; i < REAL_SLOTS; i++) {
            if (realHoldId[i] == id && realHoldView[i] != null) return i;
        }
        return -1;
    }

    private static long findOldestHeldAfter(long afterId) {
        long best = Long.MAX_VALUE;
        for (int i = 0; i < REAL_SLOTS; i++) {
            if (realHoldId[i] > afterId && realHoldId[i] < best && realHoldView[i] != null) {
                best = realHoldId[i];
            }
        }
        return best == Long.MAX_VALUE ? 0L : best;
    }

    private static long slotBase(int slot) {
        return FLOW_SLOT_BASE + (long) (slot & 3) * FLOW_SLOT_STRIDE;
    }

    private static boolean ensureGpuResources(int sw, int sh) {
        /* Target optical-flow luma dims (multiples of 16): fast = ~480x272 (~6 ms Card 0), high = ~960x544 (~10 ms Card 0) */
        int targetW = highQuality ? Math.min(960, Math.max(480, ((sw / 2) + 15) & ~15))
                                  : Math.min(480, Math.max(240, ((sw / 4) + 15) & ~15));
        int targetH = highQuality ? Math.min(544, Math.max(272, ((sh / 2) + 15) & ~15))
                                  : Math.min(272, Math.max(144, ((sh / 4) + 15) & ~15));

        if (winW == sw && winH == sh && lumaW == targetW && lumaH == targetH && realHoldTex[0] != null) {
            return true;
        }

        closeGpuResources();
        winW = sw;
        winH = sh;
        lumaW = targetW;
        lumaH = targetH;

        GpuDevice dev = RenderSystem.getDevice();
        for (int i = 0; i < REAL_SLOTS; i++) {
            realHoldTex[i] = dev.createTexture("PhiFG realHold " + i,
                GpuTexture.USAGE_RENDER_ATTACHMENT | GpuTexture.USAGE_TEXTURE_BINDING | GpuTexture.USAGE_COPY_SRC,
                GpuFormat.RGBA8_UNORM, sw, sh, 1, 1);
            realHoldView[i] = dev.createTextureView(realHoldTex[i]);
            realHoldGlId[i] = ((GlTexture) realHoldTex[i]).glId();
            realHoldId[i] = 0L;
        }

        if (!GL.ensureInit(sw, sh, lumaW, lumaH)) {
            closeGpuResources();
            return false;
        }
        resetHistory();
        LOG.info("phioffload-fg: initialized Native-Res GPU Vectors-Only 2x pipeline win={}x{} flow={}x{} (Card 0 Partition 1)",
            winW, winH, lumaW, lumaH);
        return true;
    }

    private static void resetHistory() {
        activePipeline = false;
        flowInFlight = false;
        needCardReset = true;
        lastSentFrameId = 0L;
        lastPresentedHalf = 0L;
        pendingRealFrameId = 0L;
        lastRealPresentNs = 0L;
        lastAnyPresentNs = 0L;
        GL.resetPboState();
        for (int i = 0; i < REAL_SLOTS; i++) realHoldId[i] = 0L;
    }

    private static void closeGpuResources() {
        GL.close();
        for (int i = 0; i < REAL_SLOTS; i++) {
            if (realHoldView[i] != null) { realHoldView[i].close(); realHoldView[i] = null; }
            if (realHoldTex[i] != null)  { realHoldTex[i].close();  realHoldTex[i] = null; }
            realHoldGlId[i] = 0;
            realHoldId[i] = 0L;
        }
    }

    private static void closeCardOnly() {
        if (card != null) {
            try { card.close(); } catch (RuntimeException ignored) {}
            card = null;
        }
    }

    private static boolean ensureCard() {
        if (card != null) return true;
        long now = System.nanoTime();
        if (cardFailed && (now - lastCardRetryNs) < 5_000_000_000L) {
            return false;
        }
        lastCardRetryNs = now;
        String lib = NativeLib.path();
        if (lib == null) {
            cardFailed = true;
            lastStatus = "phi-fg: unavailable (libpvc.so missing: " + NativeLib.why() + ")";
            return false;
        }
        try {
            card = Pvc.openAt(lib, WINDOW, Pvc.GFX_CTRL_OFF);
            cardFailed = false;
            needCardReset = true;
            lastStatus = "phi-fg: ON Partition 1 (MVEX-OpticalFLow Native-Res GPU Vectors-Only)";
            LOG.info("phioffload-fg: {}", lastStatus);
            return true;
        } catch (RuntimeException e) {
            cardFailed = true;
            lastStatus = "phi-fg: Partition 1 offline (" + e.getMessage() + "; native 1x passthrough)";
            LOG.warn("phioffload-fg: {}", lastStatus);
            return false;
        }
    }
}
