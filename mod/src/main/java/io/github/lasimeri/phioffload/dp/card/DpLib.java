package io.github.lasimeri.phioffload.dp.card;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

import io.github.lasimeri.phioffload.card.NativeLib;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.invoke.MethodHandle;

/**
 * libdp.so (src/host/dp_api.c and the density kernels, one build with the worker's own check) through the Foreign Function
 * and Memory API: the arena a program needs over a volume, the program check, and the worker's own check of a request block
 * (dpw_check), run on the host before a request leaves. The layout numbers (sizes and field offsets of the head, a job and a
 * volume) are read from the library at load, so Java restates no offset of a C struct; the sizes it was written for are
 * asserted against them.
 */
public final class DpLib {
    /** Indices of dp_api_layout's answer. */
    static final int L_VOL = 0, L_HEAD = 1, L_JOB = 2, L_MAGIC = 3, L_VERSION = 4, L_MAX_JOBS = 5, L_J_DENSITY = 6, L_H_NJOBS = 7, L_H_JOBS_OFF = 8,
        L_H_TOTAL = 9, L_H_OUT = 10, L_H_SCRATCH = 11, L_J_KIND = 12, L_J_PROG_OFF = 13, L_J_PROG_LEN = 14, L_J_VOL_OFF = 15, L_J_NHOST = 16,
        L_J_OUT_OFF = 17, L_J_OUT_LEN = 18, L_V_N = 19, L_V_NPAD = 20, L_V_SX = 21;
    private static final int LAYOUT_NUMBERS = 22;

    private static DpLib instance;
    private static String failure;

    final int[] layout = new int[LAYOUT_NUMBERS];
    private final MethodHandle arenaBytes;
    private final MethodHandle programOk;
    private final MethodHandle check;
    private final MethodHandle vol;
    private final MethodHandle wsHandle;
    private final MethodHandle pipCheck;
    private final MethodHandle surfaceCheck;
    private final MethodHandle carveCheck;
    private final MethodHandle gpCheck;
    private final MethodHandle gfxCheck;

    private DpLib(MethodHandle arenaBytes, MethodHandle programOk, MethodHandle check, MethodHandle vol, MethodHandle wsHandle,
        MethodHandle pipCheck, MethodHandle surfaceCheck, MethodHandle carveCheck, MethodHandle gpCheck, MethodHandle gfxCheck) {
        this.arenaBytes = arenaBytes;
        this.programOk = programOk;
        this.check = check;
        this.vol = vol;
        this.wsHandle = wsHandle;
        this.pipCheck = pipCheck;
        this.surfaceCheck = surfaceCheck;
        this.carveCheck = carveCheck;
        this.gpCheck = gpCheck;
        this.gfxCheck = gfxCheck;
    }

    /** The library, loaded once; null with the reason in {@link #why()}. */
    @SuppressWarnings("restricted")
    public static synchronized DpLib get() {
        if (instance != null || failure != null) {
            return instance;
        }
        try {
            String path = NativeLib.dpPath();
            if (path == null) {
                failure = NativeLib.dpWhy();
                return null;
            }
            Linker linker = Linker.nativeLinker();
            SymbolLookup lib = SymbolLookup.libraryLookup(path, Arena.global());
            MethodHandle arena = linker.downcallHandle(lib.find("dp_density_arena_bytes").orElseThrow(),
                FunctionDescriptor.of(JAVA_LONG, ADDRESS, JAVA_LONG, ADDRESS));
            MethodHandle ok = linker.downcallHandle(lib.find("dp_api_program_ok").orElseThrow(), FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG));
            MethodHandle chk = linker.downcallHandle(lib.find("dpw_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT));
            MethodHandle v = linker.downcallHandle(lib.find("dp_api_vol").orElseThrow(), FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT, JAVA_INT,
                JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT));
            MethodHandle ws = linker.downcallHandle(lib.find("ws_handle").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, ADDRESS, JAVA_LONG));
            MethodHandle pchk = linker.downcallHandle(lib.find("pip_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT));
            MethodHandle schk = linker.downcallHandle(lib.find("dp_surface_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, ADDRESS, JAVA_LONG));
            MethodHandle cchk = linker.downcallHandle(lib.find("dp_carve_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG));
            MethodHandle gchk = linker.downcallHandle(lib.find("gp_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT));
            MethodHandle gfxchk = linker.downcallHandle(lib.find("gfx_check").orElseThrow(),
                FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT));
            MethodHandle lay = linker.downcallHandle(lib.find("dp_api_layout").orElseThrow(), FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_INT));
            DpLib made = new DpLib(arena, ok, chk, v, ws, pchk, schk, cchk, gchk, gfxchk);
            try (Arena local = Arena.ofConfined()) {
                MemorySegment out = local.allocate(4L * LAYOUT_NUMBERS, 8);
                int n = (int) lay.invokeExact(out, LAYOUT_NUMBERS);
                if (n != LAYOUT_NUMBERS) {
                    throw new IllegalStateException("dp_api_layout gave " + n + " numbers, " + LAYOUT_NUMBERS + " expected");
                }
                for (int i = 0; i < n; i++) {
                    made.layout[i] = out.getAtIndex(JAVA_INT, i);
                }
            }
            int[] l = made.layout;
            if (l[L_VOL] != 64 || l[L_HEAD] != 64 || l[L_JOB] != 64 || l[L_J_DENSITY] != 1) {
                throw new IllegalStateException("the density library's struct sizes are " + l[L_VOL] + "/" + l[L_HEAD] + "/" + l[L_JOB]
                    + ", 64/64/64 expected");
            }
            instance = made;
            return made;
        } catch (RuntimeException e) {
            failure = "the density library did not load: " + e;
            return null;
        } catch (Throwable t) {
            failure = "the density library did not load: " + t;
            return null;
        }
    }

    public static synchronized String why() {
        return failure == null ? "density library loaded" : failure;
    }

    /** Arena bytes of a run of the program over a volume of these sizes, or a negative code. */
    long arenaBytes(MemorySegment program, long len, int sx, int sy, int sz, int x0, int y0, int z0) {
        try (Arena local = Arena.ofConfined()) {
            MemorySegment v = local.allocate(64, 64);
            int rc = (int) vol.invokeExact(v, sx, sy, sz, x0, y0, z0, 1, 1, 1);
            if (rc != 0) {
                return -2;
            }
            return (long) arenaBytes.invokeExact(program, len, v);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    boolean programOk(MemorySegment program, long len) {
        try {
            return (int) programOk.invokeExact(program, len) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Writes the 64-byte volume of dp_vol into at (a native segment of at least 64 bytes). */
    void volume(MemorySegment at, int sx, int sy, int sz, int x0, int y0, int z0) {
        try {
            int rc = (int) vol.invokeExact(at, sx, sy, sz, x0, y0, z0, 1, 1, 1);
            if (rc != 0) {
                throw new IllegalStateException("a volume of " + sx + " x " + sy + " x " + sz + " is outside what the kernels take");
            }
        } catch (RuntimeException e) {
            throw e;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** The worker's own check (dpw_check) of a request block that lies at base in native memory. */
    boolean checkBlock(MemorySegment base, long len, long outBytes, long scratchBytes, int slices) {
        try {
            return (int) check.invokeExact(base, len, outBytes, scratchBytes, slices) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Mirrors a K_MC_WORLD request into host libdp.so so host dpw_check validates resident program handles identically. */
    int wsHandle(MemorySegment req, long reqLen, MemorySegment out, long outLen) {
        try {
            return (int) wsHandle.invokeExact(req, reqLen, out, outLen);
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Validates a Phase 3 K_MC_PIPELINE (kind 51) request block with the worker's own pip_check(). */
    boolean checkPipeline(MemorySegment base, long len, long outBytes, long scratchBytes, int slices) {
        try {
            return (int) pipCheck.invokeExact(base, len, outBytes, scratchBytes, slices) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Validates Phase 3 pure-FP32 MVEX surface PARAMS + CHUNK blocks. */
    boolean checkSurface(MemorySegment params, long plen, MemorySegment chunk, long clen) {
        try {
            return (int) surfaceCheck.invokeExact(params, plen, chunk, clen) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Validates Phase 3 16-lane MVEX carve params block. */
    boolean checkCarve(MemorySegment params, long len) {
        try {
            return (int) carveCheck.invokeExact(params, len) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Validates Phase 4 K_MC_GAMEPLAY (kind 52) request block with the worker's own gp_check(). */
    public boolean checkGameplay(MemorySegment base, long len, long outBytes, long scratchBytes, int slices) {
        try {
            return (int) gpCheck.invokeExact(base, len, outBytes, scratchBytes, slices) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }

    /** Validates pure 512-bit MVEX K_MC_GFX (kind 55) request block with the GFX worker's own gfx_check(). */
    boolean checkGfx(MemorySegment base, long len, long outBytes, long scratchBytes, int slices) {
        try {
            return (int) gfxCheck.invokeExact(base, len, outBytes, scratchBytes, slices) == 0;
        } catch (Throwable t) {
            throw new IllegalStateException(t);
        }
    }
}
