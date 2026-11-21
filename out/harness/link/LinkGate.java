import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import io.github.lasimeri.phioffload.dp.flatten.SamplerTree;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * The link gate: the whole density program in C. For every preset and every NoiseRouter function (both fold variants of the Flattener), the program is
 * flattened from the game's compiled sampler tree, the host nodes' registers are filled from the game's own samplers, and dp_density of libdplink.so
 * (flatten.c + link.c + arith.c + interp.c + noise.c + spline.c) runs it through java.lang.foreign over the volumes of the flatten gate (21 chunk volumes,
 * coarse volumes, odd volumes). The root register is compared bit for bit with the game's whole-tree sampleVolume. A function that differs is bisected:
 * every node's register by the game's own sampler (inputs from the game's registers) against the C run of the prefix of the program ending in that node.
 * Controls per program: one params byte of a kernel node perturbed (the root must change: reported with the node), and one structural byte (the check must refuse).
 */
@SuppressWarnings("restricted")
public final class LinkGate {
    static final Linker LINKER = Linker.nativeLinker();
    static final ValueLayout.OfInt I = ValueLayout.JAVA_INT;
    static final ValueLayout.OfFloat F = ValueLayout.JAVA_FLOAT;
    static final ValueLayout.OfLong L = ValueLayout.JAVA_LONG;
    static final java.lang.foreign.AddressLayout A = ValueLayout.ADDRESS;
    static MethodHandle hDensity, hArena, hPrefix;

    static final Map<String, long[]> KERNEL_OPS = new TreeMap<>(); // op name -> {kernel nodes, programs}
    static final Map<String, long[]> HOST_CLASSES = new TreeMap<>();
    static long grandCompared, grandDifferent, grandNodes, grandKernelNodes, grandAliasNodes, grandHostNodes, controlFailures, programs, checkRejects;
    static final List<String> FAILS = new ArrayList<>();

    static MethodHandle h(SymbolLookup lib, String name, FunctionDescriptor fd) {
        return LINKER.downcallHandle(lib.find(name).orElseThrow(), fd);
    }

    static void bind(String so) {
        SymbolLookup lib = SymbolLookup.libraryLookup(Path.of(so), Arena.global());
        hDensity = h(lib, "dp_density", FunctionDescriptor.of(I, A, L, A, A, A, L, A));
        hArena = h(lib, "dp_density_arena_bytes", FunctionDescriptor.of(L, A, L, A));
        hPrefix = h(lib, "dpl_prefix", FunctionDescriptor.of(I, A, L, A, A, A, L, I, A, A, I));
    }

    static int pad16(int n) {
        return (n + 15) & ~15;
    }

    static MemorySegment alloc(Arena a, long bytes) {
        return a.allocate((bytes + 63) & ~63L, 64);
    }

    static MemorySegment volSeg(Arena a, DensityVolume v) {
        MemorySegment s = alloc(a, 64);
        int n = v.size();
        int[] f = {v.sizeX(), v.sizeY(), v.sizeZ(), v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ(), n, pad16(n)};
        for (int i = 0; i < f.length; i++) {
            s.set(I, 4L * i, f[i]);
        }
        return s;
    }

    static float[] gameVolume(DensitySampler s, DensityVolume v) {
        DensityBuffer b = DensityBuffer.createUnpooled(v.size());
        s.sampleVolume(SamplerContext.EMPTY_UNCACHED, b, v);
        float[] r = new float[v.size()];
        for (int i = 0; i < r.length; i++) {
            r[i] = b.get(i);
        }
        return r;
    }

    static String opName(int op) {
        for (var f : Flattener.class.getFields()) {
            if (f.getName().startsWith("OP_") && f.getType() == int.class) {
                try {
                    if (f.getInt(null) == op && !f.getName().equals("OP_COUNT")) {
                        return f.getName().substring(3);
                    }
                } catch (IllegalAccessException e) {
                    throw new IllegalStateException(e);
                }
            }
        }
        return "op" + op;
    }

    static boolean isKernel(Flattener.Result r, int n) {
        return r.op[n] != Flattener.OP_HOST && (r.flags[n] & Flattener.NF_ALIAS) == 0;
    }

    /** The native host registers of a program over one request volume: slot -> a segment filled with the game's own value of that node. */
    static MemorySegment hostRegs(Arena a, Flattener.Result r, DensityVolume[] vols, float[][] known) throws Exception {
        MemorySegment tab = alloc(a, 8L * Math.max(1, r.hostCount));
        for (int n = 0; n < r.nodeCount; n++) {
            if (r.op[n] != Flattener.OP_HOST) {
                continue;
            }
            float[] f = known != null && known[n] != null ? known[n] : Gate.evalNode(r, n, null, vols);
            MemorySegment seg = alloc(a, 4L * pad16(f.length));
            MemorySegment.copy(f, 0, seg, F, 0, f.length);
            tab.setAtIndex(A, r.hostSlot[n], seg);
        }
        return tab;
    }

    static long arenaBytes(MemorySegment blk, long len, MemorySegment vs) throws Throwable {
        return (long) hArena.invokeExact(blk, len, vs);
    }

    static int density(MemorySegment blk, long len, MemorySegment vs, MemorySegment hr, MemorySegment arena, long arenaLen, MemorySegment out) throws Throwable {
        return (int) hDensity.invokeExact(blk, len, vs, hr, arena, arenaLen, out);
    }

    static long diffCount(float[] want, MemorySegment got, int n) {
        long d = 0;
        for (int i = 0; i < n; i++) {
            if (Float.floatToRawIntBits(want[i]) != Float.floatToRawIntBits(got.getAtIndex(F, i))) {
                d++;
            }
        }
        return d;
    }

    // ------------------------------------------------------------------------------ bisection
    static String bisect(Flattener.Result r, Arena a, MemorySegment blk, long len, DensityVolume v) throws Throwable {
        DensityVolume[] vols = r.volumes(v);
        int nn = r.nodeCount;
        float[][] regs = new float[nn][];
        for (int n = 0; n < nn; n++) {
            regs[n] = Gate.evalNode(r, n, regs, vols);
        }
        MemorySegment vs = volSeg(a, v);
        MemorySegment hr = hostRegs(a, r, vols, regs);
        long ab = arenaBytes(blk, len, vs);
        MemorySegment arena = alloc(a, Math.max(64, ab));
        int cap = 0;
        for (int n = 0; n < nn; n++) {
            cap = Math.max(cap, pad16(regs[n].length));
        }
        MemorySegment out = alloc(a, 4L * cap), nout = alloc(a, 64);
        for (int k = 0; k < nn; k++) {
            int rc = (int) hPrefix.invokeExact(blk, len, vs, hr, arena, ab, k, out, nout, cap);
            if (rc != 0) {
                return "prefix run of node " + k + " returned " + rc;
            }
            long d = diffCount(regs[k], out, regs[k].length);
            if (d != 0) {
                int first = -1;
                for (int i = 0; i < regs[k].length && first < 0; i++) {
                    if (Float.floatToRawIntBits(regs[k][i]) != Float.floatToRawIntBits(out.getAtIndex(F, i))) {
                        first = i;
                    }
                }
                StringBuilder sb = new StringBuilder();
                sb.append(String.format("first differing node #%d %s (op %s, domain %d, inputs", k, SamplerTree.className(r.sampler[k]), opName(r.op[k]), r.dom[k]));
                for (int in : r.inputs[k]) {
                    sb.append(" #").append(in).append(':').append(opName(r.op[in]));
                }
                sb.append(String.format("): %d of %d floats differ, first at %d: game %08x kernel %08x", d, regs[k].length, first,
                    Float.floatToRawIntBits(regs[k][first]), Float.floatToRawIntBits(out.getAtIndex(F, first))));
                return sb.toString();
            }
        }
        return "no node differs in the prefix runs (the difference is in the copy of the root or in the register reuse)";
    }

    // ------------------------------------------------------------------------------ controls
    /** Flips one byte of one kernel node's params; the run must report a changed root. Returns "node #n OP: x of y floats changed" or null when no candidate changed the result. */
    static String valueControl(Flattener.Result r, Arena a, MemorySegment blk, long len, DensityVolume v, float[] whole, MemorySegment hr) throws Throwable {
        MemorySegment vs = volSeg(a, v);
        long ab = arenaBytes(blk, len, vs);
        MemorySegment arena = alloc(a, Math.max(64, ab)), out = alloc(a, 4L * pad16(v.size()));
        int paramsOff = blk.get(I, 24);
        int nodesOff = blk.get(I, 16);
        int tries = 0;
        for (int n = r.nodeCount - 1; n >= 0 && tries < 60; n--) {
            if (!isKernel(r, n)) {
                continue;
            }
            int plen = blk.get(I, nodesOff + 64L * n + 20);
            if (plen == 0) {
                continue;
            }
            long pof = paramsOff + blk.get(I, nodesOff + 64L * n + 16);
            int op = r.op[n];
            if (op == Flattener.OP_NOISE || op == Flattener.OP_NOISE_SHIFTED_XZ || op == Flattener.OP_NOISE_SHIFTED_XYZ || op == Flattener.OP_SHIFT_B) {
                // the first permutation table reversed (still a permutation: the check accepts it)
                int nl = blk.get(I, pof + 8);
                long t0 = pof + 64 + 128L * nl;
                tries++;
                for (int i = 0; i < 128; i++) {
                    int x = blk.get(I, t0 + 4L * i), y = blk.get(I, t0 + 4L * (255 - i));
                    blk.set(I, t0 + 4L * i, y);
                    blk.set(I, t0 + 4L * (255 - i), x);
                }
                int rc = density(blk, len, vs, hr, arena, ab, out);
                long d = rc == 0 ? diffCount(whole, out, v.size()) : -1;
                for (int i = 0; i < 128; i++) {
                    int x = blk.get(I, t0 + 4L * i), y = blk.get(I, t0 + 4L * (255 - i));
                    blk.set(I, t0 + 4L * i, y);
                    blk.set(I, t0 + 4L * (255 - i), x);
                }
                if (rc != 0) {
                    checkRejects++;
                }
                if (d > 0) {
                    return String.format("node #%d %s first permutation table reversed: %d of %d floats changed", n, opName(op), d, v.size());
                }
                continue;
            }
            long[] offs;
            if (op == Flattener.OP_SPLINE) {
                offs = new long[] {pof + blk.get(I, pof + 36) + 3, pof + plen - 1};
            } else if (op == Flattener.OP_GRADIENT_CLAMPED || op == Flattener.OP_GRADIENT_REPEAT || op == Flattener.OP_GRADIENT_MIRRORED) {
                offs = new long[] {pof + 23, pof + 27};
            } else if (op == Flattener.OP_INTERVAL_SELECT) {
                offs = new long[] {pof + 16 + 3};
            } else {
                offs = new long[] {pof + 3};
            }
            for (long o : offs) {
                tries++;
                byte old = blk.get(ValueLayout.JAVA_BYTE, o);
                blk.set(ValueLayout.JAVA_BYTE, o, (byte) (old ^ 0x40));
                int rc = density(blk, len, vs, hr, arena, ab, out);
                long d = rc == 0 ? diffCount(whole, out, v.size()) : -1;
                blk.set(ValueLayout.JAVA_BYTE, o, old);
                if (rc != 0) {
                    checkRejects++;
                }
                if (d > 0) {
                    return String.format("node #%d %s byte +%d: %d of %d floats changed", n, opName(op), o - pof, d, v.size());
                }
            }
        }
        // no params byte of a kernel node changed the root (the node's params hold only structure): perturb a host register by 1.0f
        DensityVolume[] vols = r.volumes(v);
        for (int n = r.nodeCount - 1; n >= 0; n--) {
            if (r.op[n] != Flattener.OP_HOST) {
                continue;
            }
            int cnt = vols[r.dom[n]].size();
            MemorySegment reg = hr.getAtIndex(A, r.hostSlot[n]).reinterpret(4L * pad16(cnt));
            int at = cnt / 2;
            float old = reg.getAtIndex(F, at);
            reg.setAtIndex(F, at, old + 1.0f);
            int rc = density(blk, len, vs, hr, arena, ab, out);
            long d = rc == 0 ? diffCount(whole, out, v.size()) : -1;
            reg.setAtIndex(F, at, old);
            if (d > 0) {
                return String.format("host register of node #%d %s perturbed by 1.0f at %d: %d of %d floats changed", n, SamplerTree.className(r.sampler[n]), at, d, v.size());
            }
        }
        return null;
    }

    /** Control of the bisection: a params byte of a middle kernel node is perturbed (a constant of a CONST_ADD, CONST_MUL, CONSTANT node) and bisect must name exactly that node. */
    static String bisectControl(Flattener.Result r, Arena a, MemorySegment blk, long len, DensityVolume v) throws Throwable {
        int paramsOff = blk.get(I, 24);
        int nodesOff = blk.get(I, 16);
        int pick = -1;
        for (int n = r.nodeCount / 2; n < r.nodeCount && pick < 0; n++) {
            if (r.op[n] == Flattener.OP_CONST_ADD || r.op[n] == Flattener.OP_CONST_MUL) {
                int po = blk.get(I, nodesOff + 64L * n + 16), users = 0; // equal params blocks share one offset: the node must be the only user of its bytes
                for (int m = 0; m < r.nodeCount; m++) {
                    users += blk.get(I, nodesOff + 64L * m + 20) != 0 && blk.get(I, nodesOff + 64L * m + 16) == po ? 1 : 0;
                }
                if (users == 1) {
                    pick = n;
                }
            }
        }
        if (pick < 0) {
            return null;
        }
        long o = paramsOff + blk.get(I, nodesOff + 64L * pick + 16) + 3;
        byte old = blk.get(ValueLayout.JAVA_BYTE, o);
        blk.set(ValueLayout.JAVA_BYTE, o, (byte) (old ^ 0x40));
        String s = bisect(r, a, blk, len, v);
        blk.set(ValueLayout.JAVA_BYTE, o, old);
        return s.startsWith("first differing node #" + pick + " ") ? "perturbed node #" + pick + " " + opName(r.op[pick]) + ", bisect says: " + s : "WRONG (expected node #" + pick + "): " + s;
    }

    /** A structural byte: the magic of the program, a noise or spline head, or an input index. dp_density must refuse with DP_E_CHECK (-1). */
    static String checkControl(Flattener.Result r, Arena a, MemorySegment blk, long len, DensityVolume v, MemorySegment hr) throws Throwable {
        MemorySegment vs = volSeg(a, v);
        long ab = arenaBytes(blk, len, vs);
        MemorySegment arena = alloc(a, Math.max(64, ab)), out = alloc(a, 4L * pad16(v.size()));
        int paramsOff = blk.get(I, 24);
        int nodesOff = blk.get(I, 16);
        long o = 0;
        String what = "program magic";
        for (int n = r.nodeCount - 1; n >= 0; n--) {
            int op = r.op[n];
            if (op == Flattener.OP_SPLINE || (op >= Flattener.OP_NOISE && op <= Flattener.OP_SHIFT_B)) {
                o = paramsOff + blk.get(I, nodesOff + 64L * n + 16);
                what = "node #" + n + " " + opName(op) + " params magic";
                break;
            }
        }
        byte old = blk.get(ValueLayout.JAVA_BYTE, o);
        blk.set(ValueLayout.JAVA_BYTE, o, (byte) (old ^ 0x10));
        int rc = density(blk, len, vs, hr, arena, ab, out);
        blk.set(ValueLayout.JAVA_BYTE, o, old);
        int rc2 = density(blk, len, vs, hr, arena, ab, out);
        return (rc == -1 && rc2 == 0) ? what + ": refused (-1), restored: runs (0)" : null;
    }

    // ------------------------------------------------------------------------------ one program
    static void gateOne(String preset, NoiseGeneratorSettings settings, RandomState state, String fn, boolean fold) throws Throwable {
        DensityFunction df = (DensityFunction) NoiseRouter.class.getMethod(fn).invoke(settings.noiseRouter());
        DensitySampler root = Boot.sampler(state, df);
        Flattener.Result r = Flattener.flatten(root, fold);
        List<DensityVolume> vs = Gate.volumes(settings);
        int kernels = 0, aliases = 0, hosts = 0;
        Map<String, Integer> hostClasses = new TreeMap<>();
        for (int n = 0; n < r.nodeCount; n++) {
            if (r.op[n] == Flattener.OP_HOST) {
                hosts++;
                hostClasses.merge(SamplerTree.className(r.sampler[n]).replace("Function", "").replace("Sampler", ""), 1, Integer::sum);
                HOST_CLASSES.computeIfAbsent(SamplerTree.className(r.sampler[n]), k -> new long[2])[0]++;
            } else if ((r.flags[n] & Flattener.NF_ALIAS) != 0) {
                aliases++;
            } else {
                kernels++;
                KERNEL_OPS.computeIfAbsent(opName(r.op[n]), k -> new long[2])[0]++;
            }
        }
        long compared = 0, different = 0;
        int volsDone = 0, gameThrew = 0, rcBad = 0;
        String control = "none";
        String ctlCheck = "none";
        String bisected = null;
        long t0 = System.nanoTime();
        try (Arena pa = Arena.ofConfined()) {
            MemorySegment blk = alloc(pa, r.block.length);
            MemorySegment.copy(r.block, 0, blk, ValueLayout.JAVA_BYTE, 0, r.block.length);
            long len = r.block.length;
            for (int i = 0; i < vs.size(); i++) {
                DensityVolume v = vs.get(i);
                float[] whole;
                try {
                    whole = gameVolume(root, v);
                } catch (RuntimeException e) {
                    gameThrew++;
                    continue;
                }
                try (Arena va = Arena.ofConfined()) {
                    DensityVolume[] vols = r.volumes(v);
                    MemorySegment hr;
                    try {
                        hr = hostRegs(va, r, vols, null);
                    } catch (RuntimeException e) {
                        gameThrew++;
                        continue;
                    }
                    MemorySegment vseg = volSeg(va, v);
                    long ab = arenaBytes(blk, len, vseg);
                    if (ab < 0) {
                        rcBad++;
                        different += whole.length;
                        compared += whole.length;
                        continue;
                    }
                    MemorySegment arena = alloc(va, Math.max(64, ab)), out = alloc(va, 4L * pad16(whole.length));
                    int rc = density(blk, len, vseg, hr, arena, ab, out);
                    if (rc != 0) {
                        rcBad++;
                        different += whole.length;
                        compared += whole.length;
                        continue;
                    }
                    long d = diffCount(whole, out, whole.length);
                    compared += whole.length;
                    different += d;
                    volsDone++;
                    if (d != 0 && bisected == null) {
                        bisected = bisect(r, va, blk, len, v);
                    }
                    if (volsDone == 1) {
                        control = valueControl(r, va, blk, len, v, whole, hr);
                        ctlCheck = checkControl(r, va, blk, len, v, hr);
                        if (preset.equals("overworld") && fn.equals("finalDensity") && fold) {
                            String bc = bisectControl(r, va, blk, len, v);
                            Boot.out("   bisect control: " + bc);
                            if (bc == null || bc.startsWith("WRONG")) {
                                controlFailures++;
                            }
                        }
                    }
                }
            }
        }
        double secs = (System.nanoTime() - t0) / 1e9;
        boolean ctlOk = control != null && ctlCheck != null;
        if (!ctlOk) {
            controlFailures++;
        }
        programs++;
        grandCompared += compared;
        grandDifferent += different + rcBad;
        grandNodes += r.nodeCount;
        grandKernelNodes += kernels;
        grandAliasNodes += aliases;
        grandHostNodes += hosts;
        String name = preset + " " + fn + (fold ? " fold" : " host");
        Boot.out(String.format("%-14s %-18s %-5s nodes %3d (kernel %3d, alias %2d, host %2d%s) | volumes %2d/%2d (game threw %d, refused %d) compared %9d different %d | control: %s ; check: %s | %.1f s",
            preset, fn, fold ? "fold" : "host", r.nodeCount, kernels, aliases, hosts, hosts > 0 ? " " + hostClasses : "", volsDone, vs.size(), gameThrew, rcBad, compared, different,
            control == null ? "NOT REPORTED" : control, ctlCheck == null ? "NOT REFUSED" : ctlCheck, secs));
        if (different != 0 || rcBad != 0) {
            FAILS.add(name);
            Boot.out("   DIFFERENT: " + (bisected == null ? "(not bisected)" : bisected));
        }
        if (!ctlOk) {
            Boot.out("   CONTROL FAILED: " + name);
        }
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        bind(args[0]);
        String only = args.length > 1 && !args[1].isEmpty() ? args[1] : null;
        final long seedBase = args.length > 2 ? Long.parseLong(args[2]) : 20261115L;
        List<net.minecraft.resources.ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        Thread t = new Thread(null, () -> {
            try {
                for (int k = 0; k < Gate.NAMES.length; k++) {
                    if (only != null && !only.equals(Gate.NAMES[k])) {
                        continue;
                    }
                    NoiseGeneratorSettings settings = Boot.settings(keys.get(k));
                    RandomState state = Boot.randomState(settings, seedBase + 7 * k);
                    for (String fn : Gate.FUNCS) {
                        gateOne(Gate.NAMES[k], settings, state, fn, false);
                        gateOne(Gate.NAMES[k], settings, state, fn, true);
                    }
                }
            } catch (Throwable e) {
                e.printStackTrace();
                System.exit(2);
            }
        }, "gate", 256L << 20);
        t.start();
        t.join();
        Boot.out("kernel nodes by opcode (all programs, both fold variants):");
        StringBuilder sb = new StringBuilder();
        for (var e : KERNEL_OPS.entrySet()) {
            sb.append(' ').append(e.getKey()).append('=').append(e.getValue()[0]);
        }
        Boot.out(sb.toString());
        sb = new StringBuilder("host nodes by class:");
        for (var e : HOST_CLASSES.entrySet()) {
            sb.append(' ').append(e.getKey()).append('=').append(e.getValue()[0]);
        }
        Boot.out(sb.toString());
        Boot.out(String.format("nodes %d: kernel %d, alias %d, host %d; check-refusals during the value control %d", grandNodes, grandKernelNodes, grandAliasNodes, grandHostNodes, checkRejects));
        boolean pass = grandDifferent == 0 && controlFailures == 0 && FAILS.isEmpty();
        Boot.out(String.format("GATE link: %d programs, compared %d floats, different %d, control failures %d, failing programs %s -> %s", programs, grandCompared, grandDifferent,
            controlFailures, FAILS, pass ? "PASS" : "FAIL"));
        System.exit(pass ? 0 : 1);
    }
}
