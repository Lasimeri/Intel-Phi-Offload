import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.FillBlock;
import io.github.lasimeri.phioffload.card.Pool;
import io.github.lasimeri.phioffload.dp.card.DensityCard;
import io.github.lasimeri.phioffload.dp.flatten.Flattener;
import io.github.lasimeri.phioffload.offload.Offload;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;
import net.minecraft.resources.ResourceKey;
import net.minecraft.util.context.ContextMap;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.Beardifier;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.blending.Blender;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;
import net.minecraft.world.level.levelgen.structure.BoundingBox;

/**
 * The density path of the mod 0.6.0 end to end without the game, on several threads at once, driven the way the mixins drive
 * it: DensityCard.ahead where the biome stage ends and the terrain is queued, DensityCard.serve where doFill calls finalDensity
 * (on the Bound of a real NoiseChunk's cachingSamplers and its volume), a worker behind it (the card, or the software stand-in on
 * a window of its own). Real RandomStates and generator settings through Boot. Every buffer that reaches the caller must equal
 * what the game's own sampler leaves, bit for bit.
 *
 * Per thread, per chunk: asked ahead gate.lookahead (8) chunks early (every 6th chunk not asked at all, so the demand path and the not-ready
 * path are exercised), every 10th chunk (from the 8th) has a structure beard (a Beardifier that is not EMPTY), served. Threads
 * 0 to 2 run the overworld on one shared RandomState, thread 3 the nether, 4 the caves, 5 the end (whose program the gate checks
 * itself for host nodes: an end program that is not offloadable must come out of the game, counted as such).
 */
@SuppressWarnings("deprecation")
public final class OffloadGate6 {
    private static final int THREADS = Integer.getInteger("gate.threads", 6);
    private static final int CHUNKS = Integer.getInteger("gate.chunks", 40);
    private static final boolean LATE = Boolean.getBoolean("gate.late");
    private static final int THINK_MS = Integer.getInteger("gate.thinkMs", 40);
    private static final int LOOKAHEAD = Integer.getInteger("gate.lookahead", 8);
    private static final String[] NAMES = {"overworld", "nether", "caves", "end"};
    private static NoiseGeneratorSettings[] settings;
    private static RandomState[] states;
    private static boolean[] offloadable;
    private static Method picker;

    private static final class Tally {
        long chunks;
        long floats;
        long wrongFloats;
        long beard;
        long eligible;
        long eligibleFloats;
        long neverAsked;
        /** Expected outcomes of the beard prediction: [predicted][real], and the chunks nobody asked about (so nobody predicted). */
        long predBeardNone;
        long predBeardBeard;
        long predNoneNone;
        long predNoneBeard;
    }

    private static int presetOf(int thread) {
        return thread < 3 ? 0 : thread - 2;
    }

    private static NoiseChunk noiseChunk(int p, int cx, int cz, Beardifier beard) throws ReflectiveOperationException {
        Aquifer.FluidPicker fluids = (Aquifer.FluidPicker) picker.invoke(null, settings[p]);
        return new NoiseChunk(states[p], beard, settings[p], fluids, Blender.empty(), Boot.chunkVolume(settings[p], cx, cz));
    }

    private static boolean beard(int k) {
        return k >= 8 && k % 10 == 7;
    }

    /** What the gate's prediction says for chunk k: right for most, wrong the one way (beard predicted, none real) on every 13th and the other way (none predicted, beard real) on every 20th beard chunk. */
    private static boolean predictsBeard(int k) {
        if (beard(k)) {
            return k % 20 != 7;
        }
        return k % 13 == 3;
    }

    private static boolean neverAsked(int k) {
        return k % 6 == 5;
    }

    private static void chunks(Object generator, int thread, Tally t) throws Exception {
        int p = presetOf(thread);
        Beardifier real = new Beardifier(List.of(), List.of(), new BoundingBox(0, 0, 0, 1, 1, 1));
        for (int k = 0; k < CHUNKS; k++) {
            for (int a = k; a <= k + LOOKAHEAD && a < CHUNKS; a++) {
                if (a == k + LOOKAHEAD || k == 0) {
                    if (!neverAsked(a)) {
                        DensityCard.ahead(generator, states[p], settings[p], 16 * (thread * 64 + a), 16 * (a * 3 - 5 * thread), predictsBeard(a));
                    }
                }
            }
            if (THINK_MS > 0) {
                Thread.sleep(THINK_MS); // the time the game spends between asking for a chunk and its terrain task running
            }
            int cx = thread * 64 + k;
            int cz = k * 3 - 5 * thread;
            NoiseChunk nc = noiseChunk(p, cx, cz, beard(k) ? real : Beardifier.EMPTY);
            NoiseChunk ref = noiseChunk(p, cx, cz, beard(k) ? real : Beardifier.EMPTY);
            DensityVolume vol = nc.volume();
            DensitySampler.Bound bound = nc.cachingSamplers().get(settings[p].noiseRouter().finalDensity());
            DensitySampler.Bound want = ref.cachingSamplers().get(settings[p].noiseRouter().finalDensity());
            long wrong = 0;
            try (ScopedDensityBuffer got = DensityCard.serve(generator, bound, vol); ScopedDensityBuffer exp = want.sampleVolume(vol)) {
                for (int i = 0; i < vol.size(); i++) {
                    wrong += Float.floatToRawIntBits(got.get(i)) != Float.floatToRawIntBits(exp.get(i)) ? 1 : 0;
                }
            }
            nc.close();
            ref.close();
            t.chunks++;
            t.floats += vol.size();
            t.wrongFloats += wrong;
            t.beard += beard(k) ? 1 : 0;
            t.neverAsked += neverAsked(k) ? 1 : 0;
            if (!neverAsked(k)) {
                if (predictsBeard(k)) {
                    t.predBeardNone += beard(k) ? 0 : 1;
                    t.predBeardBeard += beard(k) ? 1 : 0;
                } else {
                    t.predNoneNone += beard(k) ? 0 : 1;
                    t.predNoneBeard += beard(k) ? 1 : 0;
                }
            }
            if (offloadable[p] && !beard(k)) {
                t.eligible++;
                t.eligibleFloats += vol.size();
            }
        }
    }

    private static Field permsF;
    private static Field fudgeF;
    private static final Field[] OFF = new Field[3];
    private static DoubleUnaryOperator wrap;
    private static Noise[] noise;
    private static final double[] SCALES = {0.00397706, 0.00390625, 0.000994265, 0.0106055, 0.5, 0.0208333, 0.125, 0.0636329, 1.0 / 3.0, 0.0312500};
    // sizeX, sizeY, sizeZ, relX, minY, relZ, stepX, stepY, stepZ: the density's own lattices (cell corners, 5 x 49 x 5) and others
    private static final int[][] SHAPE = {{5, 49, 5, 0, -64, 0, 4, 8, 4}, {5, 13, 5, 0, 0, 0, 4, 8, 4}, {3, 17, 3, -4, -64, -4, 8, 4, 8}};

    private static void stageSetup() throws ReflectiveOperationException {
        permsF = GradientNoise.class.getDeclaredField("perms");
        permsF.setAccessible(true);
        fudgeF = SmearedPerlinNoise.class.getDeclaredField("fudgeYScale");
        fudgeF.setAccessible(true);
        String[] names = {"offsetX", "offsetY", "offsetZ"};
        for (int i = 0; i < 3; i++) {
            OFF[i] = GradientNoise.class.getDeclaredField(names[i]);
            OFF[i].setAccessible(true);
        }
        Method wrapM = GradientNoise.class.getDeclaredMethod("wrap", double.class);
        wrapM.setAccessible(true);
        wrap = d -> {
            try {
                return (double) wrapM.invoke(null, d);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException(e);
            }
        };
        noise = new Noise[10];
        for (int i = 0; i < noise.length; i++) {
            noise[i] = i % 5 < 3 ? new PerlinNoise(RandomSource.create(977L * i + 20261115L))
                : new SmearedPerlinNoise(RandomSource.create(977L * i + 20261115L), i % 2 == 0 ? 8.0 : 1.5);
        }
    }

    /** One Perlin fill through the offload, or the game's code when the offload says so; compared with the game's own. Returns floats differing; counts host fills in byHost[0]. */
    private static long stageFill(long[] byHost, int n, int[] s, int ox, int oz, double scaleXz, double scaleY, float amp) throws ReflectiveOperationException {
        Noise ns = noise[n];
        DensityVolume vol = new DensityVolume(s[0], s[1], s[2], ox + s[3], s[4], oz + s[5], s[6], s[7], s[8]);
        DensityBuffer got = DensityBuffer.createUnpooled(vol.size());
        DensityBuffer want = DensityBuffer.createUnpooled(vol.size());
        got.fill(0.25f);
        want.fill(0.25f);
        boolean byCard = Offload.serve(ns, (byte[]) permsF.get(ns), OFF[0].getDouble(ns), OFF[1].getDouble(ns), OFF[2].getDouble(ns), wrap,
            ns instanceof SmearedPerlinNoise ? fudgeF.getDouble(ns) : Double.NaN, got, vol, scaleXz, scaleY, amp);
        if (!byCard) {
            ns.addToVolume(got, vol, scaleXz, scaleY, amp);
            byHost[0]++;
        }
        ns.addToVolume(want, vol, scaleXz, scaleY, amp);
        long wrong = 0;
        for (int i = 0; i < vol.size(); i++) {
            wrong += Float.floatToRawIntBits(got.get(i)) != Float.floatToRawIntBits(want.get(i)) ? 1 : 0;
        }
        return wrong;
    }

    /**
     * The terrain stage and its kinds (item 4 of docs/fronts/modglue2.md), one thread, the way the mixins drive a chunk: DensityCard.ahead with a
     * prediction, Offload.prefetch of the stage kind the prediction picks, Offload.begin, the fills that remain outside the final density
     * (6 of them, standing for the aquifer's samplers), DensityCard.serve, and, when the game had to compute the density, the 40 fills its sampler
     * makes (through Offload.serve, as the mixins would route them), Offload.end. Every 6th chunk (from the 5th) has a real beard, predicted right
     * except one chunk; every 6th chunk from the 3rd has none but is predicted to have one. Every float of every fill equals the game's own.
     */
    private static boolean stages(int run, String label, Object generator, Beardifier real) throws Exception {
        int p = 0;
        int chunks = 30;
        long[] stages0 = Offload.stageCounts();
        long[] counts0 = Offload.counts();
        long[] dcounts0 = DensityCard.counts();
        long wrong = 0;
        long[] byHost = new long[1];
        long demandLate = 0;
        long fillsLate = 0;
        long dpChunks = 0;
        for (int k = 0; k < chunks; k++) {
            int cx = 2000 + 8 * run + k;
            int cz = 3 * k - 11;
            int ox = 16 * cx;
            int oz = 16 * cz;
            boolean realBeard = k % 6 == 4;
            boolean predicted = k == 22 ? false : realBeard || (k % 6 == 2 && k >= 2);
            boolean card = DensityCard.ahead(generator, states[p], settings[p], ox, oz, predicted);
            Offload.prefetch(card ? Offload.TERRAIN_DP : Offload.TERRAIN, generator, ox, oz);
            Thread.sleep(THINK_MS);
            long[] cBefore = Offload.counts();
            long servedBefore = DensityCard.counts()[2];
            Offload.begin(Offload.TERRAIN, generator, ox, oz);
            for (int f = 0; f < 6; f++) {
                wrong += stageFill(byHost, f, SHAPE[2], ox, oz, SCALES[f], SCALES[f + 2], 0.5f + 0.125f * f);
            }
            NoiseChunk nc = noiseChunk(p, cx, cz, realBeard ? real : Beardifier.EMPTY);
            NoiseChunk ref = noiseChunk(p, cx, cz, realBeard ? real : Beardifier.EMPTY);
            DensityVolume vol = nc.volume();
            DensitySampler.Bound bound = nc.cachingSamplers().get(settings[p].noiseRouter().finalDensity());
            DensitySampler.Bound want = ref.cachingSamplers().get(settings[p].noiseRouter().finalDensity());
            try (ScopedDensityBuffer got = DensityCard.serve(generator, bound, vol); ScopedDensityBuffer exp = want.sampleVolume(vol)) {
                for (int i = 0; i < vol.size(); i++) {
                    wrong += Float.floatToRawIntBits(got.get(i)) != Float.floatToRawIntBits(exp.get(i)) ? 1 : 0;
                }
            }
            boolean fromCard = DensityCard.counts()[2] > servedBefore;
            dpChunks += fromCard ? 1 : 0;
            if (!fromCard) {
                for (int f = 0; f < 40; f++) {
                    wrong += stageFill(byHost, f % noise.length, SHAPE[f % 2], ox, oz, SCALES[f % SCALES.length], SCALES[(f * 3 + 1) % SCALES.length], 0.25f + 0.125f * (f % 9));
                }
            }
            Offload.end(Offload.TERRAIN);
            long[] cAfter = Offload.counts();
            if (k >= 12) {
                demandLate += cAfter[1] - cBefore[1] + cAfter[2] - cBefore[2];
                fillsLate += fromCard ? 6 : 46;
            }
            nc.close();
            ref.close();
        }
        long[] stages = Offload.stageCounts();
        long[] counts = Offload.counts();
        int[] learned = Offload.learnedFamilies(generator);
        long dpStages = stages[3] - stages0[3];
        long fullStages = stages[1] - stages0[1];
        long fullAfterAll = stages[4] - stages0[4];
        long demand = counts[1] - counts0[1] + counts[2] - counts0[2];
        long hostFills = counts[3] - counts0[3] + counts[4] - counts0[4];
        boolean ok = wrong == 0 && counts[7] == counts0[7] && DensityCard.counts()[7] == dcounts0[7];
        if (run == 0) {
            ok &= dpStages == 0 && learned[1] == 0; // CHECK: the game's density is used, so the density-on-the-card kind is never learned or begun
        } else {
            ok &= dpStages > 0 && fullStages > 0 && learned[1] > 0 && learned[1] <= 6 && learned[0] > learned[1];
            if (run == 2) {
                ok &= byHost[0] == 0 && hostFills == 0 && demandLate == 0 && fullAfterAll >= 1;
            } else {
                ok &= fullAfterAll == 0;
            }
        }
        System.out.printf("stages %-26s %d chunks on one thread: floats differing from the game %d (in %d fills); terrain stages of the full kind %d, with the density on the card %d"
            + " (the density came from the card for %d chunks); lattices learned: full recipe %d, density-on-the-card recipe %d; fills sent on demand %d (after warm-up %d of %d fills),"
            + " run by the host %d; stages that asked the full lattices after the game computed the density %d: %s%n", label, chunks, wrong, 6 * chunks + 40 * (chunks - dpChunks),
            fullStages, dpStages, dpChunks, learned[0], learned[1], demand, demandLate, fillsLate, byHost[0], fullAfterAll, ok ? "ok" : "NOT OK");
        return ok;
    }

    private static byte[] perms(int seed) {
        byte[] p = new byte[256];
        for (int i = 0; i < 256; i++) {
            p[i] = (byte) i;
        }
        long s = 0x9E3779B97F4A7C15L * (seed + 1);
        for (int i = 255; i > 0; i--) {
            s = s * 6364136223846793005L + 1442695040888963407L;
            int j = (int) ((s >>> 33) % (i + 1));
            byte t = p[i];
            p[i] = p[j];
            p[j] = t;
        }
        return p;
    }

    /**
     * Perlin tickets, as the offload's asks are, from a thread of its own, for as long as stop is clear: two identical fills a round, one
     * patient and one urgent, which must come back equal (finite, and not all zero). stats: tickets, floats compared, floats different, rounds with a bad answer.
     */
    private static void perlinLoop(AtomicBoolean stop, long[] stats, int id) {
        byte[] perms = perms(id);
        try {
            for (int round = 0; !stop.get(); round++) {
                float[][] got = new float[2][];
                FillBlock[] blocks = new FillBlock[2];
                CardLink.Ticket[] tickets = new CardLink.Ticket[2];
                for (int w = 0; w < 2; w++) {
                    FillBlock b = Pool.block();
                    int noise = b.noise(perms);
                    b.fill(noise, perms, 0.0, 0.0, 0.0, 16, 48, 16, 16 * (id * 50 + round % 50), -64, 16 * round, 1, 1, 1, 0.01, 0.01, 1.0f, Double.NaN, d -> d);
                    b.finish();
                    blocks[w] = b;
                    got[w] = new float[b.outFloats()];
                    tickets[w] = CardLink.submit(b, got[w], w == 1);
                }
                for (int w = 0; w < 2; w++) {
                    if (!tickets[w].await()) {
                        stats[3]++;
                    }
                    stats[0]++;
                }
                boolean nonzero = false;
                for (int i = 0; i < got[0].length; i++) {
                    stats[1]++;
                    float a = got[0][i];
                    nonzero |= a != 0.0f;
                    if (Float.floatToRawIntBits(a) != Float.floatToRawIntBits(got[1][i]) || Float.isNaN(a) || Float.isInfinite(a)) {
                        stats[2]++;
                    }
                }
                stats[3] += nonzero ? 0 : 1;
                Pool.give(blocks[0]);
                Pool.give(blocks[1]);
                Thread.sleep(1);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * The batching and the cutting: density asks in waves of 5, 24 and 70 chunks in a row from one thread (the first one finds the card idle,
     * the rest queue behind it, so the request that carries them holds up to 4, 23 and 69 chunks: 16 pieces, 4 pieces, whole), while Perlin tickets
     * of three other threads arrive between them. Every chunk is then served and compared float for float with the game's own sampler on a
     * second NoiseChunk. Returns false on any failure; prints one line.
     */
    private static boolean burst(int run, String label) throws Exception {
        int[] waves = {5, 24, 70};
        long[] pieces0 = DensityCard.pieceCounts();
        long[] counts0 = DensityCard.counts();
        long[] link0 = CardLink.otherCounts();
        long perlin0 = CardLink.batches();
        AtomicBoolean stop = new AtomicBoolean();
        long[][] stats = new long[3][4];
        Thread[] perlin = new Thread[3];
        for (int i = 0; i < perlin.length; i++) {
            int id = i;
            perlin[i] = new Thread(() -> perlinLoop(stop, stats[id], id), "gate-perlin-" + i);
            perlin[i].start();
        }
        long wrong = 0;
        long floats = 0;
        long total = 0;
        Beardifier none = Beardifier.EMPTY;
        for (int w = 0; w < waves.length; w++) {
            Object generator = new Object();
            int k = waves[w];
            int[] cxs = new int[k];
            int[] czs = new int[k];
            int[] x = new int[k];
            int[] z = new int[k];
            for (int i = 0; i < k; i++) {
                cxs[i] = 100000 + 4000 * run + 500 * w + i;
                czs[i] = 7 * i - 50;
                x[i] = 16 * cxs[i];
                z[i] = 16 * czs[i];
                DensityCard.ahead(generator, states[0], settings[0], x[i], z[i], false);
                Thread.sleep(0, 200_000);
            }
            total += k;
            long deadline = System.nanoTime() + 120_000_000_000L;
            while (DensityCard.pieceCounts()[10] - pieces0[10] < total && DensityCard.counts()[6] == counts0[6] && System.nanoTime() < deadline) {
                Thread.sleep(5);
            }
            for (int i = 0; i < k; i++) {
                Aquifer.FluidPicker fluids = (Aquifer.FluidPicker) picker.invoke(null, settings[0]);
                NoiseChunk nc = new NoiseChunk(states[0], none, settings[0], fluids, Blender.empty(), Boot.chunkVolume(settings[0], cxs[i], czs[i]));
                NoiseChunk ref = new NoiseChunk(states[0], none, settings[0], fluids, Blender.empty(), Boot.chunkVolume(settings[0], cxs[i], czs[i]));
                DensityVolume vol = nc.volume();
                DensitySampler.Bound bound = nc.cachingSamplers().get(settings[0].noiseRouter().finalDensity());
                DensitySampler.Bound want = ref.cachingSamplers().get(settings[0].noiseRouter().finalDensity());
                try (ScopedDensityBuffer got = DensityCard.serve(generator, bound, vol); ScopedDensityBuffer exp = want.sampleVolume(vol)) {
                    for (int j = 0; j < vol.size(); j++) {
                        wrong += Float.floatToRawIntBits(got.get(j)) != Float.floatToRawIntBits(exp.get(j)) ? 1 : 0;
                    }
                }
                floats += vol.size();
                nc.close();
                ref.close();
            }
        }
        stop.set(true);
        for (Thread t : perlin) {
            t.join();
        }
        if (DensityCard.counts()[6] != counts0[6]) {
            System.out.println("burst: the card failed: " + DensityCard.report().get(0));
        }
        long[] pieces = DensityCard.pieceCounts();
        long[] counts = DensityCard.counts();
        long[] link = CardLink.otherCounts();
        long requests = pieces[0] - pieces0[0] + pieces[3] - pieces0[3] + pieces[6] - pieces0[6];
        long chunks = pieces[10] - pieces0[10];
        long served = counts[2] - counts0[2];
        long compared = counts[4] - counts0[4];
        long different = counts[5] - counts0[5];
        long errors = counts[6] - counts0[6] + counts[7] - counts0[7];
        long perlinTickets = 0;
        long perlinCompared = 0;
        long perlinDifferent = 0;
        long perlinBad = 0;
        for (long[] s : stats) {
            perlinTickets += s[0];
            perlinCompared += s[1];
            perlinDifferent += s[2];
            perlinBad += s[3];
        }
        long fine = pieces[0] - pieces0[0];
        long cols = pieces[3] - pieces0[3];
        long whole = pieces[6] - pieces0[6];
        long interleaved = link[1] - link0[1];
        boolean ok = wrong == 0 && chunks == total && errors == 0 && requests > 0 && (double) chunks / requests > 1.0 && fine > 0 && cols > 0 && whole > 0
            && perlinBad == 0 && perlinDifferent == 0 && perlinTickets > 0 && CardLink.batches() > perlin0 && interleaved > 0;
        ok &= run == 0 ? served == 0 && compared == floats && different == 0 : served == total && compared == 0;
        System.out.printf("burst %-26s %d chunks in waves of 5, 24, 70 (%d floats): floats differing from the game %d; %d density requests carried %d chunks (%.2f a request):"
            + " cut as 16 pieces %d requests (%d chunks, %d pieces), 4 pieces %d (%d chunks, %d pieces), whole %d (%d chunks, %d pieces), cut less finely than asked %d;"
            + " served from the card %d, check compared %d different %d; Perlin: %d tickets, %d floats compared between twin tickets, %d different, %d bad answers, Perlin requests %d;"
            + " density tickets submitted right after a Perlin ticket and batched with it %d: %s%n", label, total, floats, wrong, requests, chunks,
            requests == 0 ? 0.0 : (double) chunks / requests, fine, pieces[1] - pieces0[1], pieces[2] - pieces0[2], cols, pieces[4] - pieces0[4],
            pieces[5] - pieces0[5], whole, pieces[7] - pieces0[7], pieces[8] - pieces0[8], pieces[9] - pieces0[9], served, compared, different, perlinTickets,
            perlinCompared, perlinDifferent, perlinBad, CardLink.batches() - perlin0, interleaved, ok ? "ok" : "NOT OK");
        return ok;
    }

    public static void main(String[] args) throws Exception {
        Boot.lookup();
        stageSetup();
        picker = NoiseBasedChunkGenerator.class.getDeclaredMethod("createFluidPicker", NoiseGeneratorSettings.class);
        picker.setAccessible(true);
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.NETHER,
            NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.END);
        settings = new NoiseGeneratorSettings[keys.size()];
        states = new RandomState[keys.size()];
        offloadable = new boolean[keys.size()];
        StringBuilder known = new StringBuilder();
        for (int i = 0; i < keys.size(); i++) {
            settings[i] = Boot.settings(keys.get(i));
            states[i] = Boot.randomState(settings[i], 20261115L + 7 * i);
            Flattener.Result r = Flattener.flatten(states[i].getSampler(settings[i].noiseRouter().finalDensity()), true);
            offloadable[i] = r.hostCount == 0;
            known.append(String.format(" %s: %d nodes, %d host, %s;", NAMES[i], r.nodeCount, r.hostCount, offloadable[i] ? "offloadable" : "NOT offloadable"));
        }
        System.out.println("programs (the gate's own flatten):" + known);
        boolean pass = true;

        // control 1: the comparison of this gate must see one flipped bit
        float a = 0.5f;
        boolean seen = Float.floatToRawIntBits(a) != Float.floatToRawIntBits(Float.intBitsToFloat(Float.floatToRawIntBits(a) ^ 1));
        System.out.println("control: one flipped bit is seen by the gate's comparison: " + (seen ? "yes" : "NO"));
        pass &= seen;

        // a context that holds a blender: the game's own result must come out, counted as blending
        {
            Offload.configure(Offload.Mode.ON, true);
            RandomState rs = states[0];
            SamplerContext ctx = SamplerContext.builder().setUserFields(ContextMap.builder().set(Beardifier.CONTEXT_KEY, Beardifier.EMPTY)
                .set(Blender.CONTEXT_KEY, Blender.empty()).build()).useBufferArena(rs.acquireDensityBufferPool()).enableCaches().build();
            DensitySampler.Bound b = rs.samplersWithContext(ctx).get(settings[0].noiseRouter().finalDensity());
            DensityVolume v = Boot.chunkVolume(settings[0], 900, 900);
            long before = DensityCard.byGame("blending");
            String outcome;
            try {
                DensityCard.serve(new Object(), b, v).close();
                outcome = "game's result returned";
            } catch (RuntimeException e) {
                outcome = "the game's own sampler threw (" + e.getClass().getSimpleName() + "), which the gate's synthetic context cannot avoid";
            }
            long n = DensityCard.byGame("blending") - before;
            System.out.println("blending context: counted as computed by the game for blending: " + n + "; " + outcome);
            pass &= n == 1;
        }

        String[] label = {"CHECK", "ON, fallback to the host", "ON, no fallback"};
        for (int run = LATE ? 2 : 0; run < 3; run++) {
            Offload.configure(run == 0 ? Offload.Mode.CHECK : Offload.Mode.ON, run != 2);
            Object[] generator = new Object[keys.size()];
            for (int i = 0; i < generator.length; i++) {
                generator[i] = new Object();
            }
            long[] before = DensityCard.counts();
            long[] predBefore = DensityCard.predictionCounts();
            long[] modeBefore = DensityCard.pieceCounts();
            long nanBefore = DensityCard.byGame("not offloadable");
            Tally[] tally = new Tally[THREADS];
            Thread[] thread = new Thread[THREADS];
            Throwable[] died = new Throwable[1];
            long t0 = System.nanoTime();
            for (int i = 0; i < THREADS; i++) {
                int id = i;
                tally[i] = new Tally();
                thread[i] = new Thread(() -> {
                    try {
                        chunks(generator[presetOf(id)], id, tally[id]);
                    } catch (Throwable e) {
                        synchronized (died) {
                            died[0] = e;
                        }
                    }
                }, "gate-" + i);
                thread[i].start();
            }
            Tally sum = new Tally();
            for (int i = 0; i < THREADS; i++) {
                thread[i].join();
                sum.chunks += tally[i].chunks;
                sum.floats += tally[i].floats;
                sum.wrongFloats += tally[i].wrongFloats;
                sum.beard += tally[i].beard;
                sum.eligible += tally[i].eligible;
                sum.eligibleFloats += tally[i].eligibleFloats;
                sum.neverAsked += tally[i].neverAsked;
                sum.predBeardNone += tally[i].predBeardNone;
                sum.predBeardBeard += tally[i].predBeardBeard;
                sum.predNoneNone += tally[i].predNoneNone;
                sum.predNoneBeard += tally[i].predNoneBeard;
            }
            double seconds = (System.nanoTime() - t0) / 1e9;
            long[] after = DensityCard.counts();
            long[] predAfter = DensityCard.predictionCounts();
            long[] modeAfter = DensityCard.pieceCounts();
            long askedAhead = after[0] - before[0];
            long demand = after[1] - before[1];
            long served = after[2] - before[2];
            long byGame = after[3] - before[3];
            long compared = after[4] - before[4];
            long different = after[5] - before[5];
            long errors = after[6] - before[6];
            long faults = after[7] - before[7];
            long requests = after[9] - before[9];
            long jobs = after[10] - before[10];
            long chunksCarried = after[11] - before[11];
            long predWrongBeard = predAfter[2] - predBefore[2];
            long predRightBeard = predAfter[3] - predBefore[3];
            long predRightNone = predAfter[4] - predBefore[4];
            long predWrongNone = predAfter[5] - predBefore[5];
            long unpredicted = predAfter[6] - predBefore[6];
            long notOffloadable = DensityCard.byGame("not offloadable") - nanBefore;
            boolean ok = died[0] == null && sum.wrongFloats == 0 && errors == 0 && faults == 0 && different == 0 && sum.chunks == (long) THREADS * CHUNKS
                && askedAhead > 0 && requests > 0;
            // the beard prediction (made at ask time, by the gate's rule) against the real context at the serving point: every outcome as expected, both ways wrong covered
            ok &= predWrongBeard == sum.predBeardNone && predRightBeard == sum.predBeardBeard && predRightNone == sum.predNoneNone && predWrongNone == sum.predNoneBeard
                && unpredicted == sum.neverAsked;
            if (!LATE) {
                ok &= sum.predBeardNone > 0 && sum.predNoneBeard > 0 && sum.predBeardBeard > 0 && sum.predNoneNone > 0;
            }
            if (run == 0) {
                // the card computed every eligible chunk and every float was compared; the game's result went into the world
                ok &= served == 0 && compared == sum.eligibleFloats && byGame == sum.chunks - sum.eligible;
            } else if (run == 1) {
                // every chunk is either from the card or from the game; the beard and not-offloadable chunks are the game's, with their reason
                ok &= served + byGame == sum.chunks && 2 * served >= sum.eligible && byGame >= sum.beard + notOffloadable && compared == 0;
            } else {
                // the host never computes an eligible chunk: it waits for the card; what the game computed is exactly beard and not offloadable
                ok &= served == sum.eligible && byGame == sum.chunks - sum.eligible && demand >= sum.neverAsked / 2 && compared == 0;
                if (LATE) {
                    long retries = CardLink.retries();
                    System.out.printf("late card: the link repeated its request %d times over %.2f s before the worker came back%n", retries, seconds);
                    ok &= retries > 0 && seconds >= 3.0;
                }
            }
            System.out.printf("%-26s %d threads x %d chunks in %.2f s: chunks %d (%d floats), floats differing from the game %d; asked ahead %d, on demand %d,"
                + " served from the card %d, computed by the game %d (beard %d, not offloadable %d); check compared %d, different %d; %d requests of %.2f chunks and %.2f pieces;"
                + " errors %d, faults %d; beard prediction at the serving point: beard predicted and none real %d, beard and beard %d, none and none %d,"
                + " none predicted and a beard real %d, not predicted %d%s: %s%n", label[run], THREADS, CHUNKS, seconds, sum.chunks, sum.floats, sum.wrongFloats,
                askedAhead, demand, served, byGame, sum.beard, notOffloadable, compared, different, requests,
                requests == 0 ? 0.0 : (double) chunksCarried / requests, requests == 0 ? 0.0 : (double) jobs / requests, errors, faults, predWrongBeard,
                predRightBeard, predRightNone, predWrongNone, unpredicted, died[0] == null ? "" : "; a thread died: " + died[0], ok ? "ok" : "NOT OK");
            if (died[0] != null) {
                died[0].printStackTrace(System.out);
            }
            pass &= ok;
            pass &= burst(run, label[run]);
            pass &= stages(run, label[run], new Object(), new Beardifier(List.of(), List.of(), new BoundingBox(0, 0, 0, 1, 1, 1)));
        }
        for (String line : DensityCard.report()) {
            System.out.println(line);
        }
        System.out.println(pass ? "PASS" : "FAIL");
        System.exit(pass ? 0 : 1);
    }
}
