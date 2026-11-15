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

    public static final int K_POLY30 = 1;
    public static final int K_MC_PERLIN = 48;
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
    private final MethodHandle lock;
    private final MethodHandle unlock;
    private final MethodHandle close;
    private boolean held;

    private Pvc(Arena arena, MemorySegment handle, MemorySegment window, MethodHandle call, MethodHandle callLocked, MethodHandle lock,
        MethodHandle unlock, MethodHandle close) {
        this.arena = arena;
        this.handle = handle;
        this.window = window;
        this.call = call;
        this.callLocked = callLocked;
        this.lock = lock;
        this.unlock = unlock;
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
            FunctionDescriptor request = FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT, JAVA_LONG, JAVA_LONG, JAVA_LONG,
                JAVA_LONG, JAVA_LONG, JAVA_DOUBLE, ADDRESS);
            MethodHandle open = linker.downcallHandle(lib.find("pvc_api_open").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS, JAVA_DOUBLE));
            MethodHandle base = linker.downcallHandle(lib.find("pvc_api_base").orElseThrow(),
                FunctionDescriptor.of(ADDRESS, ADDRESS));
            MethodHandle len = linker.downcallHandle(lib.find("pvc_api_len").orElseThrow(),
                FunctionDescriptor.of(JAVA_LONG, ADDRESS));
            MethodHandle call = linker.downcallHandle(lib.find("pvc_api_call").orElseThrow(), request);
            MethodHandle callLocked = linker.downcallHandle(lib.find("pvc_api_call_locked").orElseThrow(), request);
            MethodHandle lock = linker.downcallHandle(lib.find("pvc_api_lock").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_DOUBLE));
            MethodHandle unlock = linker.downcallHandle(lib.find("pvc_api_unlock").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS));
            MethodHandle close = linker.downcallHandle(lib.find("pvc_api_close").orElseThrow(),
                FunctionDescriptor.ofVoid(ADDRESS));
            MemorySegment path = arena.allocateFrom(windowPath);
            MemorySegment handle = (MemorySegment) open.invokeExact(path, 5.0);
            if (handle.equals(MemorySegment.NULL)) {
                throw new IllegalStateException("no window at " + windowPath + ", or the card's worker is not polling");
            }
            long bytes = (long) len.invokeExact(handle);
            MemorySegment window = ((MemorySegment) base.invokeExact(handle)).reinterpret(bytes);
            return new Pvc(arena, handle, window, call, callLocked, lock, unlock, close);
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
