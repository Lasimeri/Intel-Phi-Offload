package io.github.lasimeri.phioffload.offload;

import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.FillBlock;
import io.github.lasimeri.phioffload.card.Pool;
import io.github.lasimeri.phioffload.dp.card.DensityCard;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.WeakHashMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.LongAdder;
import java.util.function.DoubleUnaryOperator;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.synth.Noise;

/**
 * The offload: the volume fills of PerlinNoise and SmearedPerlinNoise on the card's pool, asked for
 * ahead of the host thread that will need them. (fudge is NaN for the first noise and its
 * fudgeYScale for the second; the card runs the same kernel for both.)
 *
 * A stage of generation that runs for one chunk on one thread (biomes; terrain: noise chunk, fill,
 * surface, carvers) is a context. What a context's fills have in common is learned per generator
 * and stage as families: a noise, its steps, scales and amplitude, and where its sample lattice
 * sits relative to the chunk. For every family the bounding lattice of all fills seen is kept, and
 * that lattice is what the card is asked for. A fill is then served from the card's floats when it
 * lies inside its family's lattice, whatever its own bounds: a point's noise value does not depend
 * on the fill it is part of, so a sub-range whose height the terrain decides is served from the
 * full range computed before the terrain was known.
 *
 * The asking is out of step with the host: when a chunk's biomes end and when its terrain task is
 * queued, the terrain's lattices are sent to the card link and the thread goes on; the card works
 * through its queue in batches, and the terrain thread finds the floats there when it starts, or
 * waits for the batch they are in.
 *
 * Modes: OFF; CHECK (the card computes, the game's own result goes into the world, every card
 * float is compared with it); ON (the card's floats go into the world). In ON, a fill no lattice
 * covers is either run by the game's own code (fallback to the host) or, with the fallback off,
 * sent to the card on its own and waited for; then no noise volume fill runs on the host at all,
 * and a card that is late or unreachable is WAITED for, as long as it takes: generation stands
 * still and goes on when the card answers. Only a server that is closing stops waiting, and lets
 * the game's code finish the chunks in flight so the world can be saved.
 */
public final class Offload {
    public enum Mode { OFF, CHECK, ON }

    public static final int BIOMES = 0;
    public static final int TERRAIN = 1;
    /** A single column of terrain asked for by itself (a height query of structure placement). Only with the fallback off: the host does one faster. */
    public static final int COLUMN = 2;
    /**
     * The terrain stage of a chunk whose final density the card computes (mod 0.6.1): its own recipe, learned only from stages whose
     * density came from the card, so that it asks ahead exactly the lattices such a stage still uses (the aquifer's samplers, whatever
     * lies outside the final density) and not the 127 or so lattices of the density itself. A name for the asking and the learning:
     * the stage of the game is still {@link #TERRAIN} (begin and end are called with it); the kind is chosen at begin.
     */
    public static final int TERRAIN_DP = 3;
    private static final String[] STAGE = {"biomes", "terrain", "column", "terrain with the density on the card"};
    /** Recipes of a generator: biomes, terrain, terrain with the density on the card, and one for each place a column can have within its 4 x 4 cell. */
    private static final int COLUMN_BASE = 4;
    private static final int RECIPES_EACH = COLUMN_BASE + 16;

    /**
     * What fills that the card can compute as one lattice have in common. Phases place the lattice relative to the chunk.
     * frame says which way the fill lies: 0, its x along the chunk's x, its y vertical, its z along the chunk's z; 1, the
     * way the game's second shift noise samples, at (z, x, 0): the fill's x runs along the chunk's z, its y along the
     * chunk's x, and its z does not move with the chunk.
     */
    private record Family(Object noise, int frame, int stepX, int stepY, int stepZ, int phaseX, int phaseY, int phaseZ, double scaleXz, double scaleY,
        float amplitude, double fudge) {}

    /** A lattice to ask for: the family, the noise's private state, the bounds in lattice steps (upper bounds excluded). */
    private record Plan(Family family, byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap,
        int x0, int x1, int y0, int y1, int z0, int z1) {
        int floats() {
            return (x1 - x0) * (z1 - z0) * FillBlock.paddedY(y1 - y0);
        }
    }

    private record Snapshot(Plan[] plans, Map<Family, Integer> index) {
        static final Snapshot EMPTY = new Snapshot(new Plan[0], Map.of());
    }

    /** A family's bounds as they are learned; guarded by its recipe. */
    private static final class Box {
        final byte[] perms;
        final double offsetX;
        final double offsetY;
        final double offsetZ;
        final DoubleUnaryOperator wrap;
        int x0;
        int x1;
        int y0;
        int y1;
        int z0;
        int z1;
        long lastUsed;

        Box(Box seen) {
            perms = seen.perms;
            offsetX = seen.offsetX;
            offsetY = seen.offsetY;
            offsetZ = seen.offsetZ;
            wrap = seen.wrap;
            x0 = seen.x0;
            x1 = seen.x1;
            y0 = seen.y0;
            y1 = seen.y1;
            z0 = seen.z0;
            z1 = seen.z1;
        }

        Box(byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap, int x0, int x1, int y0, int y1, int z0, int z1) {
            this.perms = perms;
            this.offsetX = offsetX;
            this.offsetY = offsetY;
            this.offsetZ = offsetZ;
            this.wrap = wrap;
            this.x0 = x0;
            this.x1 = x1;
            this.y0 = y0;
            this.y1 = y1;
            this.z0 = z0;
            this.z1 = z1;
        }

        boolean holds(Box o) {
            return o.x0 >= x0 && o.x1 <= x1 && o.y0 >= y0 && o.y1 <= y1 && o.z0 >= z0 && o.z1 <= z1;
        }

        static long floats(int x0, int x1, int y0, int y1, int z0, int z1) {
            return (long) (x1 - x0) * (z1 - z0) * FillBlock.paddedY(y1 - y0);
        }
    }

    /** The families of one generator's stage. */
    private static final class Recipe {
        private final HashMap<Family, Box> boxes = new HashMap<>();
        private long clock;
        private boolean dirty;
        private Snapshot snap = Snapshot.EMPTY;

        synchronized void learn(Map<Family, Box> seen) {
            clock++;
            for (Map.Entry<Family, Box> e : seen.entrySet()) {
                Box o = e.getValue();
                Box b = boxes.get(e.getKey());
                if (b == null) {
                    if (boxes.size() >= MAX_FAMILIES || Box.floats(o.x0, o.x1, o.y0, o.y1, o.z0, o.z1) > MAX_BOX_FLOATS) {
                        continue;
                    }
                    b = new Box(o);
                    boxes.put(e.getKey(), b);
                    dirty = true;
                } else if (!b.holds(o)) {
                    int x0 = Math.min(b.x0, o.x0);
                    int x1 = Math.max(b.x1, o.x1);
                    int y0 = Math.min(b.y0, o.y0);
                    int y1 = Math.max(b.y1, o.y1);
                    int z0 = Math.min(b.z0, o.z0);
                    int z1 = Math.max(b.z1, o.z1);
                    if (Box.floats(x0, x1, y0, y1, z0, z1) <= MAX_BOX_FLOATS) {
                        b.x0 = x0;
                        b.x1 = x1;
                        b.y0 = y0;
                        b.y1 = y1;
                        b.z0 = z0;
                        b.z1 = z1;
                        dirty = true;
                    }
                }
                b.lastUsed = clock;
            }
            if ((clock & 63) == 0 && boxes.values().removeIf(b -> b.lastUsed + STALE_AFTER < clock)) {
                dirty = true;
            }
        }

        synchronized Snapshot snapshot() {
            if (dirty) {
                List<Map.Entry<Family, Box>> all = new ArrayList<>(boxes.entrySet());
                all.sort((a, b) -> Long.compare(b.getValue().lastUsed, a.getValue().lastUsed));
                List<Plan> plans = new ArrayList<>(all.size());
                Map<Family, Integer> index = new HashMap<>(2 * all.size());
                long floats = 0;
                for (Map.Entry<Family, Box> e : all) {
                    Box b = e.getValue();
                    long f = Box.floats(b.x0, b.x1, b.y0, b.y1, b.z0, b.z1);
                    if (floats + f > MAX_OUT_FLOATS) {
                        continue;
                    }
                    floats += f;
                    index.put(e.getKey(), plans.size());
                    plans.add(new Plan(e.getKey(), b.perms, b.offsetX, b.offsetY, b.offsetZ, b.wrap, b.x0, b.x1, b.y0, b.y1, b.z0, b.z1));
                }
                snap = new Snapshot(plans.toArray(new Plan[0]), index);
                dirty = false;
            }
            return snap;
        }

        synchronized int families() {
            return boxes.size();
        }

        /** True once a stage has been learned from, even one that used no lattice at all. */
        synchronized boolean learned() {
            return clock > 0;
        }
    }

    /** What the card was asked for one context: the ticket, the lattices, each lattice's first float (or -1). */
    private record Ask(CardLink.Ticket ticket, Snapshot snap, int[] base) {}

    private record Slot(Object generator, int stage, int originX, int originZ) {}

    private static final class Ctx {
        final Object generator;
        /** The stage as the game calls it (BIOMES, TERRAIN, COLUMN), and its kind (TERRAIN_DP for a terrain stage with the density on the card). */
        final int stage;
        final int kind;
        final int recipe;
        final int originX;
        final int originZ;
        final Ctx outer;
        final HashMap<Family, Box> seen = new HashMap<>();
        Ask ask;
        boolean bypass;
        /** The density of this terrain stage came from the card (serve), and: the stage asked the full terrain lattices after all. */
        boolean densityCard;
        boolean fullAsked;

        Ctx(Object generator, int stage, int kind, int recipe, int originX, int originZ, Ctx outer) {
            this.generator = generator;
            this.stage = stage;
            this.kind = kind;
            this.recipe = recipe;
            this.originX = originX;
            this.originZ = originZ;
            this.outer = outer;
        }
    }

    private static final int MAX_FAMILIES = 2048;
    private static final long MAX_BOX_FLOATS = 1 << 18;
    private static final long MAX_OUT_FLOATS = 3 << 20;
    private static final long STALE_AFTER = 256;
    /** A fill is learned when it lies within these blocks of its chunk's corner; one farther away is not about this chunk. */
    private static final int NEAR_LOW = -64;
    private static final int NEAR_HIGH = 80;
    private static final long AHEAD_CAP = Long.getLong("phioffload.aheadFloats", 24L << 20);
    private static final int AHEAD_QUEUE = 256;
    private static final int MAX_ERRORS = 3;

    private static final ThreadLocal<Ctx> CTX = new ThreadLocal<>();
    private static final Map<Object, Recipe[]> RECIPES = Collections.synchronizedMap(new WeakHashMap<>());
    private static final LinkedHashMap<Slot, Ask> AHEAD = new LinkedHashMap<>();
    private static long aheadFloats;

    private static volatile Mode mode = Mode.OFF;
    private static volatile boolean hostFallback = true;
    private static volatile String state = "offload: off";

    private static final LongAdder[] CONTEXTS = {new LongAdder(), new LongAdder(), new LongAdder(), new LongAdder()};
    private static final LongAdder FULL_AFTER_ALL = new LongAdder();
    private static final LongAdder GUARDED = new LongAdder();
    private static final LongAdder ASKS = new LongAdder();
    private static final LongAdder ASKED = new LongAdder();
    private static final LongAdder AHEAD_ASKED = new LongAdder();
    private static final LongAdder AHEAD_USED = new LongAdder();
    private static final LongAdder AHEAD_READY = new LongAdder();
    private static final LongAdder AHEAD_DROPPED = new LongAdder();
    private static final LongAdder SERVED = new LongAdder();
    private static final LongAdder POINTS = new LongAdder();
    private static final LongAdder DEMAND_INSIDE = new LongAdder();
    private static final LongAdder DEMAND_OUTSIDE = new LongAdder();
    private static final LongAdder DEMAND_NS = new LongAdder();
    private static final LongAdder HOST_INSIDE = new LongAdder();
    private static final LongAdder HOST_OUTSIDE = new LongAdder();
    private static final LongAdder HOST_AT_STOP = new LongAdder();
    private static final int MISS_KINDS = 512;
    private static final Map<String, LongAdder> MISSES = new ConcurrentHashMap<>();
    private static final LongAdder MISSES_UNLISTED = new LongAdder();
    private static final LongAdder BUILD_NS = new LongAdder();
    private static final LongAdder BEGIN_WAIT_NS = new LongAdder();
    private static final LongAdder BEGIN_WAITS = new LongAdder();
    private static final LongAdder COMPARED = new LongAdder();
    private static final LongAdder MISMATCHED = new LongAdder();
    private static final LongAdder ERRORS = new LongAdder();

    private Offload() {}

    public static void configure(Mode wanted, boolean fallbackToHost) {
        hostFallback = fallbackToHost;
        mode = wanted;
        CardLink.patient(wanted == Mode.ON && !fallbackToHost);
        state = "offload: " + wanted.name().toLowerCase() + (wanted == Mode.ON ? (fallbackToHost ? ", fallback to the host's code allowed" : ", the host waits for the card, no fallback to its own code") : "");
    }

    public static Mode mode() {
        return mode;
    }

    public static boolean hostFallback() {
        return hostFallback;
    }

    private static Recipe recipe(Object generator, int which) {
        return RECIPES.computeIfAbsent(generator, g -> {
            Recipe[] all = new Recipe[RECIPES_EACH];
            for (int i = 0; i < all.length; i++) {
                all[i] = new Recipe();
            }
            return all;
        })[which];
    }

    /** The recipe a stage at this place learns from and asks with. */
    private static int recipeOf(int stage, int originX, int originZ) {
        return stage == COLUMN ? COLUMN_BASE + (originX & 3) * 4 + (originZ & 3) : stage;
    }

    /** A fault in the asking and learning must never reach the game: the stage then runs without the card's floats. */
    private static void guarded(RuntimeException e) {
        GUARDED.increment();
        fail("internal: " + e);
    }

    /** A stage starts for one chunk on this thread: the card's floats for it are taken, or asked for now and waited for. */
    public static void begin(int stage, Object generator, int originX, int originZ) {
        try {
            begin0(stage, generator, originX, originZ);
        } catch (RuntimeException e) {
            guarded(e);
        }
    }

    private static void begin0(int stage, Object generator, int originX, int originZ) {
        if (mode == Mode.OFF || (stage == COLUMN && (mode != Mode.ON || hostFallback))) {
            return;
        }
        Ctx outer = CTX.get();
        if (outer != null && outer.stage == stage) {
            outer = outer.outer; // the same stage never nests: that context ended in an exception
        }
        // A terrain stage is of the kind the asking chose: the lattices asked ahead for a chunk whose density the card computes (its own
        // recipe), or the full terrain lattices (the density is the game's, or the card's answer was not asked for). With nothing asked
        // ahead, the kind follows the density ask: asked from the card and the kind's recipe learned, the short one.
        int kind = stage;
        Ask a = null;
        synchronized (AHEAD) {
            if (stage == TERRAIN) {
                a = AHEAD.remove(new Slot(generator, TERRAIN_DP, originX, originZ));
                if (a != null) {
                    kind = TERRAIN_DP;
                }
            }
            if (a == null) {
                a = AHEAD.remove(new Slot(generator, stage, originX, originZ));
            }
            if (a != null) {
                aheadFloats -= a.ticket.out.length;
            }
        }
        if (a == null && stage == TERRAIN && DensityCard.hasAsk(generator, originX, originZ) && recipe(generator, TERRAIN_DP).learned()) {
            kind = TERRAIN_DP;
        }
        int which = recipeOf(kind, originX, originZ);
        Ctx c = new Ctx(generator, stage, kind, which, originX, originZ, outer);
        CTX.set(c);
        CONTEXTS[kind].increment();
        if (a != null) {
            AHEAD_USED.increment();
            if (a.ticket.finished()) {
                AHEAD_READY.increment();
            } else {
                CardLink.hurry(a.ticket);
            }
        } else {
            a = ask(generator, which, originX, originZ, true);
            if (a == null) {
                return;
            }
        }
        long t0 = System.nanoTime();
        boolean ok = a.ticket.await();
        BEGIN_WAIT_NS.add(System.nanoTime() - t0);
        BEGIN_WAITS.increment();
        if (!ok) {
            fail(a.ticket.error());
            return;
        }
        c.ask = a;
    }

    /** The stage is over: what it asked for is merged into the lattices of its generator and stage. */
    public static void end(int stage) {
        try {
            end0(stage);
        } catch (RuntimeException e) {
            guarded(e);
        }
    }

    private static void end0(int stage) {
        Ctx c = CTX.get();
        if (c == null || c.stage != stage) {
            return; // the stage began while the offload was off, or is one the mode leaves to the host
        }
        if (c.outer == null) {
            CTX.remove();
        } else {
            CTX.set(c.outer);
        }
        if (stage == TERRAIN) {
            // The terrain stage learns where the card's density is concerned: a stage whose density came from the card teaches the recipe of
            // such stages (even when it used no lattice at all: then the recipe is learned empty, and asks nothing); any other stage teaches the
            // full terrain recipe, which asks for everything the game's own density needs.
            if (c.densityCard) {
                recipe(c.generator, TERRAIN_DP).learn(c.seen);
            } else if (!c.seen.isEmpty()) {
                recipe(c.generator, TERRAIN).learn(c.seen);
            }
        } else if (!c.seen.isEmpty()) {
            recipe(c.generator, c.recipe).learn(c.seen);
        }
        if (c.ask != null) {
            Pool.give(c.ask.ticket.out);
            Pool.give(c.ask.ticket.block);
        }
    }

    /**
     * The density of the current terrain stage came from the card (DensityCard.serve, mode ON): the stage teaches the recipe of such
     * stages when it ends.
     */
    public static void densityFromCard() {
        Ctx c = CTX.get();
        if (c != null && c.stage == TERRAIN) {
            c.densityCard = true;
        }
    }

    /**
     * The game computes the density of the current terrain stage (the card's answer is not used: beard, blending, not ready, failed).
     * A stage of the kind that asked only the lattices outside the density, with the fallback off (every fill must come from the card),
     * now asks the full terrain lattices, urgently and waits for them, so that the game's density finds them; the stage then teaches the
     * full terrain recipe. With the fallback to the host the game's own fills run on the host as in 0.5.2 and nothing is asked.
     */
    public static void densityByGame() {
        try {
            densityByGame0();
        } catch (RuntimeException e) {
            guarded(e);
        }
    }

    private static void densityByGame0() {
        Ctx c = CTX.get();
        if (c == null || c.stage != TERRAIN) {
            return;
        }
        c.densityCard = false;
        if (c.kind != TERRAIN_DP || c.fullAsked || mode != Mode.ON || hostFallback) {
            return;
        }
        c.fullAsked = true;
        Ask full = ask(c.generator, TERRAIN, c.originX, c.originZ, true);
        if (full == null) {
            return;
        }
        FULL_AFTER_ALL.increment();
        long t0 = System.nanoTime();
        boolean ok = full.ticket.await();
        BEGIN_WAIT_NS.add(System.nanoTime() - t0);
        BEGIN_WAITS.increment();
        if (!ok) {
            fail(full.ticket.error());
            return;
        }
        Ask old = c.ask;
        c.ask = full;
        if (old != null) {
            Pool.give(old.ticket.out);
            Pool.give(old.ticket.block);
        }
    }

    /** Asks the card now for what a stage of this chunk will need later; the caller does not wait. */
    public static void prefetch(int stage, Object generator, int originX, int originZ) {
        try {
            prefetch0(stage, generator, originX, originZ);
        } catch (RuntimeException e) {
            guarded(e);
        }
    }

    private static void prefetch0(int stage, Object generator, int originX, int originZ) {
        if (mode == Mode.OFF || CardLink.waiting() > AHEAD_QUEUE) {
            return;
        }
        if (stage == TERRAIN_DP && !recipe(generator, TERRAIN_DP).learned()) {
            stage = TERRAIN; // not learned yet: the full terrain lattices, as 0.5.2 asks them
        }
        Slot slot = new Slot(generator, stage, originX, originZ);
        synchronized (AHEAD) {
            if (AHEAD.containsKey(slot)) {
                return;
            }
            if (stage == TERRAIN || stage == TERRAIN_DP) {
                // one terrain ask a chunk: the biome stage's ask stands when the terrain task's comes later with the other kind
                if (AHEAD.containsKey(new Slot(generator, stage == TERRAIN ? TERRAIN_DP : TERRAIN, originX, originZ))) {
                    return;
                }
            }
        }
        Ask a = ask(generator, stage, originX, originZ, false);
        if (a == null) {
            return;
        }
        synchronized (AHEAD) {
            if (AHEAD.putIfAbsent(slot, a) != null) {
                AHEAD_DROPPED.increment();
                return;
            }
            aheadFloats += a.ticket.out.length;
            Iterator<Map.Entry<Slot, Ask>> it = AHEAD.entrySet().iterator();
            while (aheadFloats > AHEAD_CAP && it.hasNext()) {
                Ask old = it.next().getValue();
                if (old == a) {
                    break;
                }
                aheadFloats -= old.ticket.out.length;
                it.remove();
                AHEAD_DROPPED.increment();
            }
        }
        AHEAD_ASKED.increment();
    }

    private static Ask ask(Object generator, int which, int originX, int originZ, boolean urgent) {
        Snapshot s = recipe(generator, which).snapshot();
        if (s.plans.length == 0) {
            return null;
        }
        long t0 = System.nanoTime();
        FillBlock b = Pool.block();
        int[] base = new int[s.plans.length];
        IdentityHashMap<Object, Integer> noises = new IdentityHashMap<>();
        int fills = 0;
        for (int i = 0; i < s.plans.length; i++) {
            Plan p = s.plans[i];
            Family f = p.family();
            base[i] = -1;
            if (b.outFloats() + (long) p.floats() > MAX_OUT_FLOATS) {
                continue;
            }
            Integer noiseOff = noises.get(f.noise());
            if (noiseOff == null) {
                noiseOff = b.noise(p.perms());
                if (noiseOff < 0) {
                    continue;
                }
                noises.put(f.noise(), noiseOff);
            }
            base[i] = b.fill(noiseOff, p.perms(), p.offsetX(), p.offsetY(), p.offsetZ(), p.x1() - p.x0(), p.y1() - p.y0(), p.z1() - p.z0(),
                (f.frame() == 0 ? originX : originZ) + p.x0() * f.stepX() + f.phaseX(),
                (f.frame() == 0 ? 0 : originX) + p.y0() * f.stepY() + f.phaseY(),
                (f.frame() == 0 ? originZ : 0) + p.z0() * f.stepZ() + f.phaseZ(),
                f.stepX(), f.stepY(), f.stepZ(), f.scaleXz(), f.scaleY(), f.amplitude(), f.fudge(), p.wrap());
            fills += base[i] < 0 ? 0 : 1;
        }
        if (fills == 0) {
            Pool.give(b);
            return null;
        }
        b.finish();
        CardLink.Ticket t = CardLink.submit(b, Pool.floats(b.outFloats()), urgent);
        ASKS.increment();
        ASKED.add(fills);
        BUILD_NS.add(System.nanoTime() - t0);
        return new Ask(t, s, base);
    }

    /**
     * A Perlin volume fill is about to run. True when the card's result has been added to the buffer and the game's
     * own code must be skipped.
     */
    public static boolean serve(Noise noise, byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap, double fudge,
        DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude) {
        Mode m = mode;
        if (m == Mode.OFF) {
            return false;
        }
        Ctx c = CTX.get();
        if (c == null) {
            if (m == Mode.ON && !hostFallback) {
                if (!demand(noise, perms, offsetX, offsetY, offsetZ, wrap, fudge, buffer, volume, scaleXz, scaleY, amplitude)) {
                    HOST_AT_STOP.increment();
                    return false;
                }
                DEMAND_OUTSIDE.increment();
                return true;
            }
            HOST_OUTSIDE.increment();
            return false;
        }
        if (c.bypass) {
            return false;
        }
        int sx = volume.sizeX();
        int sy = volume.sizeY();
        int sz = volume.sizeZ();
        int stepX = volume.stepBlockX();
        int stepY = volume.stepBlockY();
        int stepZ = volume.stepBlockZ();
        int frame = 0;
        int relX = volume.minBlockX() - c.originX;
        int relY = volume.minBlockY();
        int relZ = volume.minBlockZ() - c.originZ;
        boolean near = near(relX, sx, stepX) && near(relZ, sz, stepZ);
        if (!near) {
            int alongZ = volume.minBlockX() - c.originZ;
            int alongX = volume.minBlockY() - c.originX;
            if (near(alongZ, sx, stepX) && near(alongX, sy, stepY)) {
                frame = 1;
                relX = alongZ;
                relY = alongX;
                relZ = volume.minBlockZ();
                near = true;
            }
        }
        Family fam = new Family(noise, frame, stepX, stepY, stepZ, Math.floorMod(relX, stepX), Math.floorMod(relY, stepY), Math.floorMod(relZ, stepZ),
            scaleXz, scaleY, amplitude, fudge);
        int ix = Math.floorDiv(relX, stepX);
        int iy = Math.floorDiv(relY, stepY);
        int iz = Math.floorDiv(relZ, stepZ);
        if (near) {
            Box o = c.seen.get(fam);
            if (o == null) {
                c.seen.put(fam, new Box(perms, offsetX, offsetY, offsetZ, wrap, ix, ix + sx, iy, iy + sy, iz, iz + sz));
            } else {
                o.x0 = Math.min(o.x0, ix);
                o.x1 = Math.max(o.x1, ix + sx);
                o.y0 = Math.min(o.y0, iy);
                o.y1 = Math.max(o.y1, iy + sy);
                o.z0 = Math.min(o.z0, iz);
                o.z1 = Math.max(o.z1, iz + sz);
            }
        }
        Ask a = c.ask;
        if (a != null) {
            Integer at = a.snap.index.get(fam);
            if (at != null && a.base[at] >= 0) {
                Plan p = a.snap.plans[at];
                if (ix >= p.x0() && ix + sx <= p.x1() && iy >= p.y0() && iy + sy <= p.y1() && iz >= p.z0() && iz + sz <= p.z1()) {
                    int wide = p.x1() - p.x0();
                    int tall = FillBlock.paddedY(p.y1() - p.y0());
                    int first = a.base[at] + ((iz - p.z0()) * wide + (ix - p.x0())) * tall + (iy - p.y0());
                    SERVED.increment();
                    deliver(m, c, noise, a.ticket.out, first, wide * tall, tall, buffer, volume, sx, sy, sz, scaleXz, scaleY, amplitude);
                    return true;
                }
            }
        }
        missed(c, a, fam, near, sx, sy, sz, stepX, stepY, stepZ, scaleXz, scaleY);
        if (m == Mode.ON && !hostFallback) {
            if (!demand(noise, perms, offsetX, offsetY, offsetZ, wrap, fudge, buffer, volume, scaleXz, scaleY, amplitude)) {
                HOST_AT_STOP.increment();
                return false;
            }
            DEMAND_INSIDE.increment();
            return true;
        }
        HOST_INSIDE.increment();
        return false;
    }

    /** True when a fill that starts rel blocks from a chunk's corner lies within the stretch around the chunk that is learned. */
    private static boolean near(int rel, int size, int step) {
        return rel >= NEAR_LOW && rel + (size - 1) * step <= NEAR_HIGH;
    }

    /** Counts a fill no lattice of its stage covered, by its shape and the reason: what the profile needs to show what is still unpredicted. */
    private static void missed(Ctx c, Ask a, Family fam, boolean near, int sx, int sy, int sz, int stepX, int stepY, int stepZ, double scaleXz,
        double scaleY) {
        String why;
        if (!near) {
            why = "far from its chunk, never predicted";
        } else if (a == null) {
            why = "the stage had no floats from the card";
        } else {
            Integer at = a.snap.index.get(fam);
            why = at == null ? "its lattice was not in the ask" : a.base[at] < 0 ? "its lattice was left out, the ask was full" : "it lies outside its lattice";
        }
        String key = STAGE[c.kind] + ", " + sx + " x " + sy + " x " + sz + " step " + stepX + "," + stepY + "," + stepZ + " scale " + (float) scaleXz + " "
            + (float) scaleY + (fam.frame() == 1 ? " sampled at (z, x, 0)" : "") + ": " + why;
        LongAdder n = MISSES.get(key);
        if (n == null) {
            if (MISSES.size() >= MISS_KINDS) {
                MISSES_UNLISTED.increment();
                return;
            }
            n = MISSES.computeIfAbsent(key, k -> new LongAdder());
        }
        n.increment();
    }

    /** The card's floats of one fill into the game's buffer: r[first + z * zStride + x * xStride + y]. */
    private static void deliver(Mode m, Ctx c, Noise noise, float[] r, int first, int zStride, int xStride, DensityBuffer buffer,
        DensityVolume volume, int sx, int sy, int sz, double scaleXz, double scaleY, float amplitude) {
        POINTS.add((long) sx * sy * sz);
        if (m == Mode.CHECK) {
            // The game's own result, into a buffer of its own; that is what the world gets.
            DensityBuffer own = DensityBuffer.createUnpooled(sx * sy * sz);
            c.bypass = true;
            try {
                noise.addToVolume(own, volume, scaleXz, scaleY, amplitude);
            } finally {
                c.bypass = false;
            }
            long bad = 0;
            for (int z = 0, i = 0; z < sz; z++) {
                for (int x = 0; x < sx; x++) {
                    int from = first + z * zStride + x * xStride;
                    for (int y = 0; y < sy; y++, i++) {
                        float mine = own.get(i);
                        bad += Float.floatToRawIntBits(mine) != Float.floatToRawIntBits(r[from + y]) ? 1 : 0;
                        buffer.addTo(i, mine);
                    }
                }
            }
            COMPARED.add((long) sx * sy * sz);
            MISMATCHED.add(bad);
            return;
        }
        for (int z = 0, i = 0; z < sz; z++) {
            for (int x = 0; x < sx; x++) {
                int from = first + z * zStride + x * xStride;
                for (int y = 0; y < sy; y++, i++) {
                    buffer.addTo(i, r[from + y]);
                }
            }
        }
    }

    /**
     * One fill nothing covered, sent to the card by itself and waited for: the path that replaces the game's own code.
     * True when the card's floats are in the buffer; false only while the server is closing and the card is silent.
     */
    private static boolean demand(Noise noise, byte[] perms, double offsetX, double offsetY, double offsetZ, DoubleUnaryOperator wrap, double fudge,
        DensityBuffer buffer, DensityVolume volume, double scaleXz, double scaleY, float amplitude) {
        long t0 = System.nanoTime();
        int sx = volume.sizeX();
        int sy = volume.sizeY();
        int sz = volume.sizeZ();
        FillBlock b = Pool.block();
        int noiseOff = b.noise(perms);
        int first = b.fill(noiseOff, perms, offsetX, offsetY, offsetZ, sx, sy, sz, volume.minBlockX(), volume.minBlockY(), volume.minBlockZ(),
            volume.stepBlockX(), volume.stepBlockY(), volume.stepBlockZ(), scaleXz, scaleY, amplitude, fudge, wrap);
        if (first < 0) {
            throw new IllegalStateException("phioffload: a noise fill of " + sx + " x " + sy + " x " + sz + " is larger than one card request");
        }
        b.finish();
        CardLink.Ticket t = CardLink.submit(b, Pool.floats(b.outFloats()), true);
        if (!t.await()) {
            if (CardLink.stopping()) {
                state = "offload: on; the card was silent while the server closed (" + t.error() + "), the game's code finished the chunks in flight";
                return false;
            }
            ERRORS.increment();
            state = "offload: on, no fallback; the card failed: " + t.error();
            throw new IllegalStateException("phioffload: the card did not compute a noise fill (" + t.error()
                + ") and fallback=off forbids the game's own code; fallback=host in config/phioffload.properties allows it");
        }
        int tall = FillBlock.paddedY(sy);
        for (int z = 0, i = 0; z < sz; z++) {
            for (int x = 0; x < sx; x++) {
                int from = first + (z * sx + x) * tall;
                for (int y = 0; y < sy; y++, i++) {
                    buffer.addTo(i, t.out[from + y]);
                }
            }
        }
        POINTS.add((long) sx * sy * sz);
        Pool.give(t.out);
        Pool.give(b);
        DEMAND_NS.add(System.nanoTime() - t0);
        return true;
    }

    private static void fail(String why) {
        ERRORS.increment();
        if (hostFallback && ERRORS.sum() >= MAX_ERRORS) {
            mode = Mode.OFF;
            state = "offload: switched off after " + ERRORS.sum() + " errors, the last: " + why;
        } else {
            state = "offload: " + mode.name().toLowerCase() + ", last error: " + why;
        }
    }

    /** Counters for a gate: served from a lattice, sent on demand inside and outside a context, run by the host inside and outside, floats compared, floats different, errors. */
    public static long[] counts() {
        return new long[] {SERVED.sum(), DEMAND_INSIDE.sum(), DEMAND_OUTSIDE.sum(), HOST_INSIDE.sum(), HOST_OUTSIDE.sum(), COMPARED.sum(),
            MISMATCHED.sum(), ERRORS.sum()};
    }

    /** The lattices learned by one generator for its full terrain recipe and for the recipe of terrain stages with the density on the card (for a gate). */
    public static int[] learnedFamilies(Object generator) {
        int[] r = new int[2];
        synchronized (RECIPES) {
            Recipe[] all = RECIPES.get(generator);
            if (all != null) {
                r[0] += all[TERRAIN].families();
                r[1] += all[TERRAIN_DP].families();
            }
        }
        return r;
    }

    /** Counters for a gate: the stages begun by kind (biomes, terrain, column, terrain with the density on the card), then the full-lattice asks made after the game computed a density. */
    public static long[] stageCounts() {
        return new long[] {CONTEXTS[0].sum(), CONTEXTS[1].sum(), CONTEXTS[2].sum(), CONTEXTS[3].sum(), FULL_AFTER_ALL.sum()};
    }

    public static List<String> report() {
        List<String> out = new ArrayList<>();
        long asks = Math.max(1, ASKS.sum());
        long demands = Math.max(1, DEMAND_INSIDE.sum() + DEMAND_OUTSIDE.sum());
        long waits = Math.max(1, BEGIN_WAITS.sum());
        int families = 0;
        int dpFamilies = 0;
        synchronized (RECIPES) {
            for (Recipe[] r : RECIPES.values()) {
                dpFamilies += r[TERRAIN_DP].families();
                for (Recipe one : r) {
                    families += one.families();
                }
            }
        }
        int ahead;
        long held;
        synchronized (AHEAD) {
            ahead = AHEAD.size();
            held = aheadFloats;
        }
        out.add(state);
        out.add(String.format("offload stages: %s %d, %s %d, %s %d, %s %d; lattices learned %d; asks %d of %.1f lattices each, built in %.3f ms; internal faults %d",
            STAGE[BIOMES], CONTEXTS[BIOMES].sum(), STAGE[TERRAIN], CONTEXTS[TERRAIN].sum(), STAGE[COLUMN], CONTEXTS[COLUMN].sum(), STAGE[TERRAIN_DP], CONTEXTS[TERRAIN_DP].sum(),
            families, ASKS.sum(),
            (double) ASKED.sum() / asks, BUILD_NS.sum() / 1e6 / asks, GUARDED.sum()));
        out.add(String.format("offload terrain stages with the density on the card: %d lattices learned (of the %d above) for them; %d of them asked the full terrain lattices after the game had to compute the density",
            dpFamilies, families, FULL_AFTER_ALL.sum()));
        out.add(String.format("offload ahead of need: asked %d, used %d (%d already answered when the stage began), dropped %d; held now %d (%.1f MB)",
            AHEAD_ASKED.sum(), AHEAD_USED.sum(), AHEAD_READY.sum(), AHEAD_DROPPED.sum(), ahead, held * 4 / 1e6));
        out.add(String.format("offload fills: served from a lattice %d; sent to the card on demand %d in a stage + %d outside one (%.3f ms each); run by the host's code %d in a stage + %d outside one; points from the card %d",
            SERVED.sum(), DEMAND_INSIDE.sum(), DEMAND_OUTSIDE.sum(), DEMAND_NS.sum() / 1e6 / demands, HOST_INSIDE.sum(), HOST_OUTSIDE.sum(), POINTS.sum()));
        out.add(String.format("offload a stage waited %.3f ms for its floats; errors %d; fills the game's code finished while the server closed %d",
            BEGIN_WAIT_NS.sum() / 1e6 / waits, ERRORS.sum(), HOST_AT_STOP.sum()));
        out.add(String.format("offload check: %d card floats compared with the game's own, %d different", COMPARED.sum(), MISMATCHED.sum()));
        List<Map.Entry<String, LongAdder>> misses = new ArrayList<>(MISSES.entrySet());
        misses.sort((x, y) -> Long.compare(y.getValue().sum(), x.getValue().sum()));
        out.add(String.format("offload fills no lattice covered, inside a stage: %d kinds, %d more not listed; the most frequent:", misses.size(), MISSES_UNLISTED.sum()));
        for (int i = 0; i < misses.size() && i < 12; i++) {
            out.add(String.format("  %8d  %s", misses.get(i).getValue().sum(), misses.get(i).getKey()));
        }
        out.addAll(DensityCard.report());
        out.addAll(CardLink.report());
        return out;
    }
}
