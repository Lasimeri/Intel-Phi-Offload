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
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.RenderPipelines;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Adaptive 2x MVEX Optical-Flow Frame Generation on Xeon Phi 7120A Card 0 Partition 1
 * (phi-vpu-worker-gfx: 118+1 KNC MVEX threads on cores 30..59, -W 16384, GFX_OP_OPTICAL_FLOW = 8)
 * + 8-Physical-Core Pure-VEX Ryzen Host Warp (f16s_rgba_to_luma_parallel & f16s_fg_warp_rgba8_parallel).
 *
 * Split-Cadence, Strictly Monotonic, Zero-Stall Pipeline:
 *   1. beforeGameRender() [right after RenderSystem.executePendingTasks(), BEFORE GameRenderer.render()]:
 *        a) Polls the PREVIOUS frame's Card 0 optical flow (F_{N-3}, F_{N-2}) -- already finished
 *           10+ ms ago while GPU rendered F_{N-1}, eliminating busy-wait sawtooth!
 *        b) Runs 8-core pure-VEX warp (~0.6 ms) + GPU upscale -> presents Gen F_{N-2.5} mid-frame
 *           and re-acquires the swapchain cleanly before GameRenderer.render() runs.
 *        c) Harvests completed async PBO (F_{N-1}) -> 8-core luma (~0.05 ms) -> launches Card 0
 *           optical flow (F_{N-2}, F_{N-1}) so Xeon Phi computes 100% in parallel with GPU render.
 *   2. onSwapchainBlit() [at END of GameRenderer.render()]:
 *        a) Captures full-res real F_N into realHold[4] + async PBO readback for F_N.
 *        b) Blits strictly monotonic full-res real frame F_{N-2.0} (never jumps backwards!).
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

    private static final int REAL_SLOTS = 4;
    private static final int PBO_SLOTS  = 2;
    private static final int CPU_SLOTS  = 4;

    private static volatile boolean enabled = true;
    private static volatile boolean smoothEnabled = true;
    private static volatile boolean highQuality = false; /* false = 2x luma (480x272, ~6 ms); true = 1x (960x544) */
    private static volatile boolean adaptiveMode = true; /* skip gen if real GPU already >285 FPS (<3.5 ms) */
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
    private static final GpuBuffer[] pbo         = new GpuBuffer[PBO_SLOTS];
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

    /* Strictly monotonic presentation cursor (half-frame units: frameId * 2; mid = frameId * 2 - 1) */
    private static long frameSeq;
    private static long lastPresentedHalf;
    private static long pendingRealFrameId;
    private static boolean activePipeline;
    private static long lastRealPresentNs;
    private static long lastAnyPresentNs;
    private static double emaRealMs = 16.67;
    private static double emaDisplayMs = 16.67;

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
            lumaW = 0;
            lumaH = 0;
        }
    }

    public static String statsLine() {
        double realFps = emaRealMs > 0.05 ? 1000.0 / emaRealMs : 0.0;
        double dispFps = emaDisplayMs > 0.05 ? 1000.0 / emaDisplayMs : realFps;
        double ratio = realFps > 0.1 ? dispFps / realFps : 1.0;
        return String.format(
            "%s | real=%.1f FPS -> display=%.1f FPS (%.2fx) | fg=%dx%d flow=%dx%d smooth=%s mode=%s | gen=%d real=%d cuts=%d static=%d busy=%d fast=%d | card=%.2f ms luma=%.2f ms warp=%.2f ms moved=%d/%d lanes=%.2f/16",
            lastStatus, realFps, dispFps, ratio,
            fgW, fgH, lumaW, lumaH, smoothEnabled ? "on" : "off", adaptiveMode ? "adaptive" : "always",
            totalGenFrames, totalRealFrames, totalSceneCuts, totalStaticSkips, totalCardBusySkips, totalFastSkips,
            lastCardMs, lastLumaMs, lastWarpMs, lastMovedBlocks, lastTotalBlocks, lastAvgLanes);
    }

    private static boolean shouldRun(Minecraft mc, GpuSurface surface) {
        return enabled && !MvexRenderer.isEnabled() && mc.level != null && !mc.isPaused()
            && mc.mouseHandler.isMouseGrabbed() && surface != null && surface.isAcquired();
    }

    /**
     * Hook 1: Called inside Minecraft.renderFrame(boolean) right AFTER RenderSystem.executePendingTasks()
     * and right BEFORE GameRenderer.render().
     *   1) Polls the PREVIOUS frame's Card 0 optical flow (already finished while GPU rendered last frame!)
     *   2) Presents generated mid-frame F_{N-2.5} at the midpoint between real presents, then re-acquires surface
     *   3) Harvests the newly completed PBO (F_{N-1}) and launches Card 0 optical flow (F_{N-2}, F_{N-1})
     *      so Card 0 runs 100% in parallel with GameRenderer.render()!
     */
    public static void beforeGameRender(Minecraft mc, GpuSurface surface) {
        if (!shouldRun(mc, surface) || !activePipeline || card == null || midImage == null || midPresentView == null) {
            return;
        }

        /* Step 1: Poll already-in-flight Card 0 optical flow from previous frame (submitted 15..25 ms ago!) */
        if (flowInFlight) {
            Pvc.Reply rep = card.ringPoll(flowRingSlot, flowSeq);
            if (rep == null) {
                /* Wait up to 1.5 ms grace only if Card 0 is right at the finish line, never stall long */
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
                int st        = win.get(JAVA_INT, outOff + 0);
                int hasPrev   = win.get(JAVA_INT, outOff + 20);
                int sceneCut  = win.get(JAVA_INT, outOff + 24);
                int moved     = win.get(JAVA_INT, outOff + 28);
                int totalBlk  = win.get(JAVA_INT, outOff + 32);
                int recGen    = win.get(JAVA_INT, outOff + 40);
                lastMovedBlocks = moved;
                lastTotalBlocks = totalBlk;

                int holdIdxB = findRealHold(flowFrameBId);
                long midHalf = flowFrameBId * 2L - 1L;
                boolean monotonicOk = (midHalf > lastPresentedHalf);
                boolean fastSkip = adaptiveMode && (emaRealMs < adaptiveMinRealMs);
                boolean canGen = (rep.status() == 0) && (st == 0) && (hasPrev == 1)
                    && (sceneCut == 0) && (recGen == 1) && !fastSkip
                    && monotonicOk && (holdIdxB >= 0)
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

                    CommandEncoder enc = RenderSystem.getDevice().createCommandEncoder();
                    enc.writeToTexture(midTex, midImage, 0, 0, 0, 0);
                    blitWithTracy(enc, midView, midPresentView);
                    surface.blitFromTexture(enc, midPresentView);
                    enc.submit();
                    surface.present();

                    recordDisplayPresent(System.nanoTime());
                    lastPresentedHalf = midHalf;
                    pendingRealFrameId = flowFrameBId;
                    totalGenFrames++;
                    if (totalGenFrames == 1L) {
                        LOG.info("phioffload-fg: FIRST SPLIT-CADENCE 2x MVEX FRAME PRESENTED! fg={}x{} flow={}x{} card={}ms warp={}ms moved={}/{}",
                            fgW, fgH, lumaW, lumaH, String.format("%.2f", lastCardMs), String.format("%.2f", lastWarpMs),
                            moved, totalBlk);
                    }

                    /* Re-acquire swapchain cleanly BEFORE GameRenderer.render() runs */
                    try {
                        surface.acquireNextTexture();
                    } catch (SurfaceException e) {
                        resetHistory();
                        return;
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

        /* Step 2: Harvest completed async PBO (F_{N-1}) & launch NEXT Card 0 optical flow BEFORE GPU render! */
        if (!flowInFlight) {
            harvestPboAndLaunchFlow();
        }
    }

    /**
     * Hook 2: Called via @Redirect on GpuSurface.blitFromTexture at the END of Minecraft.renderFrame(boolean).
     * Captures full-res real frame F_N into realHold[4] + async PBO, and presents strictly monotonic
     * full-res real frame F_{N-2.0} (so Minecraft's own submit() + present() finishes cleanly).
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
        recordDisplayPresent(nowNs);
        activePipeline = true;
        totalRealFrames++;

        /* Step 3: Capture current real frame F_N into full-res realHold[4] + downsampled async PBO */
        long curId = ++frameSeq;
        int curHold = (int) (curId % REAL_SLOTS);
        blitWithTracy(encoder, srcView, realHoldView[curHold]);
        realHoldId[curHold] = curId;

        int pSlot = pboWriteIdx & (PBO_SLOTS - 1);
        if (!pboInFlight[pSlot]) {
            pboWriteIdx++;
            blitWithTracy(encoder, srcView, downView);
            pboInFlight[pSlot] = true;
            pboReady[pSlot] = false;
            pboFrameId[pSlot] = curId;
            final int capturedSlot = pSlot;
            encoder.copyTextureToBuffer(downTex, pbo[pSlot], 0L, () -> pboReady[capturedSlot] = true, 0);
        }

        /* Step 4: Choose strictly monotonic full-res real frame to present (NEVER jump backwards!) */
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
            /* During 2-frame startup priming or rare card-busy frame: hold last presented real frame
             * (or present F_1 on the very first frame) so we NEVER jump ahead of an in-flight mid-frame! */
            long holdTarget = lastPresentedHalf / 2L;
            if (holdTarget <= 0L) {
                /* Very first frame F_1: present immediately and anchor cursor */
                realToPresent = realHoldView[curHold];
                lastPresentedHalf = curId * 2L;
            } else {
                int idx = findRealHold(holdTarget);
                if (idx >= 0) {
                    realToPresent = realHoldView[idx];
                } else {
                    /* Fallback only if ring wrapped: advance monotonically to oldest valid held frame */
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
            }
        }
        lastAnyPresentNs = nowNs;
    }

    private static void harvestPboAndLaunchFlow() {
        /* Pick the oldest ready PBO first so frames always flow to Card 0 in strict chronological order */
        int bestIdx = -1;
        long bestId = Long.MAX_VALUE;
        for (int i = 0; i < PBO_SLOTS; i++) {
            if (pboInFlight[i] && pboReady[i] && pboFrameId[i] < bestId) {
                bestId = pboFrameId[i];
                bestIdx = i;
            }
        }
        if (bestIdx < 0) return;

        long fId = pboFrameId[bestIdx];
        int dstSlot = cpuWriteIdx & (CPU_SLOTS - 1);
        cpuWriteIdx++;
        try (GpuBufferSlice.MappedView view = pbo[bestIdx].map(true, false)) {
            MemorySegment mapped = MemorySegment.ofBuffer(view.data());
            long bytes = (long) fgW * (long) fgH * 4L;
            MemorySegment.copy(mapped, 0L, cpuSlot[dstSlot], 0L, Math.min(bytes, mapped.byteSize()));
        }
        cpuFrameId[dstSlot] = fId;
        pboInFlight[bestIdx] = false;
        pboReady[bestIdx] = false;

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
        win.set(JAVA_INT, baseOff + 0,  GFX_MAGIC);
        win.set(JAVA_INT, baseOff + 4,  GFX_VERSION);
        win.set(JAVA_INT, baseOff + 8,  GFX_OP_OPTICAL_FLOW);
        win.set(JAVA_INT, baseOff + 16, lumaW);
        win.set(JAVA_INT, baseOff + 20, lumaH);
        win.set(JAVA_INT, baseOff + 32, totalIn);
        win.set(JAVA_INT, baseOff + 36, totalOut);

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
        lastCpuSlot = dstSlot;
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
        LOG.info("phioffload-fg: initialized Split-Cadence Adaptive 2x MVEX pipeline win={}x{} fg={}x{} flow={}x{} (Card 0 Partition 1)",
            winW, winH, fgW, fgH, lumaW, lumaH);
    }

    private static void resetHistory() {
        activePipeline = false;
        flowInFlight = false;
        needCardReset = true;
        lastCpuSlot = -1;
        lastPresentedHalf = 0L;
        pendingRealFrameId = 0L;
        lastRealPresentNs = 0L;
        lastAnyPresentNs = 0L;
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
