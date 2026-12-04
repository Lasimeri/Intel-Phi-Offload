package io.github.lasimeri.phioffload.dp.card;

import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;

import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.concurrent.atomic.LongAdder;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * The request of kind 49 (src/card/dpworker.h) built from the tickets the card thread hands it: head, jobs, each distinct program
 * once, one volume a job, written straight into the window under the window's lock; the worker's own check (dpw_check, from
 * libdp.so) runs on it before the request leaves; the answer's status words and floats go into the tickets' chunk arrays.
 *
 * Mod 0.6.1: one card thread runs one job, and one whole chunk is about 40 ms on one card thread, so the chunks of a request are
 * CUT into pieces, one job a piece, in proportion to how few chunks the request carries (docs/fronts/modglue2.md):
 * <pre>
 *   chunks in the request   pieces a chunk
 *   up to phioffload.dpFine (7)       16 = 2 x 2 columns of 8 blocks x 4 slabs in y
 *   up to phioffload.dpColumns (30)    4 = 2 x 2 columns
 *   more                               1 = the whole chunk
 * </pre>
 * and never more than phioffload.dpJobs (120) jobs a request. A cut is made only where it lies on a cell boundary of the program
 * ({@link Program#cutOkXz}); an axis that allows none stays whole. The pieces are put back into the chunk's float array at copy-out
 * (index y + (x + z * sizeX) * sizeY of the chunk's volume).
 */
public final class DpRunner implements CardLink.Runner {
    static final int K_MC_DP = Pvc.K_MC_DP;
    static final int K_MC_WORLD = Pvc.K_MC_WORLD;
    static final int DPW_PROG_RESIDENT = 0xFFFFFFFF;
    private static final int WS_MAGIC = 0x5357434D;
    private static final int WS_VERSION = 1;
    private static final int WS_OP_PUT_PROG = 1;
    private static final int WS_OP_INIT_CACHE = 2;
    private static final int WS_OP_QUERY = 3;
    private static final int WS_F_DP_PROG = 1;
    private static final int WS_MAX_SLOTS = 64;
    static final DpRunner INSTANCE = new DpRunner();
    /** Most jobs (pieces) in one request, and so the most chunks (whole). */
    static final int MAX_JOBS = Integer.getInteger("phioffload.dpJobs", 240);
    /** The most chunks of a request that are cut into 16 pieces, and into 4. */
    static final int FINE_CHUNKS = Integer.getInteger("phioffload.dpFine", 15);
    static final int COLUMN_CHUNKS = Integer.getInteger("phioffload.dpColumns", 60);
    private static final int SLICES = Integer.getInteger("phioffload.dpSlices", 240);
    private static final int GDDR_CACHE_MB = Integer.getInteger("phioffload.gddrCacheMb", 12288);
    private static final boolean F16_DENSITY = Boolean.parseBoolean(System.getProperty("phioffload.f16Density", "true"));
    private static final int DPW_J_DENSITY_F16 = 3;
    private static final double CALL_SECONDS = Double.parseDouble(System.getProperty("phioffload.callSeconds", "10"));

    /** The cuts of a mode: columns along x and z, slabs along y (the most wanted; fewer when the program's cells or the sizes forbid). */
    static final int[] WANT_COLUMNS = {2, 2, 1};
    static final int[] WANT_SLABS = {4, 1, 1};
    static final String[] MODE_NAME = {"16 pieces", "4 pieces", "whole"};

    /** One chunk's cut: parts along each axis and the piece's sizes. */
    static final class Cut {
        final int nx, ny, nz;
        final int sx, sy, sz;
        /** Scratch bytes one slice needs for a piece, or -1 when the kernels refuse the piece. */
        final long arena;

        Cut(int nx, int ny, int nz, int sx, int sy, int sz, long arena) {
            this.nx = nx;
            this.ny = ny;
            this.nz = nz;
            this.sx = sx;
            this.sy = sy;
            this.sz = sz;
            this.arena = arena;
        }

        int pieces() {
            return nx * ny * nz;
        }

        long pieceOutBytes() {
            return pieceOutBytes(false);
        }

        long pieceOutBytes(boolean f16) {
            long n = (long) sx * sy * sz;
            return f16 ? up64(2L * ((n + 31L) & ~31L)) : up64(npad4(n));
        }

        long pieceScratch(boolean f16) {
            return f16 ? (arena + npad4((long) sx * sy * sz)) : arena;
        }
    }

    /** What a ticket carries: the chunk volume to compute and where its floats go. */
    static final class Job {
        final Program program;
        final DensityVolume volume;
        final float[] out;
        /** The worker's status word for the chunk (the first piece's that is not 0), valid once the ticket is finished without error. */
        volatile int status = Integer.MIN_VALUE;
        private final Cut[] cuts = new Cut[3];

        Job(Program program, DensityVolume volume, float[] out) {
            this.program = program;
            this.volume = volume;
            this.out = out;
        }

        /** The cut of this chunk in a mode, made once. Card thread only. */
        Cut cut(int mode) {
            Cut c = cuts[mode];
            if (c == null) {
                c = cutOf(program, volume, WANT_COLUMNS[mode], WANT_SLABS[mode]);
                cuts[mode] = c;
            }
            return c;
        }
    }

    static final LongAdder REQUESTS = new LongAdder();
    static final LongAdder JOBS = new LongAdder();
    static final LongAdder CHUNKS = new LongAdder();
    static final LongAdder FLOATS = new LongAdder();
    static final LongAdder BYTES = new LongAdder();
    static final LongAdder STAGE_NS = new LongAdder();
    static final LongAdder CALL_NS = new LongAdder();
    static final LongAdder COPY_NS = new LongAdder();
    static final LongAdder CARD_COMPUTE_NS = new LongAdder();
    static final LongAdder CARD_PULL_NS = new LongAdder();
    static final LongAdder CARD_PUSH_NS = new LongAdder();
    static final LongAdder CARD_TOTAL_NS = new LongAdder();
    static final LongAdder QUEUED_NS = new LongAdder();
    static final LongAdder BAD_STATUS = new LongAdder();
    /** By mode: requests, chunks, pieces, the card's compute time, the whole round trip. */
    static final LongAdder[] MODE_REQUESTS = adders(3);
    static final LongAdder[] MODE_CHUNKS = adders(3);
    static final LongAdder[] MODE_PIECES = adders(3);
    static final LongAdder[] MODE_COMPUTE_NS = adders(3);
    static final LongAdder[] MODE_CALL_NS = adders(3);
    /** Chunks cut less finely than their request's mode asked, because the program's cells or the volume's sizes forbid the cut. */
    static final LongAdder DEGRADED = new LongAdder();
    static final LongAdder RESIDENT_UPLOADS = new LongAdder();
    static final LongAdder RESIDENT_REQUESTS = new LongAdder();
    static final LongAdder RESIDENT_BYTES_SAVED = new LongAdder();
    private static volatile Pvc.PmuStats lastPmu;

    /* Per-Pvc connection GDDR5 resident worldstore & 4-slot ring state (card thread only). */
    private static Pvc worldOwner;
    private static int worldSupport; /* 0 = unknown, 1 = Phase 1 card worker, -1 = legacy worker */
    private static final IdentityHashMap<Program, Integer> RESIDENT_HANDLES = new IdentityHashMap<>();
    private static int nextWorldSlot;
    private static int worldGen = 1;
    private static int ringSlot;
    private static java.lang.foreign.Arena unpackArena;
    private static MemorySegment unpackBuf;

    private static MemorySegment ensureUnpackBuf(long floats) {
        long need = Math.max(4096L, floats * 4L);
        if (unpackBuf == null || unpackBuf.byteSize() < need) {
            if (unpackArena != null) {
                unpackArena.close();
            }
            unpackArena = java.lang.foreign.Arena.ofShared();
            unpackBuf = unpackArena.allocate(need, 64);
        }
        return unpackBuf;
    }

    private DpRunner() {}

    private static int packResident(int slot, int gen) {
        return (gen << 16) | (slot & 0xFFFF);
    }

    private static void ensureWorldstore(Pvc card, DpLib lib) {
        if (worldOwner == card && worldSupport != 0) {
            return;
        }
        worldOwner = card;
        worldSupport = -1;
        RESIDENT_HANDLES.clear();
        nextWorldSlot = 0;
        worldGen = (worldGen % 65000) + 1;
        ringSlot = 0;
        if (card.window().byteSize() < Pvc.RING_BASE + (long) Pvc.RING_SLOTS * Pvc.RING_STRIDE) {
            return;
        }
        MemorySegment window = card.window();
        long auxOff = Pvc.OFF_DATA;
        long outOff = Pvc.roundUp(auxOff + 4096L);
        window.asSlice(auxOff, 64).fill((byte) 0);
        window.set(JAVA_INT, auxOff, WS_MAGIC);
        window.set(JAVA_INT, auxOff + 4, WS_VERSION);
        window.set(JAVA_INT, auxOff + 8, WS_OP_QUERY);
        Pvc.Reply rep = card.call(K_MC_WORLD, 1, 1, 4096L, outOff, auxOff, 64L, CALL_SECONDS);
        if (rep.status() != 0 || window.get(JAVA_INT, outOff) != 0) {
            return;
        }
        worldSupport = 1;
        long existingCache = window.get(java.lang.foreign.ValueLayout.JAVA_LONG, outOff + 40);
        int reqMb = Math.min(GDDR_CACHE_MB, 12288);
        if (GDDR_CACHE_MB > 0 && existingCache < (long) reqMb * 1048576L) {
            window.asSlice(auxOff, 64).fill((byte) 0);
            window.set(JAVA_INT, auxOff, WS_MAGIC);
            window.set(JAVA_INT, auxOff + 4, WS_VERSION);
            window.set(JAVA_INT, auxOff + 8, WS_OP_INIT_CACHE);
            window.set(JAVA_INT, auxOff + 28, reqMb);
            window.set(JAVA_INT, auxOff + 32, 262144);
            card.call(K_MC_WORLD, 1, 1, 4096L, outOff, auxOff, 64L, CALL_SECONDS);
        }
        lastPmu = card.readPmu();
    }

    /** Eagerly initializes the 12 GiB GDDR5 WorldStore chunk slab cache on Card 0 at server start. Caller holds Pvc.LOCK and card.lock. */
    public static String initWorldstore(Pvc card) {
        if (card.window().byteSize() < Pvc.RING_BASE + (long) Pvc.RING_SLOTS * Pvc.RING_STRIDE) {
            return "gddr worldstore: window too small (" + card.window().byteSize() + " B)";
        }
        MemorySegment window = card.window();
        long auxOff = Pvc.OFF_DATA;
        long outOff = Pvc.roundUp(auxOff + 4096L);
        window.asSlice(auxOff, 64).fill((byte) 0);
        window.set(JAVA_INT, auxOff, WS_MAGIC);
        window.set(JAVA_INT, auxOff + 4, WS_VERSION);
        window.set(JAVA_INT, auxOff + 8, WS_OP_QUERY);
        Pvc.Reply rep = card.call(K_MC_WORLD, 1, 1, 4096L, outOff, auxOff, 64L, CALL_SECONDS);
        if (rep.status() != 0 || window.get(JAVA_INT, outOff) != 0) {
            return "gddr worldstore: query failed (card=" + rep.status() + ", ws=" + window.get(JAVA_INT, outOff) + ")";
        }
        int reqMb = Math.min(GDDR_CACHE_MB, 12288);
        long capBytes = window.get(java.lang.foreign.ValueLayout.JAVA_LONG, outOff + 40);
        long slabs = window.get(java.lang.foreign.ValueLayout.JAVA_LONG, outOff + 48);
        int huge = window.get(JAVA_INT, outOff + 20);
        if (reqMb > 0 && capBytes < (long) reqMb * 1048576L) {
            window.asSlice(auxOff, 64).fill((byte) 0);
            window.set(JAVA_INT, auxOff, WS_MAGIC);
            window.set(JAVA_INT, auxOff + 4, WS_VERSION);
            window.set(JAVA_INT, auxOff + 8, WS_OP_INIT_CACHE);
            window.set(JAVA_INT, auxOff + 28, reqMb);
            window.set(JAVA_INT, auxOff + 32, 262144);
            Pvc.Reply irep = card.call(K_MC_WORLD, 1, 1, 4096L, outOff, auxOff, 64L, CALL_SECONDS);
            int wsSt = window.get(JAVA_INT, outOff);
            if (irep.status() != 0 || wsSt != 0) {
                return "gddr worldstore: init " + reqMb + " MiB failed (card=" + irep.status() + ", ws=" + wsSt + ")";
            }
            capBytes = window.get(java.lang.foreign.ValueLayout.JAVA_LONG, outOff + 40);
            slabs = window.get(java.lang.foreign.ValueLayout.JAVA_LONG, outOff + 48);
            huge = window.get(JAVA_INT, outOff + 20);
        }
        lastPmu = card.readPmu();
        return String.format("gddr worldstore: %d MiB (%d slabs x 256 KiB, huge=%d)", capBytes >> 20, slabs, huge);
    }

    private static Integer uploadProgram(Pvc card, DpLib lib, Program p) {
        Integer have = RESIDENT_HANDLES.get(p);
        if (have != null) {
            return have;
        }
        if (worldSupport != 1 || nextWorldSlot >= WS_MAX_SLOTS) {
            return null;
        }
        long paddedLen = up64(p.length);
        long reqBytes = 64L + paddedLen;
        long auxOff = Pvc.OFF_DATA;
        long outOff = Pvc.roundUp(auxOff + reqBytes);
        if (outOff + 4096L > Pvc.DATA_END) {
            return null;
        }
        int slot = nextWorldSlot;
        int gen = worldGen;
        MemorySegment window = card.window();
        window.asSlice(auxOff, reqBytes).fill((byte) 0);
        window.set(JAVA_INT, auxOff, WS_MAGIC);
        window.set(JAVA_INT, auxOff + 4, WS_VERSION);
        window.set(JAVA_INT, auxOff + 8, WS_OP_PUT_PROG);
        window.set(JAVA_INT, auxOff + 12, slot);
        window.set(JAVA_INT, auxOff + 16, gen);
        window.set(JAVA_INT, auxOff + 20, WS_F_DP_PROG);
        window.set(JAVA_INT, auxOff + 24, (int) paddedLen);
        MemorySegment.copy(p.segment, 0, window, auxOff + 64L, p.length);
        Pvc.Reply rep = card.call(K_MC_WORLD, 1, 1, 4096L, outOff, auxOff, reqBytes, CALL_SECONDS);
        if (rep.status() != 0 || window.get(JAVA_INT, outOff) != 0) {
            return null;
        }
        try (java.lang.foreign.Arena local = java.lang.foreign.Arena.ofConfined()) {
            MemorySegment hostOut = local.allocate(128, 64);
            if (lib.wsHandle(window.asSlice(auxOff, reqBytes), reqBytes, hostOut, 128L) != 0) {
                return null;
            }
        }
        nextWorldSlot++;
        int packed = packResident(slot, gen);
        RESIDENT_HANDLES.put(p, packed);
        RESIDENT_UPLOADS.increment();
        return packed;
    }

    private static LongAdder[] adders(int n) {
        LongAdder[] a = new LongAdder[n];
        for (int i = 0; i < n; i++) {
            a[i] = new LongAdder();
        }
        return a;
    }

    private static long up64(long v) {
        return (v + 63) & -64L;
    }

    private static long npad4(long n) {
        return 4L * ((n + 15L) & ~15L);
    }

    /** The mode (index into the tables above) for a request of this many chunks. */
    static int modeFor(int chunks) {
        int m = chunks <= FINE_CHUNKS ? 0 : chunks <= COLUMN_CHUNKS ? 1 : 2;
        while (m < 2 && (long) chunks * WANT_COLUMNS[m] * WANT_COLUMNS[m] * WANT_SLABS[m] > MAX_JOBS) {
            m++;
        }
        return m;
    }

    /** The parts along one axis (at most want, a divisor of size) whose every cut lies where ok says; 1 when none does. */
    private static int parts(int min, int size, int want, java.util.function.IntPredicate ok) {
        for (int p = want; p > 1; p--) {
            if (size % p != 0) {
                continue;
            }
            int each = size / p;
            boolean good = true;
            for (int k = 1; k < p && good; k++) {
                good = ok.test(min + k * each);
            }
            if (good) {
                return p;
            }
        }
        return 1;
    }

    /**
     * The cut of one chunk volume into columns (x and z) and slabs (y). Every cut lies on a cell boundary of the program, in absolute
     * block coordinates (the game's lattice of cell corners is a multiple of the cell size: dp_vol_derive), so a piece's interpolated
     * lattice is the whole volume's, cut. A volume with steps other than 1 is never cut. If the kernels refuse the pieces the chunk is whole.
     */
    static Cut cutOf(Program p, DensityVolume v, int columns, int slabs) {
        int nx = 1;
        int nz = 1;
        int ny = 1;
        boolean plain = v.stepBlockX() == 1 && v.stepBlockY() == 1 && v.stepBlockZ() == 1;
        if (plain && (columns > 1 || slabs > 1)) {
            nx = parts(v.minBlockX(), v.sizeX(), columns, p::cutOkXz);
            nz = parts(v.minBlockZ(), v.sizeZ(), columns, p::cutOkXz);
            ny = parts(v.minBlockY(), v.sizeY(), slabs, p::cutOkY);
        }
        if (nx * ny * nz > 1) {
            long a = p.arena(v.sizeX() / nx, v.sizeY() / ny, v.sizeZ() / nz);
            if (a >= 0) {
                return new Cut(nx, ny, nz, v.sizeX() / nx, v.sizeY() / ny, v.sizeZ() / nz, a);
            }
        }
        return new Cut(1, 1, 1, v.sizeX(), v.sizeY(), v.sizeZ(), p.arena(v.sizeX(), v.sizeY(), v.sizeZ()));
    }

    /** The sizes of a request over these tickets (the mode follows from their number): jobs, block bytes, output bytes, slice scratch (-1: refused), mode. */
    private static long[] sizes(List<CardLink.Ticket> batch, CardLink.Ticket extra, boolean f16) {
        int n = batch.size() + (extra == null ? 0 : 1);
        int mode = modeFor(n);
        IdentityHashMap<Program, Boolean> seen = new IdentityHashMap<>();
        long progs = 0;
        long jobs = 0;
        long piecesOut = 0;
        long scratch = 0;
        boolean refused = false;
        for (int i = 0; i < n; i++) {
            CardLink.Ticket t = i < batch.size() ? batch.get(i) : extra;
            Job j = (Job) t.payload;
            if (seen.put(j.program, Boolean.TRUE) == null) {
                progs += up64(j.program.length);
            }
            Cut c = j.cut(mode);
            jobs += c.pieces();
            piecesOut += (long) c.pieces() * c.pieceOutBytes(f16);
            if (c.arena < 0) {
                refused = true;
            }
            scratch = Math.max(scratch, c.pieceScratch(f16));
        }
        long out = up64(4L * jobs) + piecesOut;
        return new long[] {jobs, 64 + 64L * jobs + progs + 64L * jobs, out, refused ? -1 : scratch, mode};
    }

    @Override
    public int maxTickets() {
        return MAX_JOBS;
    }

    @Override
    public boolean fits(List<CardLink.Ticket> batch, CardLink.Ticket next) {
        boolean f16 = F16_DENSITY && worldSupport == 1;
        long[] s = sizes(batch, next, f16);
        long budget = worldSupport == 1 ? Pvc.RING_STRIDE : (Pvc.DATA_END - Pvc.OFF_DATA);
        return s[0] <= MAX_JOBS && Pvc.roundUp(s[1]) + Pvc.roundUp(s[2]) + Pvc.BLOCK <= budget;
    }

    @Override
    public String run(List<CardLink.Ticket> batch, Pvc card) {
        long t0 = System.nanoTime();
        DpLib lib = DpLib.get();
        if (lib == null) {
            return DpLib.why();
        }
        ensureWorldstore(card, lib);
        boolean useF16 = F16_DENSITY && worldSupport == 1;
        int n = batch.size();
        long[] s = sizes(batch, null, useF16);
        if (s[3] < 0) {
            return "the kernels refuse a program over its chunk volume";
        }
        int jobs = (int) s[0];
        int mode = (int) s[4];
        long outBytes = s[2];
        long scratchSlice = s[3];
        if (jobs > MAX_JOBS) {
            return "a request of " + jobs + " jobs is more than the " + MAX_JOBS + " this mod sends";
        }
        /* Attempt GDDR5 resident program handles for all programs in this batch */
        IdentityHashMap<Program, Integer> resident = null;
        long savedProgBytes = 0;
        if (worldSupport == 1) {
            resident = new IdentityHashMap<>();
            for (int i = 0; i < n; i++) {
                Program p = ((Job) batch.get(i).payload).program;
                if (!resident.containsKey(p)) {
                    Integer h = uploadProgram(card, lib, p);
                    if (h == null) {
                        resident = null;
                        break;
                    }
                    resident.put(p, h);
                    savedProgBytes += up64(p.length);
                }
            }
        }
        boolean useRing = resident != null;
        long total = useRing ? (s[1] - savedProgBytes) : s[1];
        long slotLimit = useRing ? Pvc.RING_STRIDE : (Pvc.DATA_END - Pvc.OFF_DATA);
        if (Pvc.roundUp(total) + Pvc.roundUp(outBytes) + Pvc.BLOCK > slotLimit) {
            return "a request of " + total + " bytes and " + outBytes + " bytes of output is larger than the card's data area";
        }
        int slices = Math.max(1, Math.min(jobs, SLICES));
        long scratch = (long) slices * scratchSlice;
        MemorySegment window = card.window();
        int slot = useRing ? (ringSlot++ & (Pvc.RING_SLOTS - 1)) : -1;
        long reqOff = useRing ? Pvc.ringBase(slot) : Pvc.OFF_DATA;
        long outOff = Pvc.roundUp(reqOff + total);
        int[] l = lib.layout;
        long jobsOff = 64;
        window.asSlice(reqOff, jobsOff + 64L * jobs).fill((byte) 0);
        long progAt = jobsOff + 64L * jobs;
        long volAt = progAt;
        IdentityHashMap<Program, Long> placed = useRing ? null : new IdentityHashMap<>();
        if (!useRing) {
            for (int i = 0; i < n; i++) {
                Program p = ((Job) batch.get(i).payload).program;
                if (!placed.containsKey(p)) {
                    placed.put(p, volAt);
                    MemorySegment.copy(p.segment, 0, window, reqOff + volAt, p.length);
                    volAt += up64(p.length);
                }
            }
        }
        long outAt = up64(4L * jobs);
        int[] firstJob = new int[n];
        long[] firstOut = new long[n];
        int ji = 0;
        long pieceCount = 0;
        for (int i = 0; i < n; i++) {
            Job j = (Job) batch.get(i).payload;
            DensityVolume v = j.volume;
            Cut c = j.cut(mode);
            firstJob[i] = ji;
            firstOut[i] = outAt;
            if (c.pieces() < WANT_COLUMNS[mode] * WANT_COLUMNS[mode] * WANT_SLABS[mode]) {
                DEGRADED.increment();
            }
            for (int pz = 0; pz < c.nz; pz++) {
                for (int px = 0; px < c.nx; px++) {
                    for (int py = 0; py < c.ny; py++, ji++) {
                        long jo = reqOff + jobsOff + 64L * ji;
                        long vo = volAt + 64L * ji;
                        lib.volume(window.asSlice(reqOff + vo, 64), c.sx, c.sy, c.sz, v.minBlockX() + px * c.sx, v.minBlockY() + py * c.sy,
                            v.minBlockZ() + pz * c.sz);
                        window.set(JAVA_INT, jo + l[DpLib.L_J_KIND], useF16 ? DPW_J_DENSITY_F16 : l[DpLib.L_J_DENSITY]);
                        if (useRing) {
                            window.set(JAVA_INT, jo + l[DpLib.L_J_PROG_OFF], DPW_PROG_RESIDENT);
                            window.set(JAVA_INT, jo + l[DpLib.L_J_PROG_LEN], resident.get(j.program));
                        } else {
                            window.set(JAVA_INT, jo + l[DpLib.L_J_PROG_OFF], (int) (long) placed.get(j.program));
                            window.set(JAVA_INT, jo + l[DpLib.L_J_PROG_LEN], (int) j.program.length);
                        }
                        window.set(JAVA_INT, jo + l[DpLib.L_J_VOL_OFF], (int) vo);
                        window.set(JAVA_INT, jo + l[DpLib.L_J_NHOST], 0);
                        window.set(JAVA_INT, jo + l[DpLib.L_J_OUT_OFF], (int) outAt);
                        long pob = c.pieceOutBytes(useF16);
                        window.set(JAVA_INT, jo + l[DpLib.L_J_OUT_LEN], (int) pob);
                        outAt += pob;
                    }
                }
            }
            pieceCount += c.pieces();
        }
        if (ji != jobs) {
            return "internal: " + ji + " jobs written, " + jobs + " counted";
        }
        long ho = reqOff;
        window.set(JAVA_INT, ho, l[DpLib.L_MAGIC]);
        window.set(JAVA_INT, ho + 4, l[DpLib.L_VERSION]);
        window.set(JAVA_INT, ho + l[DpLib.L_H_NJOBS], jobs);
        window.set(JAVA_INT, ho + l[DpLib.L_H_JOBS_OFF], (int) jobsOff);
        window.set(JAVA_INT, ho + l[DpLib.L_H_TOTAL], (int) total);
        window.set(JAVA_INT, ho + l[DpLib.L_H_OUT], (int) outBytes);
        window.set(JAVA_INT, ho + l[DpLib.L_H_SCRATCH], (int) scratchSlice);
        if (outAt != outBytes) {
            return "internal: output layout " + outAt + " differs from the sum " + outBytes;
        }
        if (!lib.checkBlock(window.asSlice(reqOff, total), total, outBytes, scratch, slices)) {
            return "the worker's own check (dpw_check, host build) refuses the request block of " + jobs + " jobs (" + n + " chunks)";
        }
        long t1 = System.nanoTime();
        Pvc.Reply rep;
        if (useRing) {
            long seq = card.ringSubmit(slot, K_MC_DP, slices, scratch, outBytes, outOff, reqOff, total);
            rep = card.ringWait(slot, seq, CALL_SECONDS);
            RESIDENT_REQUESTS.increment();
            RESIDENT_BYTES_SAVED.add(savedProgBytes);
            lastPmu = card.readPmu();
        } else {
            rep = card.call(K_MC_DP, slices, scratch, outBytes, outOff, reqOff, total, CALL_SECONDS);
        }
        long t2 = System.nanoTime();
        if (rep.status() != 0) {
            return "the card answered status " + rep.status() + " to a density request of " + jobs + " jobs (" + n + " chunks)";
        }
        long floats = 0;
        for (int i = 0; i < n; i++) {
            Job j = (Job) batch.get(i).payload;
            Cut c = j.cut(mode);
            DensityVolume v = j.volume;
            int chunkStatus = 0;
            long at = firstOut[i];
            int k = firstJob[i];
            int bigX = v.sizeX();
            int bigY = v.sizeY();
            for (int pz = 0; pz < c.nz; pz++) {
                for (int px = 0; px < c.nx; px++) {
                    for (int py = 0; py < c.ny; py++, k++) {
                        int st = window.get(JAVA_INT, outOff + 4L * k);
                        long pob = c.pieceOutBytes(useF16);
                        if (st != 0) {
                            chunkStatus = chunkStatus == 0 ? st : chunkStatus;
                            at += pob;
                            continue;
                        }
                        long pfloats = (long) c.sx * c.sy * c.sz;
                        MemorySegment srcSeg = window;
                        long srcBase = outOff + at;
                        if (useF16) {
                            MemorySegment tmp = ensureUnpackBuf(pfloats);
                            card.unpackF16(tmp, window.asSlice(outOff + at, pob), pfloats);
                            srcSeg = tmp;
                            srcBase = 0L;
                        }
                        if (c.pieces() == 1) {
                            MemorySegment.copy(srcSeg, JAVA_FLOAT, srcBase, j.out, 0, v.size());
                        } else {
                            for (int z = 0; z < c.sz; z++) {
                                for (int x = 0; x < c.sx; x++) {
                                    long src = srcBase + 4L * (((long) z * c.sx + x) * c.sy);
                                    int dst = py * c.sy + ((px * c.sx + x) + (pz * c.sz + z) * bigX) * bigY;
                                    MemorySegment.copy(srcSeg, JAVA_FLOAT, src, j.out, dst, c.sy);
                                }
                            }
                        }
                        floats += pfloats;
                        at += pob;
                    }
                }
            }
            j.status = chunkStatus;
            if (chunkStatus != 0) {
                BAD_STATUS.increment();
            }
        }
        long t3 = System.nanoTime();
        REQUESTS.increment();
        JOBS.add(jobs);
        CHUNKS.add(n);
        FLOATS.add(floats);
        BYTES.add(total);
        STAGE_NS.add(t1 - t0);
        CALL_NS.add(t2 - t1);
        COPY_NS.add(t3 - t2);
        CARD_COMPUTE_NS.add(rep.computeNs());
        CARD_PULL_NS.add(rep.pullNs());
        CARD_PUSH_NS.add(rep.pushNs());
        CARD_TOTAL_NS.add(rep.totalNs());
        MODE_REQUESTS[mode].increment();
        MODE_CHUNKS[mode].add(n);
        MODE_PIECES[mode].add(pieceCount);
        MODE_COMPUTE_NS[mode].add(rep.computeNs());
        MODE_CALL_NS[mode].add(t2 - t1);
        for (CardLink.Ticket t : batch) {
            QUEUED_NS.add(t0 - t.submittedNs());
        }
        return null;
    }

    /** Counters for a gate, per mode (16 pieces, 4 pieces, whole): requests, chunks, pieces; then the chunks cut less finely than asked. */
    static long[] modeCounts() {
        long[] r = new long[10];
        for (int m = 0; m < 3; m++) {
            r[3 * m] = MODE_REQUESTS[m].sum();
            r[3 * m + 1] = MODE_CHUNKS[m].sum();
            r[3 * m + 2] = MODE_PIECES[m].sum();
        }
        r[9] = DEGRADED.sum();
        return r;
    }

    static List<String> report() {
        List<String> out = new ArrayList<>();
        long r = Math.max(1, REQUESTS.sum());
        long c = Math.max(1, CHUNKS.sum());
        out.add(String.format("density requests (kind 49): %d carrying %d chunks (%.2f a request) as %d pieces (%.2f a request, %.2f a chunk), %.0f floats and %.1f kB a request; "
            + "chunks with a bad status %d; cut less finely than asked %d; thresholds: up to %d chunks 16 pieces, up to %d chunks 4 pieces, else whole, at most %d jobs",
            REQUESTS.sum(), CHUNKS.sum(), (double) CHUNKS.sum() / r, JOBS.sum(), (double) JOBS.sum() / r, (double) JOBS.sum() / c, (double) FLOATS.sum() / r,
            BYTES.sum() / 1e3 / r, BAD_STATUS.sum(), DEGRADED.sum(), FINE_CHUNKS, COLUMN_CHUNKS, MAX_JOBS));
        for (int m = 0; m < 3; m++) {
            long mr = Math.max(1, MODE_REQUESTS[m].sum());
            out.add(String.format("  density requests cut as %-9s: %6d requests, %.2f chunks and %.2f pieces a request, the card's compute %.3f ms a request, round trip %.3f ms",
                MODE_NAME[m], MODE_REQUESTS[m].sum(), (double) MODE_CHUNKS[m].sum() / mr, (double) MODE_PIECES[m].sum() / mr, MODE_COMPUTE_NS[m].sum() / 1e6 / mr,
                MODE_CALL_NS[m].sum() / 1e6 / mr));
        }
        out.add(String.format("density request, host side: stage %.3f ms, round trip %.3f ms, copy out %.3f ms; a chunk waited %.3f ms in the queue",
            STAGE_NS.sum() / 1e6 / r, CALL_NS.sum() / 1e6 / r, COPY_NS.sum() / 1e6 / r, QUEUED_NS.sum() / 1e6 / c));
        out.add(String.format("density request, the card's own clocks: total %.3f ms = pull %.3f + compute %.3f + push %.3f + rest %.3f (a request, in ms; %.3f ms of compute a chunk)",
            CARD_TOTAL_NS.sum() / 1e6 / r, CARD_PULL_NS.sum() / 1e6 / r, CARD_COMPUTE_NS.sum() / 1e6 / r, CARD_PUSH_NS.sum() / 1e6 / r,
            (CARD_TOTAL_NS.sum() - CARD_PULL_NS.sum() - CARD_COMPUTE_NS.sum() - CARD_PUSH_NS.sum()) / 1e6 / r, CARD_COMPUTE_NS.sum() / 1e6 / c));
        Pvc.PmuStats pmu = lastPmu;
        if (pmu != null) {
            out.add(String.format("worldstore & KNC PMU: uploads %d, resident ring requests %d, program DMA saved %.1f MB; GDDR5 prog %.1f MB, cache %d MiB; "
                + "ring done %d, jobs %d (resident %d); VPU inst %d, elem %d, avg active lanes %.2f/16",
                RESIDENT_UPLOADS.sum(), RESIDENT_REQUESTS.sum(), RESIDENT_BYTES_SAVED.sum() / 1e6,
                pmu.gddrProgBytes() / 1e6, pmu.gddrCacheBytes() / (1024L * 1024L),
                pmu.ringCompleted(), pmu.jobsDone(), pmu.residentHits(),
                pmu.vpuInst(), pmu.vpuElem(), pmu.avgActiveLanes()));
        }
        return out;
    }
}
