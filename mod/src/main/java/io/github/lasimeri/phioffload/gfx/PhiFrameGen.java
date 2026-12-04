package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_INT;

import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.buffers.GpuBuffer;
import com.mojang.renderpearl.api.buffers.GpuBufferSlice;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.commands.RenderPass;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.device.SurfaceException;
import com.mojang.renderpearl.api.textures.FilterMode;
import com.mojang.renderpearl.api.textures.GpuTexture;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.Optional;
import java.util.concurrent.locks.LockSupport;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.RenderPipelines;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Adaptive 2x MVEX Optical-Flow Frame Generation on Xeon Phi 7120A Card 0 Partition 1
 * (phi-vpu-worker-gfx: 118+1 KNC MVEX threads on cores 30..59, -W 16384, GFX_OP_OPTICAL_FLOW = 8)
 * + 8-Physical-Core Pure-VEX Ryzen Host Warp (f16s_rgba_to_luma_parallel & f16s_fg_warp_rgba8_parallel).
 *
 * Strictly monotonic, zero-GPU-stall, zero-Card-stall 2-frame async ring:
 *   - Real frames remain 100% native GPU/Iris/Lux resolution via full-res realHold[3] ring.
 *   - Downsampled RGBA8 readback runs asynchronously through 2 PBOs (copyTextureToBuffer + callback).
 *   - 8 physical Ryzen cores extract BT.601 luma straight into /dev/shm/phi-hostmem Partition 1.
 *   - Card 0 Partition 1 computes 7-level AMD FSR 3 MVEX optical flow in parallel with next GPU frame.
 *   - On completion, 8 physical Ryzen cores synthesize F_{N-2.5} with branchless Static-HUD Rescue
 *     (zero crosshair/hotbar ghosting), present F_{N-2.5}, re-acquire swapchain, then blit full-res F_{N-2.0}.
 *   - Adaptive bypass automatically skips synthetic frames on scene cuts, static scenes, menus,
 *     high native FPS (>285 FPS), or whenever optional MvexRenderer (/phi gfx on) is active.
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

    private static final int REAL_SLOTS = 3;
    private static final int PBO_SLOTS  = 2;
    private static final int CPU_SLOTS  = 4;

    private static volatile boolean enabled = true;
    private static volatile boolean smoothEnabled = true;
    private static volatile boolean highQuality = false; /* false = 2x luma (480x272, 7.2ms, 47.7dB); true = 1x (960x544) */
    private static volatile boolean adaptiveMode = true; /* skip gen if real GPU already >285 FPS (<3.5ms) */
    private static volatile double  adaptiveMinRealMs = 3.5;

    private static Pvc card;
    private static boolean cardFailed;
    private static long lastCardRetryNs;

    /* GPU resources (allocated on render thread, resized cleanly on window resize) */
    private static int winW, winH;
    private static int fgW, fgH;
    private static int lumaW, lumaH;
    private static final GpuTexture[]     realHoldTex  = new GpuTexture[REAL_SLOTS];
    private static final GpuTextureView[] realHoldView = new GpuTextureView[REAL_SLOTS];
    private static final long[]           realHoldId   = new long[REAL_SLOTS];

    private static GpuTexture     downTex;
    private static GpuTextureView downView;
    private static final GpuBuffer[] pbo        = new GpuBuffer[PBO_SLOTS];
    private static final boolean[]   pboInFlight = new boolean[PBO_SLOTS];
    private static final boolean[]   pboReady    = new boolean[PBO_SLOTS];
    private static final long[]      pboFrameId  = new long[PBO_SLOTS];
    private static int pboWriteIdx;

    private static NativeImage    midImage;
    private static GpuTexture     midTex;
    private static GpuTextureView midView;
    private static GpuTexture     midPresentTex;
    private static GpuTextureView midPresentView;

    /* CPU 64B-aligned RGBA8 staging ring */
    private static Arena cpuArena;
    private static final MemorySegment[] cpuSlot    = new MemorySegment[CPU_SLOTS];
    private static final long[]          cpuFrameId = new long[CPU_SLOTS];
    private static int cpuWriteIdx;
    private static int lastCpuSlot = -1;

    /* Card 0 Partition 1 async optical-flow tracking */
    private static boolean flowInFlight;
    private static int     flowRingSlot;
    private static long    flowSeq;
    private static long    flowFrameAId;
    private static long    flowFrameBId;
    private static int     flowSlotA;
    private static int     flowSlotB;
    private static boolean needCardReset = true;

    /* Monotonic frame sequence & telemetry */
    private static long frameSeq;
    private static boolean activePipeline;
    private static long lastRealPresentNs;
    private static double emaRealMs = 16.67;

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
    private static volatile String lastStatus = "phi-fg: armed (Adaptive 2x MVEX Optical-Flow on Card 0 Partition 1)";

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
            lastStatus = "phi-fg: armed (Adaptive 2x MVEX Optical-Flow on Card 0 Partition 1)";
        }
    }

    public static synchronized void setSmoothEnabled(boolean on) { smoothEnabled = on; }
    public static synchronized void setAdaptiveMode(boolean on) { adaptiveMode = on; }

    public static synchronized void setHighQuality(boolean high) {
        if (highQuality != high) {
            highQuality = high;
            needCardReset = true;
            /* Force luma dimensions recomputation on next frame */
            lumaW = 0;
            lumaH = 0;
        }
    }

    public static String statsLine() {
        double realFps = emaRealMs > 0.05 ? 1000.0 / emaRealMs : 0.0;
        double genRatio = totalRealFrames > 0 ? (double) totalGenFrames / (double) totalRealFrames : 0.0;
        double dispFps = realFps * (1.0 + Math.min(1.0, genRatio));
        return String.format(
            "%s | real=%.1f FPS -> display=%.1f FPS (%.2fx) | fg=%dx%d flow=%dx%d smooth=%s mode=%s | gen=%d real=%d cuts=%d static=%d busy=%d fast=%d | card=%.2f ms luma=%.2f ms warp=%.2f ms moved=%d/%d lanes=%.2f/16",
            lastStatus, realFps, dispFps, 1.0 + Math.min(1.0, genRatio),
            fgW, fgH, lumaW, lumaH, smoothEnabled ? "on" : "off", adaptiveMode ? "adaptive" : "always",
            totalGenFrames, totalRealFrames, totalSceneCuts, totalStaticSkips, totalCardBusySkips, totalFastSkips,
            lastCardMs, lastLumaMs, lastWarpMs, lastMovedBlocks, lastTotalBlocks, lastAvgLanes);
    }

    /**
     * Called via @Redirect on GpuSurface.blitFromTexture inside Minecraft.renderFrame(boolean).
     * Always leaves surface acquired and blitted with the next chronological frame so Minecraft's
     * own encoder.submit() + surface.present() finishes cleanly.
     */
    public static void onSwapchainBlit(Minecraft mc, GpuSurface surface, CommandEncoder encoder, GpuTextureView srcView) {
        if (!enabled || MvexRenderer.isEnabled() || mc.level == null || mc.isPaused() || !mc.mouseHandler.isMouseGrabbed() || !surface.isAcquired()) {
            if (activePipeline) {
                resetHistory();
            }
            if (!enabled || MvexRenderer.isEnabled()) {
                closeCardOnly();
            }
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        if (!ensureCard()) {
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        int sw = srcView.getWidth(0);
        int sh = srcView.getHeight(0);
        if (sw < 128 || sh < 128) {
            surface.blitFromTexture(encoder, srcView);
            return;
        }

        ensureGpuResources(sw, sh);

        long nowNs = System.nanoTime();
        if (lastRealPresentNs != 0L) {
            double dtMs = (nowNs - lastRealPresentNs) * 1e-6;
            if (dtMs > 0.2 && dtMs < 500.0) {
                emaRealMs = emaRealMs * 0.85 + dtMs * 0.15;
            }
        }
        lastRealPresentNs = nowNs;
        activePipeline = true;
        totalRealFrames++;

        /* 1. Harvest any finished async GPU->CPU PBO readback into CPU ring & launch next Card 0 optical flow */
        harvestPboAndLaunchFlow();

        /* 2. Check if Card 0 Partition 1 finished optical flow for (flowFrameAId, flowFrameBId) */
        GpuTextureView realToPresent = srcView;
        CommandEncoder curEncoder = encoder;

        if (flowInFlight) {
            Pvc.Reply rep = card.ringPoll(flowRingSlot, flowSeq);
            if (rep != null) {
                flowInFlight = false;
                lastCardMs = rep.computeNs() * 1e-6;
                if ((totalRealFrames & 31L) == 1L) {
                    lastAvgLanes = card.readPmu().avgActiveLanes();
                }

                long outOff = slotBase(flowRingSlot) + FLOW_OUT_DELTA;
                MemorySegment win = card.window();
                int st        = win.get(JAVA_INT, outOff + 0);
                int hasPrev   = win.get(JAVA_INT, outOff + 20);
                int sceneCut  = win.get(JAVA_INT, outOff + 24);
                int moved     = win.get(JAVA_INT, outOff + 28);
                int totalBlk  = win.get(JAVA_INT, outOff + 32);
                int recGen    = win.get(JAVA_INT, outOff + 40);
                lastMovedBlocks = moved;
                lastTotalBlocks = totalBlk;

                int holdIdxB = findRealHold(flowFrameBId);
                boolean fastSkip = adaptiveMode && (emaRealMs < adaptiveMinRealMs);
                boolean canGen = (rep.status() == 0) && (st == 0) && (hasPrev == 1)
                    && (sceneCut == 0) && (recGen == 1) && !fastSkip
                    && (holdIdxB >= 0)
                    && (cpuFrameId[flowSlotA] == flowFrameAId)
                    && (cpuFrameId[flowSlotB] == flowFrameBId);

                if (canGen) {
                    long bw = (lumaW + 7) / 8;
                    long bh = (lumaH + 7) / 8;
                    MemorySegment vecs = win.asSlice(outOff + 64L, bw * bh * 4L);

                    long tw0 = System.nanoTime();
                    card.fgWarpRgba8(midImage.getPointer(), cpuSlot[flowSlotA], cpuSlot[flowSlotB], vecs,
                        fgW, fgH, lumaW, lumaH, Pvc.FG_WARP_DISOCC | Pvc.FG_WARP_HUD_ZERO);
                    long tw1 = System.nanoTime();
                    lastWarpMs = (tw1 - tw0) * 1e-6;

                    /* Upload fgW x fgH warped mid-frame -> GPU bilinear upscale to full window sw x sh -> present F_{A+0.5}! */
                    curEncoder.writeToTexture(midTex, midImage, 0, 0, 0, 0);
                    blitWithTracy(curEncoder, midView, midPresentView);
                    surface.blitFromTexture(curEncoder, midPresentView);
                    curEncoder.submit();
                    surface.present();
                    totalGenFrames++;
                    if (totalGenFrames == 1L) {
                        LOG.info("phioffload-fg: FIRST 2x MVEX GENERATED FRAME PRESENTED! fg={}x{} flow={}x{} card={}ms warp={}ms moved={}/{}",
                            fgW, fgH, lumaW, lumaH, String.format("%.2f", lastCardMs), String.format("%.2f", lastWarpMs),
                            moved, totalBlk);
                    }

                    /* Adaptive half-frame pacing (only when VSync is OFF; VSync paces on present() natively) */
                    boolean vsync = Boolean.TRUE.equals(mc.options.enableVsync().get());
                    if (!vsync) {
                        double halfMs = Math.min(Math.max(emaRealMs * 0.35 - lastWarpMs, 0.0), 6.0);
                        if (halfMs > 0.25) {
                            LockSupport.parkNanos((long) (halfMs * 1_000_000.0));
                        }
                    }

                    /* Re-acquire swapchain image so Minecraft's own submit()+present() shows full-res real F_B */
                    try {
                        surface.acquireNextTexture();
                    } catch (SurfaceException e) {
                        /* Surface became suboptimal/minimized; Minecraft will reconfigure next frame */
                        resetHistory();
                        return;
                    }
                    curEncoder = RenderSystem.getDevice().createCommandEncoder();
                    realToPresent = realHoldView[holdIdxB];
                } else {
                    if (sceneCut != 0) totalSceneCuts++;
                    else if (fastSkip) totalFastSkips++;
                    else totalStaticSkips++;
                    if (holdIdxB >= 0) {
                        realToPresent = realHoldView[holdIdxB];
                    }
                }
            } else {
                /* Card 0 still working on flow: zero stall, present most recent full-res real frame cleanly */
                totalCardBusySkips++;
                int holdIdxPrev = findRealHold(frameSeq - 1L);
                if (holdIdxPrev >= 0) {
                    realToPresent = realHoldView[holdIdxPrev];
                }
            }
        }

        /* 3. Capture current real frame F_N into full-res realHold[N%3] + downsampled async PBO */
        long curId = ++frameSeq;
        int curHold = (int) (curId % REAL_SLOTS);
        blitWithTracy(curEncoder, srcView, realHoldView[curHold]);
        realHoldId[curHold] = curId;

        int pSlot = pboWriteIdx & (PBO_SLOTS - 1);
        if (!pboInFlight[pSlot]) {
            pboWriteIdx++;
            blitWithTracy(curEncoder, srcView, downView);
            pboInFlight[pSlot] = true;
            pboReady[pSlot] = false;
            pboFrameId[pSlot] = curId;
            final int capturedSlot = pSlot;
            curEncoder.copyTextureToBuffer(downTex, pbo[pSlot], 0L, () -> pboReady[capturedSlot] = true, 0);
        }

        /* 4. Blit chronologically-aligned full-res real frame to swapchain (Minecraft calls submit() + present()) */
        if (surface.isAcquired()) {
            surface.blitFromTexture(curEncoder, realToPresent);
        }
    }

    private static void harvestPboAndLaunchFlow() {
        for (int i = 0; i < PBO_SLOTS; i++) {
            if (pboInFlight[i] && pboReady[i]) {
                long fId = pboFrameId[i];
                int dstSlot = cpuWriteIdx & (CPU_SLOTS - 1);
                cpuWriteIdx++;
                try (GpuBufferSlice.MappedView view = pbo[i].map(true, false)) {
                    MemorySegment mapped = MemorySegment.ofBuffer(view.data());
                    long bytes = (long) fgW * (long) fgH * 4L;
                    MemorySegment.copy(mapped, 0L, cpuSlot[dstSlot], 0L, Math.min(bytes, mapped.byteSize()));
                }
                cpuFrameId[dstSlot] = fId;
                pboInFlight[i] = false;
                pboReady[i] = false;

                /* Launch async Card 0 Partition 1 optical flow if slot is free */
                if (!flowInFlight) {
                    int nextRing = (flowRingSlot + 1) & 3;
                    long baseOff = slotBase(nextRing);
                    long outOff  = baseOff + FLOW_OUT_DELTA;
                    int bw = (lumaW + 7) / 8;
                    int bh = (lumaH + 7) / 8;
                    int lumaBytes = lumaW * lumaH;
                    int totalIn  = (FLOW_LUMA_OFF + lumaBytes + 63) & ~63;
                    int totalOut = (64 + bw * bh * 4 + 63) & ~63;

                    MemorySegment win = card.window();
                    win.asSlice(baseOff, FLOW_LUMA_OFF).fill((byte) 0);
                    /* struct gfx_head (192 bytes) */
                    win.set(JAVA_INT, baseOff + 0,  GFX_MAGIC);
                    win.set(JAVA_INT, baseOff + 4,  GFX_VERSION);
                    win.set(JAVA_INT, baseOff + 8,  GFX_OP_OPTICAL_FLOW);
                    win.set(JAVA_INT, baseOff + 16, lumaW);
                    win.set(JAVA_INT, baseOff + 20, lumaH);
                    win.set(JAVA_INT, baseOff + 32, totalIn);
                    win.set(JAVA_INT, baseOff + 36, totalOut);

                    /* struct gfx_flow_req (64 bytes at baseOff + 192) */
                    int fFlags = FLOW_F_ADAPTIVE
                        | (smoothEnabled ? FLOW_F_SMOOTH : 0)
                        | (needCardReset || lastCpuSlot < 0 ? FLOW_F_RESET : 0);
                    win.set(JAVA_INT, baseOff + 192 + 0,  lumaW);
                    win.set(JAVA_INT, baseOff + 192 + 4,  lumaH);
                    win.set(JAVA_INT, baseOff + 192 + 8,  fFlags);
                    win.set(JAVA_INT, baseOff + 192 + 12, FLOW_LUMA_OFF);

                    long tl0 = System.nanoTime();
                    card.rgbaToLuma(win.asSlice(baseOff + FLOW_LUMA_OFF, lumaBytes),
                        cpuSlot[dstSlot], fgW, fgH, lumaW, lumaH, true);
                    long tl1 = System.nanoTime();
                    lastLumaMs = (tl1 - tl0) * 1e-6;

                    flowRingSlot = nextRing;
                    flowSeq = card.ringSubmit(flowRingSlot, Pvc.K_MC_GFX, 119, 65536L,
                        totalOut, outOff, baseOff, totalIn);
                    flowSlotA = (lastCpuSlot >= 0) ? lastCpuSlot : dstSlot;
                    flowSlotB = dstSlot;
                    flowFrameAId = cpuFrameId[flowSlotA];
                    flowFrameBId = fId;
                    flowInFlight = true;
                    needCardReset = false;
                }
                lastCpuSlot = dstSlot;
                break; /* one readback harvest per frame keeps cadence 1:1 */
            }
        }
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

    private static long slotBase(int slot) {
        return FLOW_SLOT_BASE + (long) (slot & 3) * FLOW_SLOT_STRIDE;
    }

    private static void ensureGpuResources(int sw, int sh) {
        /* 32-aligned fg dims guarantee exact 2x2 AVX2 box downsample (lw = fgW/2, lh = fgH/2, both 16-aligned). */
        int wantFgW = Math.max(480, Math.min(960, ((sw / 2) + 31) & ~31));
        int wantFgH = Math.max(256, Math.min(544, ((sh / 2) + 31) & ~31));
        int wantLw = highQuality ? wantFgW : (wantFgW / 2);
        int wantLh = highQuality ? wantFgH : (wantFgH / 2);

        if (winW == sw && winH == sh && fgW == wantFgW && fgH == wantFgH && lumaW == wantLw && lumaH == wantLh
            && downTex != null && midImage != null) {
            return;
        }

        closeGpuResources();
        winW = sw;
        winH = sh;
        fgW = wantFgW;
        fgH = wantFgH;
        lumaW = wantLw;
        lumaH = wantLh;

        GpuDevice dev = RenderSystem.getDevice();
        for (int i = 0; i < REAL_SLOTS; i++) {
            realHoldTex[i] = dev.createTexture("PhiFG realHold " + i,
                GpuTexture.USAGE_RENDER_ATTACHMENT | GpuTexture.USAGE_TEXTURE_BINDING | GpuTexture.USAGE_COPY_SRC,
                GpuFormat.RGBA8_UNORM, sw, sh, 1, 1);
            realHoldView[i] = dev.createTextureView(realHoldTex[i]);
            realHoldId[i] = 0L;
        }

        downTex = dev.createTexture("PhiFG down",
            GpuTexture.USAGE_RENDER_ATTACHMENT | GpuTexture.USAGE_COPY_SRC,
            GpuFormat.RGBA8_UNORM, fgW, fgH, 1, 1);
        downView = dev.createTextureView(downTex);

        long fgBytes = (long) fgW * (long) fgH * 4L;
        for (int i = 0; i < PBO_SLOTS; i++) {
            final int idx = i;
            pbo[i] = dev.createBuffer(() -> "PhiFG pbo " + idx,
                GpuBuffer.USAGE_COPY_DST | GpuBuffer.USAGE_MAP_READ, fgBytes);
            pboInFlight[i] = false;
            pboReady[i] = false;
            pboFrameId[i] = 0L;
        }

        midImage = new NativeImage(NativeImage.Format.RGBA, fgW, fgH, false);
        midTex = dev.createTexture("PhiFG mid",
            GpuTexture.USAGE_COPY_DST | GpuTexture.USAGE_TEXTURE_BINDING | GpuTexture.USAGE_COPY_SRC,
            GpuFormat.RGBA8_UNORM, fgW, fgH, 1, 1);
        midView = dev.createTextureView(midTex);

        midPresentTex = dev.createTexture("PhiFG midPresent",
            GpuTexture.USAGE_RENDER_ATTACHMENT | GpuTexture.USAGE_TEXTURE_BINDING | GpuTexture.USAGE_COPY_SRC,
            GpuFormat.RGBA8_UNORM, sw, sh, 1, 1);
        midPresentView = dev.createTextureView(midPresentTex);

        cpuArena = Arena.ofShared();
        for (int i = 0; i < CPU_SLOTS; i++) {
            cpuSlot[i] = cpuArena.allocate(fgBytes, 64L);
            cpuFrameId[i] = 0L;
        }
        resetHistory();
        LOG.info("phioffload-fg: initialized Adaptive 2x MVEX Optical-Flow pipeline win={}x{} fg={}x{} flow={}x{} (Card 0 Partition 1)",
            winW, winH, fgW, fgH, lumaW, lumaH);
    }

    private static void resetHistory() {
        activePipeline = false;
        flowInFlight = false;
        needCardReset = true;
        lastCpuSlot = -1;
        lastRealPresentNs = 0L;
        for (int i = 0; i < REAL_SLOTS; i++) realHoldId[i] = 0L;
        for (int i = 0; i < PBO_SLOTS; i++) { pboInFlight[i] = false; pboReady[i] = false; pboFrameId[i] = 0L; }
        for (int i = 0; i < CPU_SLOTS; i++) cpuFrameId[i] = 0L;
    }

    private static void closeGpuResources() {
        for (int i = 0; i < REAL_SLOTS; i++) {
            if (realHoldView[i] != null) { realHoldView[i].close(); realHoldView[i] = null; }
            if (realHoldTex[i] != null)  { realHoldTex[i].close();  realHoldTex[i] = null; }
        }
        if (downView != null) { downView.close(); downView = null; }
        if (downTex != null)  { downTex.close();  downTex = null; }
        for (int i = 0; i < PBO_SLOTS; i++) {
            if (pbo[i] != null) { pbo[i].close(); pbo[i] = null; }
        }
        if (midPresentView != null) { midPresentView.close(); midPresentView = null; }
        if (midPresentTex != null)  { midPresentTex.close();  midPresentTex = null; }
        if (midView != null)  { midView.close();  midView = null; }
        if (midTex != null)   { midTex.close();   midTex = null; }
        if (midImage != null) { midImage.close(); midImage = null; }
        if (cpuArena != null) { cpuArena.close(); cpuArena = null; }
        for (int i = 0; i < CPU_SLOTS; i++) cpuSlot[i] = null;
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
            lastStatus = "phi-fg: ON Partition 1 (118+1 MVEX cores 30..59, Adaptive 2x Optical Flow)";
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
