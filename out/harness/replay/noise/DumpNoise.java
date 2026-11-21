import io.github.lasimeri.phioffload.dp.noise.NoiseBlock;
import java.lang.reflect.Constructor;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Set;
import java.util.SplittableRandom;
import java.util.TreeMap;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.NoiseStack;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * Writes out/harness/replay/noise/cases.bin: the cases of the noise gate (NoiseGate.java: the real compiled samplers of the seven
 * presets found in their routers, the gate's volumes, the gate's point generators, the raw Perlin points) with the game's answer,
 * for replay_noise.c. The case generation is NoiseGate's own (its static helpers are called, not copied); what is cut is the
 * repetition: three samplers of each class a preset, the full chunk volume only for the first of each class, 512 points a form.
 * Kernel numbers: 1 sampler, 2 shiftb, 3 shifted_xz, 4 shifted_xyz, 5 points, 6 stack_points, 7 sampler_points, 8 shiftb_points, 9 shifted_points.
 * Args: output path [perClass=3] [points=512].
 */
@SuppressWarnings({"deprecation", "restricted"})
public final class DumpNoise {
    static ReplayFile file;
    static int perClass = 3, npts = 512;
    static final long[] CASES = new long[10];

    static int[] vi(DensityVolume v) {
        return new int[] {v.sizeX(), v.sizeY(), v.sizeZ(), v.minBlockX(), v.minBlockY(), v.minBlockZ(), v.stepBlockX(), v.stepBlockY(), v.stepBlockZ()};
    }

    static float[] padF(float[] a, int np) {
        float[] r = new float[np];
        System.arraycopy(a, 0, r, 0, a.length);
        return r;
    }

    static int[] padI(int[] a, int np) {
        int[] r = new int[np];
        System.arraycopy(a, 0, r, 0, a.length);
        return r;
    }

    static double[] padD(double[] a, int np) {
        double[] r = new double[np];
        System.arraycopy(a, 0, r, 0, a.length);
        return r;
    }

    static void volCase(int kernel, byte[] block, DensityVolume v, float[][] inputs, float[] expect) throws Exception {
        int n = v.size(), npad = (n + 15) & ~15;
        ReplayFile.Case c = new ReplayFile.Case(kernel).vol(vi(v)).params(block);
        for (float[] in : inputs) {
            c.inFloats(padF(in, npad));
        }
        c.outFloats(expect, npad, ReplayFile.CMP_WORDS);
        file.add(c);
        CASES[kernel]++;
    }

    static void pointsCase(int kernel, byte[] block, int n, int layer, int mode, ReplayFile.Case c, float[] expect) throws Exception {
        int np = (n + 15) & ~15;
        c.params(block).arg(0, layer).arg(1, n).arg(2, mode);
        c.outFloats(expect, np, ReplayFile.CMP_WORDS);
        file.add(c);
        CASES[kernel]++;
    }

    static void samplerCase(NoiseGate.Ctx c, DensitySampler s, Noise noise, double xz, double y, boolean full, boolean far) throws Throwable {
        byte[] bytes = NoiseGate.block(noise, xz, y, 1.0f, new TreeMap<>()).toBytes();
        List<DensityVolume> vols = NoiseGate.volumes(c);
        for (int i = 0; i < vols.size(); i++) {
            if ((i == 0 && !full) || (i == 1 && !(full && far))) {
                continue;
            }
            volCase(1, bytes, vols.get(i), new float[0][], NoiseGate.gameVolume(s, vols.get(i)));
        }
        int[][] p = NoiseGate.pointCoords(c, npts);
        float[] expect = new float[npts];
        for (int i = 0; i < npts; i++) {
            expect[i] = s.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
        }
        int np = (npts + 15) & ~15;
        pointsCase(7, bytes, npts, 0, 0, new ReplayFile.Case(7).inInts(padI(p[0], np)).inInts(padI(p[1], np)).inInts(padI(p[2], np)), expect);
    }

    static void shiftBCase(NoiseGate.Ctx c, DensitySampler s, Noise noise, boolean full) throws Throwable {
        byte[] bytes = NoiseGate.block(noise, 0.25, 0.25, 4.0f, new TreeMap<>()).toBytes();
        List<DensityVolume> vols = NoiseGate.volumes(c);
        for (int i = 0; i < vols.size(); i++) {
            if (i == 1 || (i == 0 && !full)) {
                continue;
            }
            volCase(2, bytes, vols.get(i), new float[0][], NoiseGate.gameVolume(s, vols.get(i)));
        }
        int[][] p = NoiseGate.pointCoords(c, npts);
        float[] expect = new float[npts];
        for (int i = 0; i < npts; i++) {
            expect[i] = s.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
        }
        int np = (npts + 15) & ~15;
        pointsCase(8, bytes, npts, 0, 0, new ReplayFile.Case(8).inInts(padI(p[0], np)).inInts(padI(p[2], np)), expect);
    }

    static void shiftedCase(NoiseGate.Ctx c, DensitySampler s, DensitySampler sx, DensitySampler sy, DensitySampler sz, Noise noise, double xz, double y,
        boolean full) throws Throwable {
        boolean xyz = sy != null;
        byte[] bytes = NoiseGate.block(noise, xz, y, 1.0f, new TreeMap<>()).toBytes();
        List<DensityVolume> vols = NoiseGate.volumes(c);
        for (int i = 0; i < vols.size(); i++) {
            if (i == 1 || (i == 0 && !full)) {
                continue;
            }
            DensityVolume v = vols.get(i);
            float[] ax = NoiseGate.gameVolume(sx, v), az = NoiseGate.gameVolume(sz, v);
            float[][] in = xyz ? new float[][] {ax, NoiseGate.gameVolume(sy, v), az} : new float[][] {ax, az};
            volCase(xyz ? 4 : 3, bytes, v, in, NoiseGate.gameVolume(s, v));
        }
        int[][] p = NoiseGate.pointCoords(c, npts);
        float[] expect = new float[npts], fx = new float[npts], fy = new float[npts], fz = new float[npts];
        for (int i = 0; i < npts; i++) {
            expect[i] = s.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
            fx[i] = sx.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
            fz[i] = sz.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
            if (xyz) {
                fy[i] = sy.sampleValue(NoiseGate.CTX, p[0][i], p[1][i], p[2][i]);
            }
        }
        int np = (npts + 15) & ~15;
        pointsCase(9, bytes, npts, 0, xyz ? 1 : 0, new ReplayFile.Case(9).inInts(padI(p[0], np)).inInts(padI(p[1], np)).inInts(padI(p[2], np))
            .inFloats(padF(fx, np)).inFloats(padF(fy, np)).inFloats(padF(fz, np)), expect);
    }

    static void rawPoints(NoiseGate.Ctx c, Noise stack, NoiseBlock nb) throws Throwable {
        int n = npts, np = (n + 15) & ~15;
        double[] x = new double[n], y = new double[n], z = new double[n];
        for (int i = 0; i < n; i++) {
            x[i] = NoiseGate.randCoord(c.rnd, false);
            y[i] = NoiseGate.randCoord(c.rnd, true);
            z[i] = NoiseGate.randCoord(c.rnd, false);
        }
        Object[] layers = (Object[]) NoiseGate.field(NoiseStack.class, "layers").get(stack);
        byte[] bytes = nb.toBytes();
        for (int l = 0; l < layers.length; l++) {
            Noise ln = (Noise) NoiseGate.call(layers[l], "noise");
            float[] expect = new float[n];
            for (int i = 0; i < n; i++) {
                expect[i] = ln.get(x[i], y[i], z[i]);
            }
            pointsCase(5, bytes, n, l, 0, new ReplayFile.Case(5).inDoubles(padD(x, np)).inDoubles(padD(y, np)).inDoubles(padD(z, np)), expect);
        }
        float[] expect = new float[n];
        for (int i = 0; i < n; i++) {
            expect[i] = stack.get(x[i], y[i], z[i]);
        }
        pointsCase(6, bytes, n, 0, 0, new ReplayFile.Case(6).inDoubles(padD(x, np)).inDoubles(padD(y, np)).inDoubles(padD(z, np)), expect);
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        perClass = args.length > 1 ? Integer.parseInt(args[1]) : 3;
        npts = args.length > 2 ? Integer.parseInt(args[2]) : 512;
        long seed = 20261115L;
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        Constructor<?> xyzCtor = Class.forName("net.minecraft.world.level.levelgen.densityfunction.generator.NoiseFunction$ShiftedXyzSampler").getConstructors()[0];
        try (ReplayFile f = new ReplayFile(args[0], 2)) {
            file = f;
            for (int pi = 0; pi < names.length; pi++) {
                NoiseGeneratorSettings st = Boot.settings(keys.get(pi));
                RandomState state = Boot.randomState(st, seed);
                NoiseGate.Ctx c = new NoiseGate.Ctx();
                c.preset = names[pi];
                c.height = st.noiseSettings().height();
                c.minY = st.noiseSettings().minY();
                c.rnd = new SplittableRandom(seed ^ (pi * 0x9E3779B97F4A7C15L));
                List<DensitySampler> found = new ArrayList<>();
                Set<NoiseGate.IdKey> seen = new HashSet<>();
                NoiseRouter router = st.noiseRouter();
                for (var rc : NoiseRouter.class.getRecordComponents()) {
                    Object v = rc.getAccessor().invoke(router);
                    if (v instanceof DensityFunction df) {
                        NoiseGate.walk(state.getSampler(df), seen, found, 0);
                    }
                }
                int nSampler = 0, nShifted = 0, nShiftB = 0;
                IdentityHashMap<Noise, Boolean> rawDone = new IdentityHashMap<>();
                for (DensitySampler s : found) {
                    String cn = s.getClass().getName();
                    if (cn.endsWith("generator.NoiseFunction$Sampler")) {
                        if (nSampler >= perClass) {
                            continue;
                        }
                        Noise noise = (Noise) NoiseGate.call(s, "noise");
                        double xz = (Double) NoiseGate.call(s, "xzScale"), y = (Double) NoiseGate.call(s, "yScale");
                        samplerCase(c, s, noise, xz, y, nSampler == 0, nSampler == 0);
                        if (nSampler == 0 && rawDone.put(noise, true) == null) {
                            rawPoints(c, noise, NoiseGate.block(noise, xz, y, 1.0f, new TreeMap<>()));
                        }
                        nSampler++;
                    } else if (cn.endsWith("NoiseFunction$ShiftedXzSampler")) {
                        if (nShifted >= perClass) {
                            continue;
                        }
                        DensitySampler sx = (DensitySampler) NoiseGate.call(s, "shiftX"), sz = (DensitySampler) NoiseGate.call(s, "shiftZ");
                        Noise noise = (Noise) NoiseGate.call(s, "noise");
                        double xz = (Double) NoiseGate.call(s, "xzScale"), y = (Double) NoiseGate.call(s, "yScale");
                        shiftedCase(c, s, sx, null, sz, noise, xz, y, nShifted == 0);
                        DensitySampler xyz = (DensitySampler) xyzCtor.newInstance(sx, sz, sz, noise, xz, y);
                        shiftedCase(c, xyz, sx, sz, sz, noise, xz, y, nShifted == 0);
                        if (nShifted == 0 && rawDone.put(noise, true) == null) {
                            rawPoints(c, noise, NoiseGate.block(noise, xz, y, 1.0f, new TreeMap<>()));
                        }
                        nShifted++;
                    } else if (cn.endsWith("ShiftNoiseFunction$ShiftB$1")) {
                        if (nShiftB >= perClass) {
                            continue;
                        }
                        Noise noise = (Noise) NoiseGate.field(s.getClass(), "val$noise").get(s);
                        shiftBCase(c, s, noise, nShiftB == 0);
                        nShiftB++;
                    }
                }
                Boot.out(String.format("preset %-16s samplers %d, shifted %d (+ Xyz), shiftB %d; file so far %d cases, %d bytes", names[pi], nSampler, nShifted, nShiftB, f.cases(), f.bytes()));
            }
            Boot.out("DumpNoise: " + f.cases() + " cases, " + f.bytes() + " bytes; by kernel " + java.util.Arrays.toString(CASES));
        }
        System.exit(0);
    }
}
