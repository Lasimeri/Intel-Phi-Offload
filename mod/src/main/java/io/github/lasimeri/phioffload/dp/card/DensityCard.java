package io.github.lasimeri.phioffload.dp.card;

import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.Pool;
import io.github.lasimeri.phioffload.offload.Offload;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.LongAdder;
import net.minecraft.world.level.StructureManager;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.levelgen.Beardifier;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.blending.Blender;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;

/**
 * The density volume of a chunk from the card (mod 0.6.0, batching and cutting 0.6.1). doFill makes one call, finalDensity over the chunk's block volume;
 * here that volume is asked for ahead of need (at the end of the biome stage and when the terrain task is queued) and served
 * when doFill asks, instead of the game's own sampler running on the host.
 *
 * Recognition at the call (docs/fronts/modglue.md): the call is the one doFill makes (the mixin redirects exactly it), so the
 * sampler is the generator's finalDensity and the volume is NoiseChunk.volume(); the ask must name the same sampler (identity)
 * and an equal volume. A folded program is valid only for a chunk with no structure beard (the SamplerContext's Beardifier key
 * holds Beardifier.EMPTY) and no blending (the Blender key is absent); any other chunk is computed by the game, and counted.
 *
 * Modes as the Perlin offload: OFF, CHECK (the card computes, the game's result is used, every float is compared), ON (the
 * card's floats are used; fallback=host: not ready means the game computes; fallback=off: the host waits for the card).
 */
public final class DensityCard {
    private record Slot(Object generator, int originX, int originZ) {}

    /** What the card was asked for one chunk. */
    private static final class Ask {
        final CardLink.Ticket ticket;
        final DpRunner.Job job;
        final WeakReference<DensitySampler> sampler;

        Ask(CardLink.Ticket ticket, DpRunner.Job job, DensitySampler sampler) {
            this.ticket = ticket;
            this.job = job;
            this.sampler = new WeakReference<>(sampler);
        }
    }

    /** The host must not compute a volume the card was to give (fallback=off) and the card failed. */
    public static final class Refused extends IllegalStateException {
        private static final long serialVersionUID = 1L;

        Refused(String m) {
            super(m);
        }
    }

    private static final int AHEAD_CHUNKS = Integer.getInteger("phioffload.dpAhead", 128);
    private static final int AHEAD_QUEUE = 256;
    private static final LinkedHashMap<Slot, Ask> AHEAD = new LinkedHashMap<>();
    /** What the beard prediction said for a chunk that was asked about, until doFill's serving point sees the real context; guarded by AHEAD. */
    private static final int PREDICTED_CAP = 4096;
    private static final LinkedHashMap<Slot, Boolean> PREDICTED = new LinkedHashMap<>();

    private static final LongAdder ASKED_AHEAD = new LongAdder();
    /** Beard predicted for a chunk, no beard predicted; then the outcome at the serving point: [predicted][real], and the chunks nobody predicted. */
    private static final LongAdder PRED_BEARD = new LongAdder();
    private static final LongAdder PRED_CLEAR = new LongAdder();
    private static final LongAdder[][] OUTCOME = {{new LongAdder(), new LongAdder()}, {new LongAdder(), new LongAdder()}};
    private static final LongAdder NOT_PREDICTED = new LongAdder();
    private static final LongAdder ASKED_DEMAND = new LongAdder();
    private static final LongAdder SERVED = new LongAdder();
    private static final LongAdder SERVED_READY = new LongAdder();
    private static final LongAdder BY_GAME = new LongAdder();
    private static final LongAdder DROPPED = new LongAdder();
    private static final LongAdder UNUSED = new LongAdder();
    private static final LongAdder COMPARED = new LongAdder();
    private static final LongAdder DIFFERENT = new LongAdder();
    private static final LongAdder NAN_ONLY = new LongAdder();
    private static final LongAdder ERRORS = new LongAdder();
    private static final LongAdder FAULTS = new LongAdder();
    private static final LongAdder WAIT_NS = new LongAdder();
    private static final LongAdder WAITS = new LongAdder();
    private static final LongAdder SERVE_NS = new LongAdder();
    private static final LongAdder SERVES = new LongAdder();
    private static final Map<String, LongAdder> WHY = new ConcurrentHashMap<>();
    private static volatile String state = "density: idle";

    private DensityCard() {}

    private static void why(String reason) {
        BY_GAME.increment();
        WHY.computeIfAbsent(reason, k -> new LongAdder()).increment();
    }

    /**
     * The mixins' entry at the end of the biome stage (structureManager null: only the chunk's references are at hand) and where the
     * terrain task is queued (with the structure manager). Decides whether the chunk will have a structure beard (BeardPredict); a chunk
     * not predicted to have one is asked from the card. True when the chunk's density is asked from the card (now or before), so the
     * terrain stage asks only the lattices that remain; false for every other chunk: the 0.5.2 path, the full terrain lattices.
     */
    public static boolean aheadFor(Object generator, RandomState randomState, ChunkAccess chunk, StructureManager structureManager) {
        if (!(generator instanceof NoiseBasedChunkGenerator g) || Offload.mode() == Offload.Mode.OFF) {
            return false;
        }
        int originX = chunk.getPos().getMinBlockX();
        int originZ = chunk.getPos().getMinBlockZ();
        boolean beard;
        if (structureManager == null) {
            if (BeardPredict.adaptingReferences(chunk)) {
                return false; // undecided until the terrain task is queued, where the pieces can be read; the 0.5.2 asks stand meanwhile
            }
            beard = false; // exact: no reference to a structure that adapts the terrain, so forStructuresInChunk returns EMPTY
        } else {
            beard = BeardPredict.beard(structureManager, chunk.getPos());
        }
        return ahead(generator, randomState, g.generatorSettings().value(), originX, originZ, beard);
    }

    /**
     * Asks the card now for the density volume of the chunk at this corner, unless the chunk is predicted to have a beard (the prediction
     * is kept to be compared with the real context when doFill asks); the caller does not wait. True when the card has the ask.
     */
    public static boolean ahead(Object generator, RandomState randomState, NoiseGeneratorSettings settings, int originX, int originZ, boolean predictedBeard) {
        try {
            return ahead0(generator, randomState, settings, originX, originZ, predictedBeard);
        } catch (RuntimeException e) {
            FAULTS.increment();
            state = "density: internal fault in the asking: " + e;
            return false;
        }
    }

    private static boolean ahead0(Object generator, RandomState randomState, NoiseGeneratorSettings settings, int originX, int originZ, boolean predictedBeard) {
        if (Offload.mode() == Offload.Mode.OFF) {
            return false;
        }
        Slot slot = new Slot(generator, originX, originZ);
        synchronized (AHEAD) {
            if (AHEAD.containsKey(slot)) {
                return true;
            }
            if (PREDICTED.put(slot, predictedBeard) == null) {
                (predictedBeard ? PRED_BEARD : PRED_CLEAR).increment();
            }
            while (PREDICTED.size() > PREDICTED_CAP) {
                Iterator<Slot> it = PREDICTED.keySet().iterator();
                it.next();
                it.remove();
            }
        }
        if (predictedBeard || CardLink.waiting() > AHEAD_QUEUE) {
            return false;
        }
        DensitySampler sampler = randomState.getSampler(settings.noiseRouter().finalDensity());
        Program p = Program.of(sampler);
        if (!p.offloadable()) {
            return false; // counted when doFill asks: the game computes, and the reason is recorded there
        }
        DensityVolume volume = chunkVolume(settings, originX, originZ);
        Ask a = submit(p, volume, sampler, false);
        synchronized (AHEAD) {
            if (AHEAD.putIfAbsent(slot, a) != null) {
                drop(a);
                return true;
            }
            Iterator<Map.Entry<Slot, Ask>> it = AHEAD.entrySet().iterator();
            while (AHEAD.size() > AHEAD_CHUNKS && it.hasNext()) {
                Ask old = it.next().getValue();
                if (old == a) {
                    break;
                }
                it.remove();
                drop(old);
            }
        }
        ASKED_AHEAD.increment();
        return true;
    }

    /** True when the card has been asked for this chunk's density and the ask is still held (the terrain stage's kind follows it). */
    public static boolean hasAsk(Object generator, int originX, int originZ) {
        synchronized (AHEAD) {
            return AHEAD.containsKey(new Slot(generator, originX, originZ));
        }
    }

    private static DensityVolume chunkVolume(NoiseGeneratorSettings settings, int originX, int originZ) {
        return new DensityVolume(16, settings.noiseSettings().height(), 16, originX, settings.noiseSettings().minY(), originZ);
    }

    private static Ask submit(Program p, DensityVolume volume, DensitySampler sampler, boolean urgent) {
        DpRunner.Job job = new DpRunner.Job(p, volume, Pool.floats(volume.size()));
        CardLink.Ticket t = CardLink.submit(DpRunner.INSTANCE, job, urgent);
        return new Ask(t, job, sampler);
    }

    /** An ask nobody will use: out of the queue when the card has not begun it; its floats are recycled only when it is finished. */
    private static void drop(Ask a) {
        DROPPED.increment();
        if (CardLink.cancel(a.ticket) || a.ticket.finished()) {
            Pool.give(a.job.out);
        }
    }

    /**
     * doFill's call of finalDensity over the chunk volume: the buffer to read the density from. The card's floats in ON, the
     * game's own result otherwise; the game's code runs here, through bound.sampleVolume, whenever the card does not give it.
     */
    public static ScopedDensityBuffer serve(Object generator, DensitySampler.Bound bound, DensityVolume volume) {
        ScopedDensityBuffer r = null;
        if (Offload.mode() != Offload.Mode.OFF) {
            long t0 = System.nanoTime();
            try {
                r = serve0(generator, bound, volume);
            } catch (Refused e) {
                throw e;
            } catch (RuntimeException e) {
                FAULTS.increment();
                state = "density: internal fault in serving: " + e;
                why("internal fault");
                r = null;
            }
            SERVE_NS.add(System.nanoTime() - t0);
            SERVES.increment();
        }
        if (r == null && Offload.mode() != Offload.Mode.OFF) {
            Offload.densityByGame(); // the terrain stage's lattices must cover what the game's own density needs (fallback=off)
        }
        return r != null ? r : bound.sampleVolume(volume);
    }

    /** The buffer to use, or null when the game must compute (counted with its reason). */
    private static ScopedDensityBuffer serve0(Object generator, DensitySampler.Bound bound, DensityVolume volume) {
        Offload.Mode mode = Offload.mode();
        Ask a;
        Boolean predicted;
        synchronized (AHEAD) {
            Slot slot = new Slot(generator, volume.minBlockX(), volume.minBlockZ());
            a = AHEAD.remove(slot);
            predicted = PREDICTED.remove(slot);
        }
        SamplerContext ctx = bound.context();
        boolean realBeard = ctx.getField(Beardifier.CONTEXT_KEY) != Beardifier.EMPTY;
        if (predicted == null) {
            NOT_PREDICTED.increment();
        } else {
            OUTCOME[predicted ? 1 : 0][realBeard ? 1 : 0].increment();
        }
        String reason = null;
        if (realBeard) {
            reason = "structure beard";
        } else if (ctx.getField(Blender.CONTEXT_KEY) != null) {
            reason = "blending";
        } else if (volume.sizeX() != 16 || volume.sizeZ() != 16 || volume.stepBlockX() != 1 || volume.stepBlockY() != 1 || volume.stepBlockZ() != 1) {
            reason = "not a chunk volume";
        }
        Program p = reason == null ? Program.of(bound.sampler()) : null;
        if (reason == null && !p.offloadable()) {
            reason = "not offloadable: " + p.reason;
        }
        if (reason == null && a != null && (a.sampler.get() != bound.sampler() || !a.job.volume.equals(volume))) {
            reason = "the ask named another sampler or volume";
        }
        if (reason != null) {
            if (a != null) {
                UNUSED.increment();
                drop(a);
            }
            why(reason);
            return null;
        }
        boolean fallback = Offload.hostFallback();
        boolean demanded = false;
        if (a == null) {
            if (mode == Offload.Mode.ON && fallback) {
                why("not ready: never asked ahead");
                return null;
            }
            a = submit(p, volume, bound.sampler(), true);
            demanded = true;
            ASKED_DEMAND.increment();
        } else if (!a.ticket.finished()) {
            if (mode == Offload.Mode.ON && fallback) {
                why("not ready: the card had not answered");
                drop(a);
                return null;
            }
            CardLink.hurry(a.ticket);
        }
        boolean ready = a.ticket.finished();
        long w0 = System.nanoTime();
        boolean ok = a.ticket.await();
        WAIT_NS.add(System.nanoTime() - w0);
        WAITS.increment();
        DpRunner.Job job = a.job;
        if (!ok) {
            if (CardLink.stopping()) {
                why("the server is stopping");
                return null;
            }
            ERRORS.increment();
            state = "density: the card failed: " + a.ticket.error();
            if (mode == Offload.Mode.ON && !fallback) {
                throw new Refused("phioffload: the card did not compute a chunk's density (" + a.ticket.error()
                    + ") and fallback=off forbids the game's own code; fallback=host in config/phioffload.properties allows it");
            }
            why("the card failed");
            return null;
        }
        if (job.status != 0) {
            ERRORS.increment();
            state = "density: the card gave status " + job.status + " for a job";
            why("the card's status " + job.status);
            Pool.give(job.out);
            return null;
        }
        int n = volume.size();
        if (mode == Offload.Mode.CHECK) {
            ScopedDensityBuffer own = bound.sampleVolume(volume);
            long bad = 0;
            long nan = 0;
            for (int i = 0; i < n; i++) {
                int mine = Float.floatToRawIntBits(own.get(i));
                int theirs = Float.floatToRawIntBits(job.out[i]);
                if (mine != theirs) {
                    if (Float.isNaN(own.get(i)) && Float.isNaN(job.out[i])) {
                        nan++;
                    } else {
                        bad++;
                    }
                }
            }
            COMPARED.add(n);
            DIFFERENT.add(bad);
            NAN_ONLY.add(nan);
            Pool.give(job.out);
            return own;
        }
        ScopedDensityBuffer buffer = ctx.acquireBuffer(volume);
        float[] f = job.out;
        for (int i = 0; i < n; i++) {
            buffer.set(i, f[i]);
        }
        Pool.give(f);
        SERVED.increment();
        Offload.densityFromCard();
        if (ready && !demanded) {
            SERVED_READY.increment();
        }
        return buffer;
    }

    /** Counters for a gate: asked ahead, asked on demand, served from the card, computed by the game, floats compared, floats different, errors, faults. */
    public static long[] counts() {
        return new long[] {ASKED_AHEAD.sum(), ASKED_DEMAND.sum(), SERVED.sum(), BY_GAME.sum(), COMPARED.sum(), DIFFERENT.sum(), ERRORS.sum(), FAULTS.sum(),
            NAN_ONLY.sum(), DpRunner.REQUESTS.sum(), DpRunner.JOBS.sum(), DpRunner.CHUNKS.sum()};
    }

    /**
     * Counters of the beard prediction for a gate: beard predicted, no beard predicted, then the outcomes at the serving point
     * (predicted beard and none real, predicted beard and beard real, predicted none and none real, predicted none and beard real), chunks nobody predicted.
     */
    public static long[] predictionCounts() {
        return new long[] {PRED_BEARD.sum(), PRED_CLEAR.sum(), OUTCOME[1][0].sum(), OUTCOME[1][1].sum(), OUTCOME[0][0].sum(), OUTCOME[0][1].sum(), NOT_PREDICTED.sum()};
    }

    /** Density requests by cut (16 pieces, 4 pieces, whole): requests, chunks, pieces each; then chunks cut less finely than asked; and the chunks of all requests. */
    public static long[] pieceCounts() {
        long[] m = DpRunner.modeCounts();
        long[] r = new long[m.length + 1];
        System.arraycopy(m, 0, r, 0, m.length);
        r[m.length] = DpRunner.CHUNKS.sum();
        return r;
    }

    /** The count of chunks the game computed for one reason (a prefix of the reason's text), for a gate. */
    public static long byGame(String reasonPrefix) {
        long sum = 0;
        for (Map.Entry<String, LongAdder> e : WHY.entrySet()) {
            if (e.getKey().startsWith(reasonPrefix)) {
                sum += e.getValue().sum();
            }
        }
        return sum;
    }

    /** True when the density library loads; the build's audit calls it. */
    public static String selfTest() {
        DpLib lib = DpLib.get();
        return lib == null ? null : "libdp.so loaded; struct sizes " + lib.layout[DpLib.L_VOL] + "/" + lib.layout[DpLib.L_HEAD] + "/" + lib.layout[DpLib.L_JOB];
    }

    public static String why() {
        return DpLib.why();
    }

    public static List<String> report() {
        List<String> out = new ArrayList<>();
        int held;
        synchronized (AHEAD) {
            held = AHEAD.size();
        }
        long waits = Math.max(1, WAITS.sum());
        long served = SERVED.sum();
        out.add(state);
        out.add(String.format("density chunks: asked ahead %d, asked on demand %d, served from the card %d (%d of them already answered), computed by the game %d; "
            + "asks dropped %d, asks unused (beard, blending, other) %d; held now %d; errors %d, internal faults %d",
            ASKED_AHEAD.sum(), ASKED_DEMAND.sum(), served, SERVED_READY.sum(), BY_GAME.sum(), DROPPED.sum(), UNUSED.sum(), held, ERRORS.sum(), FAULTS.sum()));
        out.add(String.format("density beard prediction: beard predicted %d, no beard predicted %d; at the serving point: predicted beard and none real %d (wrong), beard and beard %d, "
            + "none and none %d, predicted none and a beard real %d (wrong); not predicted %d", PRED_BEARD.sum(), PRED_CLEAR.sum(), OUTCOME[1][0].sum(), OUTCOME[1][1].sum(),
            OUTCOME[0][0].sum(), OUTCOME[0][1].sum(), NOT_PREDICTED.sum()));
        out.add(String.format("density check: %d card floats compared with the game's own, %d different, %d NaN with another payload", COMPARED.sum(),
            DIFFERENT.sum(), NAN_ONLY.sum()));
        out.add(String.format("density the host waited %.3f ms a chunk for the card; the serving point took %.3f ms a chunk in all (waiting included)",
            WAIT_NS.sum() / 1e6 / waits, SERVE_NS.sum() / 1e6 / Math.max(1, SERVES.sum())));
        List<Map.Entry<String, LongAdder>> reasons = new ArrayList<>(WHY.entrySet());
        reasons.sort((x, y) -> Long.compare(y.getValue().sum(), x.getValue().sum()));
        for (int i = 0; i < reasons.size() && i < 12; i++) {
            out.add(String.format("  density computed by the game %8d  %s", reasons.get(i).getValue().sum(), reasons.get(i).getKey()));
        }
        out.addAll(DpRunner.report());
        return out;
    }
}
