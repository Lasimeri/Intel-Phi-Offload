import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import io.github.lasimeri.phioffload.dp.flatten.SamplerTree;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.Arrays;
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
 * Host timing of the overworld finalDensity over one chunk volume: the game's own whole-tree sampleVolume against dp_density (libdplink.so, one thread each).
 * 200 chunks a round, 5 rounds, the two interleaved (the order alternates by round), after a warm up of both; median and range of milliseconds a chunk.
 * Also the share of nodes and of register floats (points) that run in kernels, as aliases and as host nodes, for the fold and the host variant.
 * Usage: LinkBench libdplink.so [chunks 200] [rounds 5]
 */
@SuppressWarnings("restricted")
public final class LinkBench {
    static float sink;

    static void shares(String label, Flattener.Result r, DensityVolume req) {
        DensityVolume[] vols = r.volumes(req);
        long kn = 0, an = 0, hn = 0, kp = 0, ap = 0, hp = 0;
        Map<String, long[]> byOp = new TreeMap<>();
        for (int n = 0; n < r.nodeCount; n++) {
            long pts = LinkGate.pad16(vols[r.dom[n]].size());
            if (r.op[n] == Flattener.OP_HOST) {
                hn++;
                hp += pts;
                byOp.computeIfAbsent("HOST " + SamplerTree.className(r.sampler[n]), k -> new long[2]);
                byOp.get("HOST " + SamplerTree.className(r.sampler[n]))[0]++;
                byOp.get("HOST " + SamplerTree.className(r.sampler[n]))[1] += pts;
            } else if ((r.flags[n] & Flattener.NF_ALIAS) != 0) {
                an++;
                ap += pts;
            } else {
                kn++;
                kp += pts;
                long[] c = byOp.computeIfAbsent(LinkGate.opName(r.op[n]), k -> new long[2]);
                c[0]++;
                c[1] += pts;
            }
        }
        Boot.out(String.format("%s: nodes %d = kernel %d (%.1f %%) + alias %d (%.1f %%) + host %d (%.1f %%); register floats %d = kernel %d (%.2f %%) + alias %d (%.2f %%) + host %d (%.2f %%)", label,
            r.nodeCount, kn, 100.0 * kn / r.nodeCount, an, 100.0 * an / r.nodeCount, hn, 100.0 * hn / r.nodeCount, kp + ap + hp, kp, 100.0 * kp / (kp + ap + hp), ap,
            100.0 * ap / (kp + ap + hp), hp, 100.0 * hp / (kp + ap + hp)));
        StringBuilder sb = new StringBuilder("   by op (nodes, register floats):");
        for (var e : byOp.entrySet()) {
            sb.append(' ').append(e.getKey()).append('=').append(e.getValue()[0]).append('/').append(e.getValue()[1]);
        }
        Boot.out(sb.toString());
    }

    static double median(double[] a) {
        double[] b = a.clone();
        Arrays.sort(b);
        return b[b.length / 2];
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        LinkGate.bind(args[0]);
        int chunks = args.length > 1 ? Integer.parseInt(args[1]) : 200;
        int rounds = args.length > 2 ? Integer.parseInt(args[2]) : 5;
        Thread t = new Thread(null, () -> {
            try {
                NoiseGeneratorSettings settings = Boot.settings(NoiseGeneratorSettings.OVERWORLD);
                RandomState state = Boot.randomState(settings, 20261115L);
                DensityFunction df = (DensityFunction) NoiseRouter.class.getMethod("finalDensity").invoke(settings.noiseRouter());
                DensitySampler root = Boot.sampler(state, df);
                Flattener.Result fold = Flattener.flatten(root, true);
                Flattener.Result host = Flattener.flatten(root, false);
                DensityVolume req = Boot.chunkVolume(settings, 3, -7);
                shares("overworld finalDensity fold variant", fold, req);
                shares("overworld finalDensity host variant (context nodes as host registers)", host, req);
                int total = chunks * (rounds + 1);
                DensityVolume[] vs = new DensityVolume[total];
                long x = 987654321L;
                for (int i = 0; i < total; i++) {
                    x = x * 6364136223846793005L + 1442695040888963407L;
                    int cx = (int) ((x >>> 33) % 2001) - 1000;
                    x = x * 6364136223846793005L + 1442695040888963407L;
                    int cz = (int) ((x >>> 33) % 2001) - 1000;
                    vs[i] = Boot.chunkVolume(settings, cx, cz);
                }
                try (Arena a = Arena.ofConfined()) {
                    MemorySegment blk = LinkGate.alloc(a, fold.block.length);
                    MemorySegment.copy(fold.block, 0, blk, ValueLayout.JAVA_BYTE, 0, fold.block.length);
                    long len = fold.block.length;
                    MemorySegment vseg = LinkGate.volSeg(a, vs[0]);
                    long ab = LinkGate.arenaBytes(blk, len, vseg);
                    MemorySegment arena = LinkGate.alloc(a, ab), out = LinkGate.alloc(a, 4L * LinkGate.pad16(vs[0].size()));
                    MemorySegment hr = LinkGate.alloc(a, 64);
                    MemorySegment[] segs = new MemorySegment[total];
                    for (int i = 0; i < total; i++) {
                        segs[i] = LinkGate.volSeg(a, vs[i]);
                    }
                    Boot.out(String.format("arena %d bytes (%.2f MiB), program %d bytes, %d nodes, chunk volume %d floats", ab, ab / 1048576.0, len, fold.nodeCount, vs[0].size()));
                    double[] gameMs = new double[rounds], dpMs = new double[rounds];
                    for (int round = -1; round < rounds; round++) { // round -1 warms both up
                        int base = (round + 1) * chunks;
                        for (int pass = 0; pass < 2; pass++) {
                            boolean game = ((pass + round + 1) & 1) == 0;
                            long t0 = System.nanoTime();
                            for (int i = 0; i < chunks; i++) {
                                if (game) {
                                    DensityBuffer b = DensityBuffer.createUnpooled(vs[base + i].size());
                                    root.sampleVolume(SamplerContext.EMPTY_UNCACHED, b, vs[base + i]);
                                    sink += b.get(i);
                                } else {
                                    int rc = LinkGate.density(blk, len, segs[base + i], hr, arena, ab, out);
                                    if (rc != 0) {
                                        throw new IllegalStateException("dp_density " + rc);
                                    }
                                    sink += out.getAtIndex(ValueLayout.JAVA_FLOAT, i);
                                }
                            }
                            double ms = (System.nanoTime() - t0) / 1e6;
                            if (round >= 0) {
                                (game ? gameMs : dpMs)[round] = ms;
                            }
                        }
                    }
                    Boot.out(String.format("game  whole-tree sampleVolume : per round (ms for %d chunks) %s", chunks, Arrays.toString(gameMs)));
                    Boot.out(String.format("dp_density (flatten+link, C)  : per round (ms for %d chunks) %s", chunks, Arrays.toString(dpMs)));
                    double mg = median(gameMs) / chunks, md = median(dpMs) / chunks;
                    double[] sg = gameMs.clone(), sd = dpMs.clone();
                    Arrays.sort(sg);
                    Arrays.sort(sd);
                    Boot.out(String.format("ms per chunk: game median %.3f (range %.3f to %.3f); dp_density median %.3f (range %.3f to %.3f); game / dp = %.2f (sink %f)", mg, sg[0] / chunks,
                        sg[rounds - 1] / chunks, md, sd[0] / chunks, sd[rounds - 1] / chunks, mg / md, sink));
                }
            } catch (Throwable e) {
                e.printStackTrace();
                System.exit(2);
            }
        }, "bench", 256L << 20);
        t.start();
        t.join();
    }
}
