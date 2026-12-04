package io.github.lasimeri.phioffload.card;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_DOUBLE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.StructLayout;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandle;
import java.util.concurrent.locks.ReentrantLock;

/**
 * The card worker's matrix service (its 120-thread pool) as seen from Java: libpvc.so through the
 * Foreign Function and Memory API. The window is the host memory the card shares; a request names
 * offsets inside it, and every client stages its data at the same place. So an exchange (staging,
 * the request, reading the answer) runs under two locks: LOCK keeps this process's threads apart,
 * and the window's own lock ({@link #lock}) keeps other processes out of the data area.
 */
public final class Pvc implements AutoCloseable {

    /** One reply of the worker: its own clocks, its status, the slices it ran. */
    public record Reply(long seq, long computeNs, long totalNs, long pullNs, long pushNs, int status, int slices) {}

    /** Live 64-byte hardware PMU and GDDR5 resident store telemetry snapshot (VPU_OFF_MC_PMU = 512). */
    public record PmuStats(long vpuInst, long vpuElem, long jobsDone, long residentHits, long ringCompleted,
                           long gddrProgBytes, long gddrCacheBytes) {
        public double avgActiveLanes() {
            return vpuInst > 0 ? (double) vpuElem / (double) vpuInst : 0.0;
        }
    }

    public static final int K_POLY30 = 1;
    public static final int K_MC_PERLIN = 48;
    public static final int K_MC_DP = 49;
    public static final int K_MC_WORLD = 50;
    public static final int K_MC_PIPELINE = 51;
    public static final int K_MC_GAMEPLAY = 52;
    public static final int K_MC_GFX = 55;
    public static final int FG_WARP_DISOCC = 1;
    public static final int FG_WARP_HUD_ZERO = 2;
    public static final int RING_SLOTS = 4;
    /** Disjoint 4 x 60 MiB async ring regions in [128..368) MiB, clear of legacy [1..128) MiB. */
    public static final long RING_BASE = 128L << 20;
    public static final long RING_STRIDE = 60L << 20;
    /** Disjoint control page & bulk window for the separate 118+1 pure 512-bit MVEX GFX worker (cores 30..59). */
    public static final long GFX_CTRL_OFF = 16384L;
    public static final long GFX_DATA_BASE = 512L << 20;
    public static final long GFX_RING_BASE = 640L << 20;
    public static final long OFF_DATA = 1L << 20;
    /** The matrix service's data ends here: from 32 MiB the window belongs to the worker's slots. */
    public static final long DATA_END = 32L << 20;
    public static final long BLOCK = 4096;
    public static final long CHUNK = 128;
    /** One exchange at a time from this process. */
    public static final ReentrantLock LOCK = new ReentrantLock();

    /** struct vpu_reply of card/vpu/vpu_proto.h: 48 bytes. */
    private static final StructLayout REPLY = MemoryLayout.structLayout(
        JAVA_LONG.withName("seq"), JAVA_LONG.withName("compute_ns"), JAVA_LONG.withName("total_ns"),
        JAVA_LONG.withName("pull_ns"), JAVA_LONG.withName("push_ns"), JAVA_INT.withName("status"),
        JAVA_INT.withName("threads"));

    private final Arena arena;
    private final MemorySegment handle;
    private final MemorySegment window;
    private final MethodHandle call;
    private final MethodHandle callLocked;
    private final MethodHandle ringSubmit;
    private final MethodHandle ringPoll;
    private final MethodHandle ringWait;
    private final MethodHandle readPmu;
    private final MethodHandle lock;
    private final MethodHandle unlock;
    private final MethodHandle close;
    private final MethodHandle f16Unpack;
    private final MethodHandle f16HdrToRgba8;
    private final MethodHandle f16HdrToRgba8Scale;
    private final MethodHandle f16HdrPost;
    private final MethodHandle f16RgbaToLuma;
    private final MethodHandle f16FgWarp;
    private boolean held;

    private static volatile MemorySegment sharedF16Pool = MemorySegment.NULL;
    private static final Object F16_POOL_LOCK = new Object();
    private static final ReentrantLock F16_DISPATCH_LOCK = new ReentrantLock();

    private Pvc(Arena arena, MemorySegment handle, MemorySegment window, MethodHandle call, MethodHandle callLocked,
        MethodHandle ringSubmit, MethodHandle ringPoll, MethodHandle ringWait, MethodHandle readPmu,
        MethodHandle lock, MethodHandle unlock, MethodHandle close,
        MethodHandle f16Unpack, MethodHandle f16HdrToRgba8, MethodHandle f16HdrToRgba8Scale, MethodHandle f16HdrPost,
        MethodHandle f16RgbaToLuma, MethodHandle f16FgWarp) {
        this.arena = arena;
        this.handle = handle;
        this.window = window;
        this.call = call;
        this.callLocked = callLocked;
        this.ringSubmit = ringSubmit;
        this.ringPoll = ringPoll;
        this.ringWait = ringWait;
        this.readPmu = readPmu;
        this.lock = lock;
        this.unlock = unlock;
        this.close = close;
        this.f16Unpack = f16Unpack;
        this.f16HdrToRgba8 = f16HdrToRgba8;
        this.f16HdrToRgba8Scale = f16HdrToRgba8Scale;
        this.f16HdrPost = f16HdrPost;
        this.f16RgbaToLuma = f16RgbaToLuma;
        this.f16FgWarp = f16FgWarp;
    }

    /** Opens the default MC worker control page (offset 0) and waits for readiness. */
    public static Pvc open(String library, String windowPath) {
        return openAt(library, windowPath, 0L);
    }

    /** Opens a worker control page at ctrlOff (0 for MC worker, GFX_CTRL_OFF=16384 for separate MVEX GFX worker). */
    @SuppressWarnings("restricted")
    public static Pvc openAt(String library, String windowPath, long ctrlOff) {
        if (REPLY.byteSize() != 48) {
            throw new IllegalStateException("reply layout is " + REPLY.byteSize() + " bytes, the card's is 48");
        }
        Arena arena = Arena.ofShared();
        try {
            Linker linker = Linker.nativeLinker();
            // Anchor libpvc.so to Arena.global(): sharedF16Pool runs 8 persistent worker pthreads inside
            // libpvc.so across Pvc instances, so closing a per-instance arena must never dlclose() the DSO.
            SymbolLookup lib = SymbolLookup.libraryLookup(library, Arena.global());
            FunctionDescriptor request = FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_LONG, JAVA_LONG,
                JAVA_LONG, JAVA_LONG, JAVA_DOUBLE, ADDRESS);
            MethodHandle openAt = linker.downcallHandle(lib.find("pvc_api_open_at").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS, JAVA_LONG, JAVA_DOUBLE));
            MethodHandle base = linker.downcallHandle(lib.find("pvc_api_base").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS));
            MethodHandle len = linker.downcallHandle(lib.find("pvc_api_len").orElseThrow(),
                FunctionDescriptor.of(JAVA_LONG, ADDRESS));
            MethodHandle call = linker.downcallHandle(lib.find("pvc_api_call").orElseThrow(), request);
            MethodHandle callLocked = linker.downcallHandle(lib.find("pvc_api_call_locked").orElseThrow(), request);
            MethodHandle ringSubmit = linker.downcallHandle(lib.find("pvc_api_ring_submit").orElseThrow(),
                FunctionDescriptor.of(JAVA_LONG, ADDRESS, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG));
            MethodHandle ringPoll = linker.downcallHandle(lib.find("pvc_api_ring_poll").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_LONG, ADDRESS));
            MethodHandle ringWait = linker.downcallHandle(lib.find("pvc_api_ring_wait").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_LONG, JAVA_DOUBLE, ADDRESS));
            MethodHandle readPmu = linker.downcallHandle(lib.find("pvc_api_read_pmu").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS));
            MethodHandle lock = linker.downcallHandle(lib.find("pvc_api_lock").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_DOUBLE));
            MethodHandle unlock = linker.downcallHandle(lib.find("pvc_api_unlock").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS));
            MethodHandle close = linker.downcallHandle(lib.find("pvc_api_close").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS));
            MethodHandle f16Create = linker.downcallHandle(lib.find("f16s_pool_create").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, JAVA_INT));
            MethodHandle f16Unpack = linker.downcallHandle(lib.find("f16s_unpack_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, JAVA_LONG, java.lang.foreign.ValueLayout.JAVA_FLOAT,
                    java.lang.foreign.ValueLayout.JAVA_FLOAT, JAVA_INT, ADDRESS));
            MethodHandle f16HdrToRgba8 = linker.downcallHandle(lib.find("f16s_hdr_f16_to_rgba8_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS, JAVA_LONG,
                    java.lang.foreign.ValueLayout.JAVA_FLOAT, JAVA_INT, JAVA_INT));
            MethodHandle f16HdrToRgba8Scale = linker.downcallHandle(lib.find("f16s_hdr_f16_to_rgba8_scale_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT,
                    java.lang.foreign.ValueLayout.JAVA_FLOAT, JAVA_INT, JAVA_INT));
            MethodHandle f16HdrPost = linker.downcallHandle(lib.find("f16s_hdr_f16_post_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT,
                    java.lang.foreign.ValueLayout.JAVA_FLOAT, java.lang.foreign.ValueLayout.JAVA_FLOAT,
                    java.lang.foreign.ValueLayout.JAVA_FLOAT, JAVA_INT, JAVA_INT));
            MethodHandle f16RgbaToLuma = linker.downcallHandle(lib.find("f16s_rgba_to_luma_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT));
            MethodHandle f16FgWarp = linker.downcallHandle(lib.find("f16s_fg_warp_rgba8_parallel").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS, ADDRESS, ADDRESS, ADDRESS, ADDRESS, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT,
                    JAVA_INT, JAVA_INT));
            MemorySegment path = arena.allocateFrom(windowPath);
            MemorySegment handle = (MemorySegment) openAt.invokeExact(path, ctrlOff, 5.0);
            if (handle.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("no window at " + windowPath + " (ctrlOff=" + ctrlOff + "), or worker not polling");
            }
            long bytes = (long) len.invokeExact(handle);
            MemorySegment window = ((MemorySegment) base.invokeExact(handle)).reinterpret(bytes);
            if (sharedF16Pool.equals(MemorySegment.NULL)) {
                synchronized (F16_POOL_LOCK) {
                    if (sharedF16Pool.equals(MemorySegment.NULL)) {
                        sharedF16Pool = (MemorySegment) f16Create.invokeExact(8);
                    }
                }
            }
            return new Pvc(arena, handle, window, call, callLocked, ringSubmit, ringPoll, ringWait, readPmu,
                lock, unlock, close, f16Unpack, f16HdrToRgba8, f16HdrToRgba8Scale, f16HdrPost, f16RgbaToLuma, f16FgWarp);
        } catch (RuntimeException e) {
            arena.close();
            throw e;
        } catch (Throwable t) {
            arena.close();
            throw new IllegalStateException(t);
        }
    }

    /** The shared window: stage inputs here, read outputs here, both with the window's lock held. */
    public MemorySegment window() {
        return window;
    }

    public static long roundUp(long v) {
        return (v + BLOCK - 1) & -BLOCK;
    }

    /** Takes the window's lock for an exchange; throws when another client keeps it for timeoutS. */
    public void lock(double timeoutS) {
        int rc;
        try {
            rc = (int) lock.invokeExact(handle, timeoutS);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
        if (rc != 0) {
            throw new IllegalStateException("another client kept the card's window for " + timeoutS + " s");
        }
        held = true;
    }

    public void unlock() {
        if (!held) {
            return;
        }
        held = false;
        try {
            unlock.invokeExact(handle);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** One request to the pool; blocks until the worker's reply. Uses the lock this object holds, or takes it for the request. */
    public Reply call(int kernel, int threads, long n, long inOff, long outOff, long auxOff, long auxLen, double timeoutS) {
        MethodHandle how = held ? callLocked : call;
        try (Arena local = Arena.ofConfined()) {
            MemorySegment rep = local.allocate(REPLY);
            int rc = (int) how.invokeExact(handle, kernel, threads, n, inOff, outOff, auxOff, auxLen, timeoutS, rep);
            if (rc != 0) {
                throw new IllegalStateException("no reply from the card within " + timeoutS + " s");
            }
            return new Reply(rep.get(JAVA_LONG, 0), rep.get(JAVA_LONG, 8), rep.get(JAVA_LONG, 16), rep.get(JAVA_LONG, 24),
                rep.get(JAVA_LONG, 32), rep.get(JAVA_INT, 40), rep.get(JAVA_INT, 44));
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Base offset in the shared window for async ring slot 0..3 (each slot owns 60 MiB). */
    public static long ringBase(int slot) {
        return RING_BASE + (long) slot * RING_STRIDE;
    }

    /** Submits a request into async ring slot 0..3 and returns its sequence number. */
    public long ringSubmit(int slot, int kernel, int threads, long n, long inOff, long outOff, long auxOff, long auxLen) {
        try {
            long seq = (long) ringSubmit.invokeExact(handle, slot, kernel, threads, n, inOff, outOff, auxOff, auxLen);
            if (seq == 0) {
                throw new IllegalArgumentException("invalid ring slot " + slot);
            }
            return seq;
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Non-blocking poll of async ring slot 0..3; returns null while the card is still working. */
    public Reply ringPoll(int slot, long seq) {
        try (Arena local = Arena.ofConfined()) {
            MemorySegment rep = local.allocate(REPLY);
            int ready = (int) ringPoll.invokeExact(handle, slot, seq, rep);
            if (ready <= 0) {
                return null;
            }
            return new Reply(rep.get(JAVA_LONG, 0), rep.get(JAVA_LONG, 8), rep.get(JAVA_LONG, 16), rep.get(JAVA_LONG, 24),
                rep.get(JAVA_LONG, 32), rep.get(JAVA_INT, 40), rep.get(JAVA_INT, 44));
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Blocks until async ring slot 0..3 echoes seq or throws on timeout. */
    public Reply ringWait(int slot, long seq, double timeoutS) {
        try (Arena local = Arena.ofConfined()) {
            MemorySegment rep = local.allocate(REPLY);
            int rc = (int) ringWait.invokeExact(handle, slot, seq, timeoutS, rep);
            if (rc != 0) {
                throw new IllegalStateException("no ring reply on slot " + slot + " within " + timeoutS + " s");
            }
            return new Reply(rep.get(JAVA_LONG, 0), rep.get(JAVA_LONG, 8), rep.get(JAVA_LONG, 16), rep.get(JAVA_LONG, 24),
                rep.get(JAVA_LONG, 32), rep.get(JAVA_INT, 40), rep.get(JAVA_INT, 44));
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Reads the live 64-byte KNC hardware PMU & GDDR5 resident store counters from VPU_OFF_MC_PMU. */
    public PmuStats readPmu() {
        try (Arena local = Arena.ofConfined()) {
            MemorySegment buf = local.allocate(64, 64);
            readPmu.invokeExact(handle, buf);
            return new PmuStats(buf.get(JAVA_LONG, 0), buf.get(JAVA_LONG, 8), buf.get(JAVA_LONG, 16),
                buf.get(JAVA_LONG, 24), buf.get(JAVA_LONG, 32), buf.get(JAVA_LONG, 40), buf.get(JAVA_LONG, 48));
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Unpacks count FP16 lanes from srcF16 into dstF32 via the shared 8-physical-core AVX2+FMA3+VEX-SSE3+F16C pool. */
    public void unpackF16(MemorySegment dstF32, MemorySegment srcF16, long count) {
        F16_DISPATCH_LOCK.lock();
        try {
            f16Unpack.invokeExact(sharedF16Pool, dstF32, srcF16, count, 1.0f, 0.0f, 0, MemorySegment.NULL);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** Unpacks 3-plane KNC linear HDR FP16 (R,G,B) -> packed RGBA8888 directly into dstRgbaPtr via 8 physical Ryzen cores. */
    @SuppressWarnings("restricted")
    public void hdrF16ToRgba8(long dstRgbaPtr, MemorySegment srcR, MemorySegment srcG, MemorySegment srcB,
                              long nPixels, float exposure, boolean tonemap) {
        F16_DISPATCH_LOCK.lock();
        try {
            MemorySegment dst = MemorySegment.ofAddress(dstRgbaPtr).reinterpret(nPixels * 4L);
            f16HdrToRgba8.invokeExact(sharedF16Pool, dst, srcR, srcG, srcB, nPixels, exposure, tonemap ? 1 : 0, 0);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** Unpacks & scales srcW x srcH KNC HDR FP16 -> full-screen dstW x dstH RGBA8888 across 8 physical Ryzen cores. */
    @SuppressWarnings("restricted")
    public void hdrF16ToRgba8Scaled(long dstRgbaPtr, MemorySegment srcR, MemorySegment srcG, MemorySegment srcB,
                                    int srcW, int srcH, int dstW, int dstH, float exposure, boolean tonemap) {
        F16_DISPATCH_LOCK.lock();
        try {
            MemorySegment dst = MemorySegment.ofAddress(dstRgbaPtr).reinterpret((long) dstW * (long) dstH * 4L);
            f16HdrToRgba8Scale.invokeExact(sharedF16Pool, dst, srcR, srcG, srcB, srcW, srcH, dstW, dstH,
                exposure, tonemap ? 1 : 0, 0);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** Stage 6 complete 8-physical-core pure-VEX post-processor (Bloom + Auto-Exposure + Lux Prism2024 + Vignette + IEC sRGB + ColorGrade + Sharpen2 + 2x upscale). */
    public void hdrF16Post(long dstRgbaPtr, MemorySegment srcR, MemorySegment srcG, MemorySegment srcB,
                           int srcW, int srcH, int dstW, int dstH,
                           float exposure, float bloomStrength, float sharpenStrength, boolean tonemap) {
        hdrF16Post(dstRgbaPtr, srcR, srcG, srcB, srcW, srcH, dstW, dstH,
            exposure, bloomStrength, sharpenStrength, tonemap ? 2 : 0);
    }

    /** Stage 6 post-processor with explicit tonemapMode: 0=raw sRGB, 1=ACES, 2=exact Lux_v1.2 Prism2024+ColorGrade. */
    @SuppressWarnings("restricted")
    public void hdrF16Post(long dstRgbaPtr, MemorySegment srcR, MemorySegment srcG, MemorySegment srcB,
                           int srcW, int srcH, int dstW, int dstH,
                           float exposure, float bloomStrength, float sharpenStrength, int tonemapMode) {
        F16_DISPATCH_LOCK.lock();
        try {
            MemorySegment dst = MemorySegment.ofAddress(dstRgbaPtr).reinterpret((long) dstW * (long) dstH * 4L);
            f16HdrPost.invokeExact(sharedF16Pool, dst, srcR, srcG, srcB, srcW, srcH, dstW, dstH,
                exposure, bloomStrength, sharpenStrength, tonemapMode, 0);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** 8-physical-core pure-VEX RGBA8 -> 8-bit BT.601 luma (1:1 or 2x2 box downsample) directly into DMA hostmem. */
    public void rgbaToLuma(MemorySegment dstLuma, MemorySegment srcRgba, int srcW, int srcH,
                           int dstW, int dstH, boolean nonTemporal) {
        F16_DISPATCH_LOCK.lock();
        try {
            f16RgbaToLuma.invokeExact(sharedF16Pool, dstLuma, srcRgba, srcW, srcH, dstW, dstH, nonTemporal ? 1 : 0);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** 8-physical-core pure-VEX bidirectional optical-flow mid-frame synthesis into dstRgbaPtr (NativeImage). */
    @SuppressWarnings("restricted")
    public void fgWarpRgba8(long dstRgbaPtr, MemorySegment frameA, MemorySegment frameB, MemorySegment vecsXy,
                            int w, int h, int lw, int lh, int flags) {
        MemorySegment dst = MemorySegment.ofAddress(dstRgbaPtr).reinterpret((long) w * (long) h * 4L);
        fgWarpRgba8(dst, frameA, frameB, vecsXy, w, h, lw, lh, flags);
    }

    /** 8-physical-core pure-VEX bidirectional optical-flow mid-frame synthesis into dstRgba MemorySegment. */
    public void fgWarpRgba8(MemorySegment dstRgba, MemorySegment frameA, MemorySegment frameB, MemorySegment vecsXy,
                            int w, int h, int lw, int lh, int flags) {
        F16_DISPATCH_LOCK.lock();
        try {
            f16FgWarp.invokeExact(sharedF16Pool, dstRgba, frameA, frameB, vecsXy, w, h, lw, lh, flags, 0);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            F16_DISPATCH_LOCK.unlock();
        }
    }

    /** Uploads an immutable GDDR5 bank (texture atlas, material LUT, biome LUT) via K_MC_WORLD (WS_OP_PUT_PROG). */
    public long wsPutProg(int slotId, int genId, long stageOff, int payloadLen) {
        if ((payloadLen & 63) != 0 || payloadLen <= 0) {
            throw new IllegalArgumentException("wsPutProg payloadLen must be >0 and 64B-aligned: " + payloadLen);
        }
        long reqLen = 64L + (long) payloadLen;
        long outOff = roundUp(stageOff + reqLen);
        MemorySegment w = window;
        w.asSlice(stageOff, 64L).fill((byte) 0);
        w.set(JAVA_INT, stageOff + 0, 0x5357434D); /* WS_MAGIC "MCWS" */
        w.set(JAVA_INT, stageOff + 4, 1);          /* WS_VERSION */
        w.set(JAVA_INT, stageOff + 8, 1);          /* WS_OP_PUT_PROG */
        w.set(JAVA_INT, stageOff + 12, slotId);
        w.set(JAVA_INT, stageOff + 16, genId);
        w.set(JAVA_INT, stageOff + 20, 0);         /* flags */
        w.set(JAVA_INT, stageOff + 24, payloadLen);
        /* worker.S .Lreq_mc_world: aux_off=stage, aux_len=reqLen, in_off=replyBytes (>=128), out_off=outOff */
        Reply rep = call(K_MC_WORLD, 1, 0L, 128L, outOff, stageOff, reqLen, 15.0);
        if (rep.status() != 0) {
            throw new IllegalStateException("wsPutProg slot=" + slotId + " failed with worker status=" + rep.status());
        }
        int wsStatus = w.get(JAVA_INT, outOff);
        if (wsStatus != 0) {
            throw new IllegalStateException("wsPutProg slot=" + slotId + " failed with ws_reply status=" + wsStatus);
        }
        return w.get(JAVA_LONG, outOff + 24); /* fnv1a64 integrity hash */
    }

    @Override
    public void close() {
        try {
            unlock();
            close.invokeExact(handle);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            arena.close();
        }
    }
}
