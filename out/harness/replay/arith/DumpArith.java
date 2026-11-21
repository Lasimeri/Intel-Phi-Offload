import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * Writes out/harness/replay/arith/cases.bin: the cases of the arith gate (ArithGate.ops(): the same operations, the same value
 * generators and special values, the game's own sampler classes with stubbed children) with the game's answer, for replay_arith.c
 * (the card cannot run Java). Fewer repetitions than the gate (about 20000 lanes an operation and estimate mode, volumes of at
 * most 3000 lanes); every fourth case is repeated with the output aliased onto input 0.
 *
 * Args: output path, lane multiplier (default 1).
 */
public final class DumpArith {
    static final String[] NAMES = {"add", "sub", "mul", "div", "min", "max", "abs", "square", "cube", "negate", "reciprocal", "sign", "sqrt", "squeeze", "lerp",
        "const_add", "const_sub", "const_mul", "const_div", "const_min", "const_max", "leakyrelu", "clamp", "lerp_cfirst", "lerp_csecond", "rangechoice",
        "rangechoice_const", "singlethreshold", "constant", "round", "intmult", "intervalselect"};

    static int kernelNumber(String sym) {
        String n = sym.substring("dp_arith_".length());
        for (int i = 0; i < NAMES.length; i++) {
            if (NAMES[i].equals(n)) {
                return i + 1;
            }
        }
        throw new IllegalStateException("unknown kernel " + sym);
    }

    static int[] vi(DensityVolume v) {
        return new int[] {v.sizeX(), v.sizeY(), v.sizeZ(), v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ()};
    }

    static float[] padded(float[] valid, int npad, Random r) {
        float[] a = new float[npad];
        System.arraycopy(valid, 0, a, 0, valid.length);
        for (int j = valid.length; j < npad; j++) {
            a[j] = ArithGate.draw(r, new float[0]);
        }
        return a;
    }

    public static void main(String[] args) throws Throwable {
        net.minecraft.SharedConstants.tryDetectVersion();
        Boot.lookup();
        double scale = args.length > 1 ? Double.parseDouble(args[1]) : 1.0;
        long base = (long) (20000 * scale);
        long[] perKernel = new long[NAMES.length + 1];
        long[] lanes = new long[NAMES.length + 1];
        try (ReplayFile file = new ReplayFile(args[0], 1); Arena arena = Arena.ofConfined()) {
            for (ArithGate.Op op : ArithGate.ops()) {
                int kn = kernelNumber(op.kernel());
                int modes = op.useEst() ? 7 : 1;
                for (int mode = 0; mode < modes; mode++) {
                    Random r = new Random(0xA417L * 31 + op.name().hashCode() * 17L + mode + 5);
                    long target = mode == 0 ? base : base / 4;
                    long compared = 0;
                    int passes = 0;
                    while (compared < target) {
                        DensityVolume vol = ArithGate.volume(r, false);
                        if (vol.size() > 3000) {
                            continue;
                        }
                        Object[] pr = op.draw().draw(r);
                        int nin = ArithGate.ninOf(op, pr);
                        float[] pool = ArithGate.floats(pr);
                        float[][] ins = new float[nin][];
                        for (int i = 0; i < nin; i++) {
                            ins[i] = ArithGate.input(r, vol.size(), pool);
                        }
                        float[] g = ArithGate.game(op, pr, ins, vol);
                        int n = vol.size(), npad = (n + 15) & ~15;
                        MemorySegment seg = arena.allocate(Math.max(64, op.paramBytes()), 64);
                        seg.fill((byte) 0);
                        op.put().put(seg, pr);
                        byte[] params = seg.asSlice(0, op.paramBytes()).toArray(ValueLayout.JAVA_BYTE);
                        float[][] pin = new float[nin][];
                        for (int i = 0; i < nin; i++) {
                            pin[i] = padded(ins[i], npad, r);
                        }
                        for (int alias = 0; alias < (passes % 4 == 0 && nin > 0 ? 2 : 1); alias++) {
                            ReplayFile.Case c = new ReplayFile.Case(kn).mode(mode).flags(alias == 1 ? ReplayFile.F_ALIAS : 0).vol(vi(vol)).params(params);
                            for (int i = 0; i < nin; i++) {
                                c.inFloats(pin[i]);
                            }
                            c.outFloats(g, npad, ReplayFile.CMP_FLOAT);
                            file.add(c);
                            perKernel[kn]++;
                        }
                        compared += n;
                        lanes[kn] += n;
                        passes++;
                    }
                }
            }
            Boot.out("DumpArith: " + file.cases() + " cases, " + file.bytes() + " bytes");
            List<String> rows = new ArrayList<>();
            for (int k = 1; k < perKernel.length; k++) {
                rows.add(NAMES[k - 1] + " " + perKernel[k] + " cases " + lanes[k] + " lanes");
            }
            Boot.out(String.join("; ", rows));
        }
        System.exit(0);
    }
}
