import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.NoiseRouter;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * Writes whole density programs and the game's own answers to one file, so that dp_density can be
 * replayed where no JVM exists: on the card (out/harness/dpcard/replay_density.c). For every preset
 * and every NoiseRouter function: the folded program of the Flattener (no context nodes); a program
 * that still holds a host node (FindTopSurface, EndIsland, Log, Pow) is skipped and counted, since a
 * replay without the game cannot fill its registers. Per program seven volumes: three chunk volumes
 * (one of them 30 million blocks out), two coarse lattices (steps 4 and 8), two odd ones.
 *
 * File, little-endian, every part a multiple of 64 bytes:
 *   head 64 B: magic "DPCD", version 1, programs
 *   per program: 128 B (name[96], program bytes u64, cases u32, nodes u32), the program block,
 *     per case: struct dp_vol (64 B), then npad float32 (the game's answer; padding lanes zero)
 *
 *   java DumpDensity FILE [SEED]
 */
public final class DumpDensity {
    private static final String[] NAMES = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
    private static final String[] FUNCS = {"temperature", "vegetation", "continents", "erosion", "depth", "ridges", "chunkSurfaceLevel", "finalDensity"};

    private DumpDensity() {}

    private static List<DensityVolume> volumes(NoiseGeneratorSettings s) {
        int minY = s.noiseSettings().minY();
        int h = s.noiseSettings().height();
        List<DensityVolume> out = new ArrayList<>();
        out.add(Boot.chunkVolume(s, 3, -7));
        out.add(Boot.chunkVolume(s, -411, 262));
        out.add(Boot.chunkVolume(s, 1875000, -1875000));
        out.add(new DensityVolume(4, h / 4, 4, -40 * 16, minY, 11 * 16, 4, 4, 4));
        out.add(new DensityVolume(2, h / 8, 2, 27 * 16, minY, -66 * 16, 8, 8, 8));
        out.add(new DensityVolume(7, 40, 9, 5, minY + 3, -13, 1, 1, 1));
        out.add(new DensityVolume(11, 17, 6, -22, minY + 1, 41, 2, 3, 5));
        return out;
    }

    private static ByteBuffer le(int bytes) {
        return ByteBuffer.allocate(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static int pad(int n, int to) {
        return (n + to - 1) / to * to;
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        long seed = args.length > 1 ? Long.parseLong(args[1]) : 20261115L;
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        int programs = 0;
        int skipped = 0;
        long cases = 0;
        long floats = 0;
        StringBuilder skippedNames = new StringBuilder();
        try (FileChannel ch = FileChannel.open(Path.of(args[0]), StandardOpenOption.CREATE, StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING)) {
            ch.write(le(64)); // the head, rewritten at the end
            for (int k = 0; k < NAMES.length; k++) {
                NoiseGeneratorSettings settings = Boot.settings(keys.get(k));
                RandomState state = Boot.randomState(settings, seed + 7 * k);
                for (String fn : FUNCS) {
                    DensityFunction df = (DensityFunction) NoiseRouter.class.getMethod(fn).invoke(settings.noiseRouter());
                    DensitySampler root = Boot.sampler(state, df);
                    Flattener.Result r = Flattener.flatten(root, true);
                    boolean host = false;
                    for (int n = 0; n < r.nodeCount; n++) {
                        host |= r.op[n] == Flattener.OP_HOST;
                    }
                    if (host) {
                        skipped++;
                        skippedNames.append(' ').append(NAMES[k]).append('-').append(fn);
                        continue;
                    }
                    List<DensityVolume> vs = volumes(settings);
                    ByteBuffer ph = le(128);
                    byte[] name = (NAMES[k] + "-" + fn).getBytes(java.nio.charset.StandardCharsets.US_ASCII);
                    ph.put(name, 0, Math.min(name.length, 95));
                    ph.position(96);
                    ph.putLong(r.block.length).putInt(vs.size()).putInt(r.nodeCount);
                    ph.position(0);
                    ch.write(ph);
                    ByteBuffer pb = le(pad(r.block.length, 64));
                    pb.put(r.block);
                    pb.position(0);
                    ch.write(pb);
                    for (DensityVolume v : vs) {
                        float[] want = Boot.sample(state, df, v);
                        int n = v.size();
                        int npad = pad(n, 16);
                        ByteBuffer cb = le(64 + 4 * npad);
                        cb.putInt(v.sizeX()).putInt(v.sizeY()).putInt(v.sizeZ()).putInt(v.minBlockX()).putInt(v.minBlockY()).putInt(v.minBlockZ())
                            .putInt(v.stepBlockX()).putInt(v.stepBlockY()).putInt(v.stepBlockZ()).putInt(n).putInt(npad);
                        cb.position(64);
                        for (int i = 0; i < n; i++) {
                            cb.putInt(Float.floatToRawIntBits(want[i]));
                        }
                        cb.position(0);
                        ch.write(cb);
                        cases++;
                        floats += n;
                    }
                    programs++;
                }
            }
            ByteBuffer head = le(64);
            head.putInt(0x44435044).putInt(1).putInt(programs);
            head.position(0);
            ch.write(head, 0);
            Boot.out("DumpDensity: seed " + seed + ", programs " + programs + ", cases " + cases + ", floats of the game " + floats + ", bytes " + ch.size()
                + "; skipped " + skipped + " programs with host nodes:" + skippedNames);
        }
    }
}
