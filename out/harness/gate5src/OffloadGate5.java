import io.github.lasimeri.phioffload.offload.Offload;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.GradientNoise;
import net.minecraft.world.level.levelgen.synth.Noise;
import net.minecraft.world.level.levelgen.synth.PerlinNoise;
import net.minecraft.world.level.levelgen.synth.SmearedPerlinNoise;

/**
 * The offload engine of 0.5.0 end to end without the game, on several threads at once: real
 * PerlinNoise and SmearedPerlinNoise objects, the mod's Offload driven the way its mixins drive it
 * (a chunk's biome stage, the terrain asked ahead, the terrain stage, fills outside any stage), a
 * worker behind it (the card, or the software stand-in on a window of its own). Every buffer must
 * equal what the game's own code leaves in it, bit for bit.
 *
 * A chunk's terrain asks for: 40 fills of fixed shape; 3 fills whose height and place in y change
 * with the chunk (sub-ranges of a fixed lattice, as the game's cave noises are); every 7th chunk a
 * fill of a scale never seen before; one fill far from the chunk. After each thread's first two
 * chunks the fixed and the changing fills must all come from a lattice asked ahead of time.
 */
@SuppressWarnings("deprecation")
public final class OffloadGate5 {
    private static final int THREADS = Integer.getInteger("gate.threads", 6);
    private static final int CHUNKS = Integer.getInteger("gate.chunks", 30);
    private static Field permsF;
    private static Field fudgeF;
    private static final Field[] OFF = new Field[3];
    private static DoubleUnaryOperator wrap;
    private static Noise[] noise;
    private static final double[] SCALES = {0.00397706, 0.00390625, 0.000994265, 0.0106055, 0.5, 0.0208333, 0.125, 0.0636329, 1.0 / 3.0, 0.0312500};
    // sizeX, sizeY, sizeZ, relX, minY, relZ, stepX, stepY, stepZ
    private static final int[][] SHAPE = {{5, 49, 5, 0, -64, 0, 4, 8, 4}, {16, 384, 16, 0, -64, 0, 1, 1, 1}, {3, 17, 3, -4, -64, -4, 8, 4, 8},
        {11, 1, 11, -12, 0, -12, 4, 1, 4}, {11, 11, 1, -12, -20, 3, 4, 4, 1}, {5, 13, 5, 0, 0, 0, 4, 8, 4}};

    private static final class Tally {
        long fills;
        long wrong;
        long byHost;
        long lateFills;
        long lateByHost;
        long unpredictable;
        long unpredictableByHost;
        long column;
        long columnLate;
        long columnByHost;
    }

    /** One fill through the offload, or through the game's code when the offload says so; then the comparison. True when the offload did it. */
    private static boolean fill(Tally t, int n, int sx, int sy, int sz, int minX, int minY, int minZ, int stepX, int stepY, int stepZ,
        double scaleXz, double scaleY, float amp) throws Exception {
        Noise ns = noise[n];
        DensityVolume vol = new DensityVolume(sx, sy, sz, minX, minY, minZ, stepX, stepY, stepZ);
        DensityBuffer got = DensityBuffer.createUnpooled(vol.size());
        DensityBuffer want = DensityBuffer.createUnpooled(vol.size());
        got.fill(0.25f);
        want.fill(0.25f);
        boolean byCard = Offload.serve(ns, (byte[]) permsF.get(ns), OFF[0].getDouble(ns), OFF[1].getDouble(ns), OFF[2].getDouble(ns), wrap,
            ns instanceof SmearedPerlinNoise ? fudgeF.getDouble(ns) : Double.NaN, got, vol, scaleXz, scaleY, amp);
        if (!byCard) {
            ns.addToVolume(got, vol, scaleXz, scaleY, amp);
        }
        ns.addToVolume(want, vol, scaleXz, scaleY, amp);
        for (int i = 0; i < vol.size(); i++) {
            t.wrong += Float.floatToRawIntBits(got.get(i)) != Float.floatToRawIntBits(want.get(i)) ? 1 : 0;
        }
        t.fills++;
        t.byHost += byCard ? 0 : 1;
        return byCard;
    }

    private static void chunks(Object generator, int thread, Tally t) throws Exception {
        for (int k = 0; k < CHUNKS; k++) {
            int ox = 16 * (thread * 100 + k);
            int oz = 16 * (k * 3 - 7 * thread);
            boolean late = k >= 2;
            Offload.begin(Offload.BIOMES, generator, ox, oz);
            for (int f = 0; f < 3; f++) {
                boolean c = fill(t, f, 4, 24, 4, ox, -64, oz, 4, 16, 4, SCALES[f], SCALES[f + 3], 1.0f);
                t.lateFills += late ? 1 : 0;
                t.lateByHost += late && !c ? 1 : 0;
            }
            Offload.end(Offload.BIOMES);
            Offload.prefetch(Offload.TERRAIN, generator, ox, oz);
            Offload.begin(Offload.TERRAIN, generator, ox, oz);
            for (int f = 0; f < 40; f++) {
                int[] s = SHAPE[f % 20 == 0 ? 1 : f % 5 == 1 ? 0 : 2 + f % 4];
                float amp = 0.25f + 0.125f * (f % 9) - (f % 4 == 3 ? 1.5f : 0.0f);
                boolean c = fill(t, f % noise.length, s[0], s[1], s[2], ox + s[3], s[4], oz + s[5], s[6], s[7], s[8], SCALES[f % SCALES.length],
                    SCALES[(f * 3 + 1) % SCALES.length], amp);
                t.lateFills += late ? 1 : 0;
                t.lateByHost += late && !c ? 1 : 0;
            }
            // the game's second shift noise: sampled at (z, x, 0), so the fill's x follows the chunk's z and its y the chunk's x
            for (int f = 0; f < 6; f++) {
                boolean c = fill(t, f, 11, 11, 1, oz - 12, ox - 12, 0, 4, 4, 1, SCALES[f], SCALES[f], 1.0f);
                t.lateFills += k >= 4 ? 1 : 0;
                t.lateByHost += k >= 4 && !c ? 1 : 0;
            }
            // heights the chunk decides: the first two chunks of a thread span the whole lattice, the rest take parts of it
            int h = Math.floorMod(ox * 31 + oz * 17 + thread, 1000);
            for (int d = 0; d < 3; d++) {
                int sy = k == 0 || k == 1 ? 38 : 9 + (h + 7 * d) % 30;
                int y0 = k == 0 ? 0 : k == 1 ? 11 : (h * 3 + d) % (49 - sy + 1);
                int sx = d == 2 ? 3 : 5;
                boolean c = fill(t, 4 + d, sx, sy, 5, ox + (d == 2 ? 4 : 0), -64 + 8 * y0, oz, 4, 8, 4, 0.0312500, 0.0318165, 0.75f);
                t.lateFills += late ? 1 : 0;
                t.lateByHost += late && !c ? 1 : 0;
            }
            if (k % 7 == 3) {
                boolean c = fill(t, 1, 5, 21, 5, ox, -64, oz, 4, 8, 4, 0.01 + 1e-4 * k + 1e-3 * thread, 0.02, 1.0f);
                t.unpredictable++;
                t.unpredictableByHost += c ? 0 : 1;
            }
            boolean far = fill(t, 2, 1, 20, 1, ox + 500 + k, 0, oz - 300, 1, 8, 1, 0.0208333, 0.125, 1.0f);
            t.unpredictable++;
            t.unpredictableByHost += far ? 0 : 1;
            Offload.end(Offload.TERRAIN);
            // a height query the way structure placement makes one: a stage of its own at the column, six fills on the column and two on its cell
            int cx = ox + k % 4;
            int cz = oz + 9 + k % 2;
            Offload.begin(Offload.COLUMN, generator, cx, cz);
            for (int f = 0; f < 8; f++) {
                boolean c = f < 6 ? fill(t, f, 1, 48, 1, cx, -64, cz, 1, 8, 1, SCALES[f], SCALES[f + 2], 1.0f)
                    : fill(t, f, 2, 49, 2, cx & ~3, -64, cz & ~3, 4, 8, 4, SCALES[f], SCALES[f + 2], 0.5f);
                t.column++;
                t.columnLate += k >= 8 ? 1 : 0;
                t.columnByHost += c ? 0 : 1;
            }
            Offload.end(Offload.COLUMN);
            for (int f = 0; f < 2; f++) {
                boolean c = fill(t, 6 + f, 1, 48, 1, ox * 3 + f, -64, oz - 5 * f, 1, 8, 1, 0.0106055, 0.0636329, 1.0f);
                t.unpredictable++;
                t.unpredictableByHost += c ? 0 : 1;
            }
        }
    }

    public static void main(String[] args) throws Exception {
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
            noise[i] = i % 5 < 3 ? new PerlinNoise(RandomSource.create(977L * i + 20261114L))
                : new SmearedPerlinNoise(RandomSource.create(977L * i + 20261114L), i % 2 == 0 ? 8.0 : 1.5);
        }
        boolean pass = true;
        String[] label = {"ON, no fallback", "ON, fallback to the host", "CHECK"};
        for (int run = 0; run < 3; run++) {
            Offload.configure(run == 2 ? Offload.Mode.CHECK : Offload.Mode.ON, run != 0);
            Object generator = new Object();
            long[] before = Offload.counts();
            Tally[] tally = new Tally[THREADS];
            Thread[] thread = new Thread[THREADS];
            Throwable[] died = new Throwable[1];
            long t0 = System.nanoTime();
            for (int i = 0; i < THREADS; i++) {
                int id = i;
                tally[i] = new Tally();
                thread[i] = new Thread(() -> {
                    try {
                        chunks(generator, id, tally[id]);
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
                sum.fills += tally[i].fills;
                sum.wrong += tally[i].wrong;
                sum.byHost += tally[i].byHost;
                sum.lateFills += tally[i].lateFills;
                sum.lateByHost += tally[i].lateByHost;
                sum.unpredictable += tally[i].unpredictable;
                sum.unpredictableByHost += tally[i].unpredictableByHost;
                sum.column += tally[i].column;
                sum.columnLate += tally[i].columnLate;
                sum.columnByHost += tally[i].columnByHost;
            }
            double seconds = (System.nanoTime() - t0) / 1e9;
            long[] after = Offload.counts();
            long lattice = after[0] - before[0];
            long demand = after[1] - before[1] + after[2] - before[2];
            long host = after[3] - before[3] + after[4] - before[4];
            long compared = after[5] - before[5];
            long different = after[6] - before[6];
            long errors = after[7] - before[7];
            boolean ok = died[0] == null && sum.wrong == 0 && errors == 0 && different == 0;
            if (run == 0) {
                // nothing may run on the host; what no lattice covers goes to the card on demand
                ok &= sum.byHost == 0 && host == 0 && demand >= sum.unpredictable && lattice + demand == sum.fills
                    && lattice >= sum.lateFills + sum.columnLate;
                if (Boolean.getBoolean("gate.late")) {
                    // the worker was away when this run began: the host must have waited for it and taken nothing over
                    long retries = io.github.lasimeri.phioffload.card.CardLink.retries();
                    System.out.printf("late card: the link repeated its request %d times over %.2f s before the worker came back%n", retries, seconds);
                    ok &= retries > 0 && seconds >= 3.0;
                }
            } else if (run == 1) {
                // from each thread's third chunk on, every predictable fill comes from a lattice; the unpredictable ones run on the host
                ok &= sum.lateByHost == 0 && sum.unpredictableByHost == sum.unpredictable && sum.columnByHost == sum.column && demand == 0
                    && lattice + host == sum.fills;
            } else {
                ok &= sum.lateByHost == 0 && demand == 0 && compared > 0;
            }
            System.out.printf("%-26s %d threads x %d chunks in %.2f s: fills %d, floats differing from the game %d; from a lattice %d, on demand %d, by the host %d;"
                + " predictable fills after warm-up %d (by the host %d), unpredictable %d (by the host %d), in column queries %d (by the host %d); check compared %d, different %d; errors %d%s: %s%n",
                label[run], THREADS, CHUNKS, seconds, sum.fills, sum.wrong, lattice, demand, host, sum.lateFills, sum.lateByHost, sum.unpredictable,
                sum.unpredictableByHost, sum.column, sum.columnByHost, compared, different, errors, died[0] == null ? "" : "; a thread died: " + died[0], ok ? "ok" : "NOT OK");
            pass &= ok;
        }
        for (String line : Offload.report()) {
            System.out.println(line);
        }
        System.out.println(pass ? "PASS" : "FAIL");
        System.exit(pass ? 0 : 1);
    }
}
