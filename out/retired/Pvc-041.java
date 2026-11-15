package io.github.lasimeri.phioffload.card;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_DOUBLE;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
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
 * offsets inside it. Every caller in this process stages its data at the same place, so a request,
 * from staging to reading the answer, runs under LOCK.
 */
public final class Pvc implements AutoCloseable {

    /** One reply of the worker: its own clocks, its status, the slices it ran. */
    public record Reply(long seq, long computeNs, long totalNs, long pullNs, long pushNs, int status, int slices) {}

    public static final int K_POLY30 = 1;
    public static final int K_MC_PERLIN = 48;
    public static final long OFF_DATA = 1L << 20;
    /** The matrix service's data ends here: from 32 MiB the window belongs to the worker's slots. */
    public static final long DATA_END = 32L << 20;
    public static final long BLOCK = 4096;
    public static final long CHUNK = 128;
    /** One request at a time from this process: staging, the call, reading the answer. */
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
    private final MethodHandle close;

    private Pvc(Arena arena, MemorySegment handle, MemorySegment window, MethodHandle call, MethodHandle close) {
        this.arena = arena;
        this.handle = handle;
        this.window = window;
        this.call = call;
        this.close = close;
    }

    /** Opens the window and waits for the worker; throws when the library, the window or the worker is missing. */
    @SuppressWarnings("restricted")
    public static Pvc open(String library, String windowPath) {
        if (REPLY.byteSize() != 48) {
            throw new IllegalStateException("reply layout is " + REPLY.byteSize() + " bytes, the card's is 48");
        }
        Arena arena = Arena.ofShared();
        try {
            Linker linker = Linker.nativeLinker();
            SymbolLookup lib = SymbolLookup.libraryLookup(library, arena);
            MethodHandle open = linker.downcallHandle(lib.find("pvc_api_open").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS, JAVA_DOUBLE));
            MethodHandle base = linker.downcallHandle(lib.find("pvc_api_base").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS));
            MethodHandle len = linker.downcallHandle(lib.find("pvc_api_len").orElseThrow(),
                FunctionDescriptor.of(JAVA_LONG, ADDRESS));
            MethodHandle call = linker.downcallHandle(lib.find("pvc_api_call").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_LONG,
                    JAVA_LONG, JAVA_DOUBLE, ADDRESS));
            MethodHandle close = linker.downcallHandle(lib.find("pvc_api_close").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS));
            MemorySegment path = arena.allocateFrom(windowPath);
            MemorySegment handle = (MemorySegment) open.invokeExact(path, 5.0);
            if (handle.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("no window at " + windowPath + ", or the card's worker is not polling");
            }
            long bytes = (long) len.invokeExact(handle);
            MemorySegment window = ((MemorySegment) base.invokeExact(handle)).reinterpret(bytes);
            return new Pvc(arena, handle, window, call, close);
        } catch (RuntimeException e) {
            arena.close();
            throw e;
        } catch (Throwable t) {
            arena.close();
            throw new IllegalStateException(t);
        }
    }

    /** The shared window: stage inputs here, read outputs here. */
    public MemorySegment window() {
        return window;
    }

    public static long roundUp(long v) {
        return (v + BLOCK - 1) & -BLOCK;
    }

    /** One request to the pool; blocks until the worker's reply. */
    public Reply call(int kernel, int threads, long n, long inOff, long outOff, long auxOff, long auxLen, double timeoutS) {
        try (Arena local = Arena.ofConfined()) {
            MemorySegment rep = local.allocate(REPLY);
            int rc = (int) call.invokeExact(handle, kernel, threads, n, inOff, outOff, auxOff, auxLen, timeoutS, rep);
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

    /**
     * Perlin volume fills (K_MC_PERLIN): the request block of PerlinRequest in, the floats out, one
     * request. The caller holds LOCK. The answer is in out only when the reply's status is 0.
     */
    public Reply fills(byte[] request, int requestBytes, int nfills, float[] out, int outFloats, int threads) {
        long reqOff = OFF_DATA;
        long outOff = roundUp(reqOff + requestBytes);
        long outBytes = 4L * outFloats;
        if (roundUp(outOff + outBytes) + BLOCK > DATA_END) {
            throw new IllegalArgumentException("a request of " + requestBytes + " bytes and " + outBytes + " bytes of output leaves the matrix data area");
        }
        MemorySegment.copy(request, 0, window, JAVA_BYTE, reqOff, requestBytes);
        Reply rep = call(K_MC_PERLIN, threads, nfills, outBytes, outOff, reqOff, requestBytes, 10.0);
        if (rep.status() == 0) {
            MemorySegment.copy(window, JAVA_FLOAT, outOff, out, 0, outFloats);
        }
        return rep;
    }

    @Override
    public void close() {
        try {
            close.invokeExact(handle);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        } finally {
            arena.close();
        }
    }
}
