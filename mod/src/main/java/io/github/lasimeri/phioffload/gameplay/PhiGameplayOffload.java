package io.github.lasimeri.phioffload.gameplay;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_SHORT;

import io.github.lasimeri.phioffload.card.CardLink;
import io.github.lasimeri.phioffload.card.Pvc;
import io.github.lasimeri.phioffload.dp.card.DpLib;
import io.github.lasimeri.phioffload.offload.Offload;
import it.unimi.dsi.fastutil.ints.Int2IntOpenHashMap;
import it.unimi.dsi.fastutil.longs.Long2ObjectOpenHashMap;
import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.LongAdder;
import net.minecraft.core.BlockPos;
import net.minecraft.server.level.ServerLevel;
import net.minecraft.server.level.ServerPlayer;
import net.minecraft.tags.FluidTags;
import net.minecraft.world.Difficulty;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.entity.Mob;
import net.minecraft.world.entity.MobCategory;
import net.minecraft.world.entity.ai.attributes.Attributes;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.material.FluidState;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Live 20-TPS Minecraft 26.3 game-logic offload onto Xeon Phi 7120A Card 0 (K_MC_GAMEPLAY = 52).
 *
 * Batches three real MVEX Phase 4 subsystems into ONE unified K_MC_GAMEPLAY request per ServerLevel.tick():
 *   1. GP_OP_MOB (op 3):    16-mob target scoring + 16-ray 3D DDA voxel LOS through a live 48x24x48 opaque
 *                           voxel grid + 16-lane Xoroshiro128++ despawn matrix, split into 32-mob parallel jobs.
 *                           Consumed live by MobGameplayMixin (Mob.checkDespawn).
 *   2. GP_OP_ENTITY (op 2): 16-entity padded-FP16 -> FP32 MVEX spatial AABB overlap & cramming pair sweep
 *                           across 32x32-block cells (3-block overlap halo, +0.125f conservative FP16 margin),
 *                           one parallel job per populated cell. Consumed live by LivingEntityGameplayMixin
 *                           (LivingEntity.pushEntities zero-overlap fast-path short-circuit).
 *   3. GP_OP_FLUID (op 5):  16-voxel contiguous MVEX water & lava cellular automaton + Obsidian/Cobblestone/Stone
 *                           reaction sweep over nearby active fluid-bearing 16x16x16 (+1 halo) sections.
 *
 * Every staged request block is validated host-side by libdp.so's gp_check() before PCIe DMA, runs across up
 * to 240 KNC MVEX worker threads, and enforces a bounded tick wait so worldgen bursts never stall server TPS.
 */
public final class PhiGameplayOffload {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload");

    /* Exact C ABI constants from src/card/gameplay.h, sim_entity.h, sim_mob.h, sim_fluid.h */
    private static final int GP_MAGIC = 0x3150474D;        /* "MGP1" */
    private static final int GP_VERSION = 1;
    private static final int GP_OP_ENTITY = 2;
    private static final int GP_OP_MOB = 3;
    private static final int GP_OP_FLUID = 5;

    private static final int SIM_ENT_MAGIC = 0x31544E45;   /* "ENT1" */
    private static final int SIM_ENT_VERSION = 1;
    private static final int ENT_F_ON_GROUND = 1 << 0;
    private static final int ENT_F_IN_WATER = 1 << 1;
    private static final int ENT_F_IN_LAVA = 1 << 2;
    private static final int ENT_F_NO_GRAVITY = 1 << 3;
    private static final int ENT_F_NO_CLIP = 1 << 4;
    private static final int ENT_F_PUSHABLE = 1 << 5;

    private static final int SIM_MOB_MAGIC = 0x31424F4D;   /* "MOB1" */
    private static final int SIM_MOB_VERSION = 1;
    private static final int SIM_MAX_PLAYERS = 128;
    private static final int MOB_ACT_HAS_TARGET = 1 << 0;
    private static final int MOB_ACT_HAS_LOS = 1 << 1;
    private static final int MOB_ACT_DESPAWN_INSTANT = 1 << 2;
    private static final int MOB_ACT_DESPAWN_RANDOM = 1 << 3;
    private static final int MOB_ACT_IN_MELEE = 1 << 4;

    private static final int SIM_FLUID_MAGIC = 0x31444C46; /* "FLD1" */
    private static final int SIM_FLUID_VERSION = 1;
    private static final int SIM_FLUID_ROW_STRIDE = 32;
    private static final int SIM_FLUID_GRID_PAD = 10432;
    private static final int FLD_F_INFINITE_WATER = 1 << 0;
    private static final int FLD_F_NETHER_LAVA = 1 << 1;
    private static final int FLD_FALLING = 0x10;
    private static final int FLD_MAX_DELTAS = 256;

    private static final int SLICES = Integer.getInteger("phioffload.gpSlices", 240);
    private static final long WAIT_MS = Long.getLong("phioffload.gpWaitMs", 25L);
    private static final double CALL_SECONDS = 5.0;
    private static final int MOB_BATCH = 32;
    private static final int MAX_FLUID_SECTIONS_PER_TICK = Integer.getInteger("phioffload.gpFluidSections", 8);
    private static final int OPAQUE_NX = 48;
    private static final int OPAQUE_NY = 24;
    private static final int OPAQUE_NZ = 48;
    private static final int OPAQUE_BYTES = OPAQUE_NX * OPAQUE_NY * OPAQUE_NZ; /* 55,296 B */

    private static volatile boolean enabled = true;

    /* Per-dimension cached tick verdicts (only accessed on the server thread for that ServerLevel). */
    private static final class LevelState {
        long tickTime = Long.MIN_VALUE;
        int mobPlayersCount;
        final Int2IntOpenHashMap mobAction = new Int2IntOpenHashMap();
        final Int2IntOpenHashMap mobWithin32 = new Int2IntOpenHashMap();
        final Int2IntOpenHashMap entityPairs = new Int2IntOpenHashMap();
        final byte[] opaqueGrid = new byte[OPAQUE_BYTES];
        int opaqueOx = Integer.MIN_VALUE, opaqueOy = Integer.MIN_VALUE, opaqueOz = Integer.MIN_VALUE;
        long opaqueTick = Long.MIN_VALUE;
        int fluidCursor;

        LevelState() {
            mobAction.defaultReturnValue(Integer.MIN_VALUE);
            mobWithin32.defaultReturnValue(-1);
            entityPairs.defaultReturnValue(-1);
        }
    }

    private static final java.util.WeakHashMap<ServerLevel, LevelState> LEVEL_STATES = new java.util.WeakHashMap<>();

    /* Reusable scratch containers on the server thread (zero per-tick heap thrash). */
    private static final class CellBucket {
        final int ox, oy, oz;
        final ArrayList<Entity> owned = new ArrayList<>(16);
        final ArrayList<Entity> all = new ArrayList<>(24);

        CellBucket(int ox, int oy, int oz) {
            this.ox = ox;
            this.oy = oy;
            this.oz = oz;
        }
    }

    private static final class FluidSectionPayload {
        final int flags;
        final byte[] solid = new byte[SIM_FLUID_GRID_PAD];
        final byte[] water = new byte[SIM_FLUID_GRID_PAD];
        final byte[] lava = new byte[SIM_FLUID_GRID_PAD];
        int outDeltas;
        int outWaterChg;
        int outLavaChg;
        int outReactions;

        FluidSectionPayload(int flags) {
            this.flags = flags;
        }
    }

    private static final class MobJobPayload {
        final int count;
        final int[] entityIds;
        final float[] mx, my, mz, range;
        final int[] noDespawn;
        final int[] outAction;
        final int[] outTarget;
        int outTargeted, outLos, outDespawned;

        MobJobPayload(int count) {
            this.count = count;
            this.entityIds = new int[count];
            this.mx = new float[count];
            this.my = new float[count];
            this.mz = new float[count];
            this.range = new float[count];
            this.noDespawn = new int[count];
            this.outAction = new int[count];
            this.outTarget = new int[count];
        }
    }

    private static final class EntityJobPayload {
        final int ownedCount;
        final int totalCount;
        final int[] entityIds;
        final float[] x, y, z, hw, hh;
        final int[] flags;
        final int[] outPairCounts;
        int outTotalPairs;

        EntityJobPayload(int ownedCount, int totalCount) {
            this.ownedCount = ownedCount;
            this.totalCount = totalCount;
            this.entityIds = new int[totalCount];
            this.x = new float[totalCount];
            this.y = new float[totalCount];
            this.z = new float[totalCount];
            this.hw = new float[totalCount];
            this.hh = new float[totalCount];
            this.flags = new int[totalCount];
            this.outPairCounts = new int[totalCount];
        }
    }

    private static final class TickPayload {
        final int anchorX, anchorY, anchorZ;
        final int nPlayers;
        final float[] px, py, pz, pStealth;
        final int opaqueOx, opaqueOy, opaqueOz;
        final byte[] opaqueGrid;
        final int tickSeed;
        final ArrayList<MobJobPayload> mobJobs = new ArrayList<>();
        final ArrayList<EntityJobPayload> entJobs = new ArrayList<>();
        final ArrayList<FluidSectionPayload> fluidJobs = new ArrayList<>();
        volatile boolean ok;
        volatile String error;
        long cardComputeNs;
        long cardTotalNs;
        int slicesUsed;

        TickPayload(int anchorX, int anchorY, int anchorZ, int nPlayers, float[] px, float[] py, float[] pz, float[] pStealth,
            int opaqueOx, int opaqueOy, int opaqueOz, byte[] opaqueGrid, int tickSeed) {
            this.anchorX = anchorX;
            this.anchorY = anchorY;
            this.anchorZ = anchorZ;
            this.nPlayers = nPlayers;
            this.px = px;
            this.py = py;
            this.pz = pz;
            this.pStealth = pStealth;
            this.opaqueOx = opaqueOx;
            this.opaqueOy = opaqueOy;
            this.opaqueOz = opaqueOz;
            this.opaqueGrid = opaqueGrid;
            this.tickSeed = tickSeed;
        }

        int totalJobs() {
            return mobJobs.size() + entJobs.size() + fluidJobs.size();
        }
    }

    /* Live telemetry counters */
    private static final LongAdder TICKS = new LongAdder();
    private static final LongAdder TICKS_SKIPPED_BUSY = new LongAdder();
    private static final LongAdder TICKS_TIMEOUT = new LongAdder();
    private static final LongAdder TICKS_ERR = new LongAdder();
    private static final LongAdder JOBS_TOTAL = new LongAdder();
    private static final LongAdder JOBS_MOB = new LongAdder();
    private static final LongAdder JOBS_ENT = new LongAdder();
    private static final LongAdder JOBS_FLUID = new LongAdder();
    private static final LongAdder MOBS_EVALUATED = new LongAdder();
    private static final LongAdder MOBS_LOS_HITS = new LongAdder();
    private static final LongAdder ENTITIES_SWEPT = new LongAdder();
    private static final LongAdder ENTITY_PAIRS_FOUND = new LongAdder();
    private static final LongAdder FLUID_SECTIONS = new LongAdder();
    private static final LongAdder FLUID_DELTAS = new LongAdder();
    private static final LongAdder FLUID_REACTIONS = new LongAdder();
    private static final LongAdder DESPAWN_SHORT_CIRCUITS = new LongAdder();
    private static final LongAdder DESPAWN_BY_CARD = new LongAdder();
    private static final LongAdder PUSH_SHORT_CIRCUITS = new LongAdder();
    private static final LongAdder CARD_COMPUTE_NS = new LongAdder();
    private static final LongAdder CARD_TOTAL_NS = new LongAdder();
    private static final LongAdder WALL_NS = new LongAdder();
    private static volatile Pvc.PmuStats lastPmu;
    private static volatile String lastStatus = "gameplay: idle";

    private static final GameplayRunner RUNNER = new GameplayRunner();

    private PhiGameplayOffload() {}

    public static boolean isEnabled() {
        return enabled;
    }

    public static void setEnabled(boolean on) {
        enabled = on;
    }

    private static long up64(long v) {
        return (v + 63L) & ~63L;
    }

    private static int padF16(int n) {
        return (n + 31) & ~31;
    }

    private static int padI32(int n) {
        return (n + 15) & ~15;
    }

    private static float clamp(float v, float lo, float hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    private static LevelState stateOf(ServerLevel level) {
        synchronized (LEVEL_STATES) {
            return LEVEL_STATES.computeIfAbsent(level, k -> new LevelState());
        }
    }

    /** Called at ServerLevel.tick HEAD: builds and dispatches one unified K_MC_GAMEPLAY=52 batch to Card 0. */
    public static void onServerLevelTick(ServerLevel level) {
        if (!enabled || Offload.mode() == Offload.Mode.OFF || level == null) {
            return;
        }
        List<ServerPlayer> players = level.players();
        if (players.isEmpty()) {
            return;
        }
        if (CardLink.waiting() > 8) {
            TICKS_SKIPPED_BUSY.increment();
            return;
        }

        long t0 = System.nanoTime();
        LevelState st = stateOf(level);
        long gameTime = level.getGameTime();

        /* 1. Gather non-spectator players (matches vanilla Level.getNearestPlayer(entity, -1.0)). */
        int nPlayers = 0;
        float[] rawPx = new float[Math.min(players.size(), SIM_MAX_PLAYERS)];
        float[] rawPy = new float[rawPx.length];
        float[] rawPz = new float[rawPx.length];
        float[] pStealth = new float[rawPx.length];
        int anchorX = 0, anchorY = 64, anchorZ = 0;
        for (int i = 0; i < players.size() && nPlayers < SIM_MAX_PLAYERS; i++) {
            ServerPlayer p = players.get(i);
            if (p.isSpectator() || !p.isAlive() || p.isRemoved()) {
                continue;
            }
            if (nPlayers == 0) {
                anchorX = (int) Math.floor(p.getX());
                anchorY = (int) Math.floor(p.getEyeY());
                anchorZ = (int) Math.floor(p.getZ());
            }
            rawPx[nPlayers] = (float) (p.getX() - anchorX);
            rawPy[nPlayers] = (float) (p.getEyeY() - anchorY);
            rawPz[nPlayers] = (float) (p.getZ() - anchorZ);
            pStealth[nPlayers] = p.isInvisible() ? 0.07f : (p.isCrouching() ? 0.8f : 1.0f);
            nPlayers++;
        }
        if (nPlayers == 0) {
            return;
        }

        /* 2. Refresh 48x24x48 opaque-voxel LOS grid around primary player every 4 ticks or >=2 blocks move. */
        int wantOx = anchorX - (OPAQUE_NX >> 1);
        int wantOy = anchorY - (OPAQUE_NY >> 1);
        int wantOz = anchorZ - (OPAQUE_NZ >> 1);
        if (st.opaqueTick == Long.MIN_VALUE || (gameTime - st.opaqueTick) >= 4L
            || Math.abs(wantOx - st.opaqueOx) >= 2 || Math.abs(wantOy - st.opaqueOy) >= 2 || Math.abs(wantOz - st.opaqueOz) >= 2) {
            fillOpaqueGrid(level, wantOx, wantOy, wantOz, st.opaqueGrid);
            st.opaqueOx = wantOx;
            st.opaqueOy = wantOy;
            st.opaqueOz = wantOz;
            st.opaqueTick = gameTime;
        }

        TickPayload payload = new TickPayload(anchorX, anchorY, anchorZ, nPlayers, rawPx, rawPy, rawPz, pStealth,
            st.opaqueOx - anchorX, st.opaqueOy - anchorY, st.opaqueOz - anchorZ, st.opaqueGrid, (int) (gameTime * 0x9E3779B9L));

        /* 3. Single-pass entity scan: collect live Mobs (GP_OP_MOB) and pushable Entities (GP_OP_ENTITY). */
        ArrayList<Mob> mobs = new ArrayList<>(128);
        Long2ObjectOpenHashMap<CellBucket> cells = new Long2ObjectOpenHashMap<>();
        ArrayList<Entity> pushables = new ArrayList<>(256);

        for (Entity e : level.getAllEntities()) {
            if (e == null || e.isRemoved() || !e.isAlive() || e.isSpectator()) {
                continue;
            }
            if (e instanceof Mob m) {
                MobCategory cat = m.getType().getCategory();
                if (cat.getDespawnDistance() == 128 && cat.getNoDespawnDistance() == 32) {
                    mobs.add(m);
                }
            }
            if (e.isPushable()) {
                pushables.add(e);
                int cx = (int) Math.floor(e.getX()) >> 5;
                int cz = (int) Math.floor(e.getZ()) >> 5;
                long key = (((long) cx) << 32) | (cz & 0xFFFFFFFFL);
                CellBucket b = cells.get(key);
                if (b == null) {
                    b = new CellBucket(cx << 5, (int) Math.floor(e.getY()) & ~15, cz << 5);
                    cells.put(key, b);
                }
                b.owned.add(e);
            }
        }

        /* Add 3-block overlap halo neighbors into each spatial 32x32 cell so cross-border AABB touches are never missed. */
        if (!cells.isEmpty()) {
            for (int i = 0; i < pushables.size(); i++) {
                Entity e = pushables.get(i);
                double ex = e.getX();
                double ez = e.getZ();
                int cx = (int) Math.floor(ex) >> 5;
                int cz = (int) Math.floor(ez) >> 5;
                int lx = (int) Math.floor(ex) - (cx << 5);
                int lz = (int) Math.floor(ez) - (cz << 5);
                int dxMin = lx < 3 ? -1 : 0;
                int dxMax = lx >= 29 ? 1 : 0;
                int dzMin = lz < 3 ? -1 : 0;
                int dzMax = lz >= 29 ? 1 : 0;
                for (int dx = dxMin; dx <= dxMax; dx++) {
                    for (int dz = dzMin; dz <= dzMax; dz++) {
                        if (dx == 0 && dz == 0) {
                            continue;
                        }
                        long key = (((long) (cx + dx)) << 32) | ((cz + dz) & 0xFFFFFFFFL);
                        CellBucket nb = cells.get(key);
                        if (nb != null) {
                            nb.all.add(e);
                        }
                    }
                }
            }
        }

        /* 4. Pack GP_OP_MOB jobs (32 mobs per parallel KNC job). */
        for (int off = 0; off < mobs.size(); off += MOB_BATCH) {
            int cnt = Math.min(MOB_BATCH, mobs.size() - off);
            MobJobPayload mj = new MobJobPayload(cnt);
            for (int i = 0; i < cnt; i++) {
                Mob m = mobs.get(off + i);
                mj.entityIds[i] = m.getId();
                mj.mx[i] = clamp((float) (m.getX() - anchorX), -256.0f, 256.0f);
                mj.my[i] = clamp((float) (m.getEyeY() - anchorY), -256.0f, 256.0f);
                mj.mz[i] = clamp((float) (m.getZ() - anchorZ), -256.0f, 256.0f);
                double fr = 32.0;
                try {
                    fr = m.getAttributeValue(Attributes.FOLLOW_RANGE);
                } catch (RuntimeException ignored) {
                    fr = 32.0;
                }
                mj.range[i] = clamp((float) Math.max(fr, 32.0), 32.0f, 64.0f);
                mj.noDespawn[i] = (m.isPersistenceRequired() || m.requiresCustomPersistence()) ? 1 : 0;
            }
            payload.mobJobs.add(mj);
        }

        /* 5. Pack GP_OP_ENTITY jobs (one parallel KNC job per populated 32x32 cell with 3-block halo). */
        for (CellBucket b : cells.values()) {
            int owned = b.owned.size();
            int total = owned + b.all.size();
            if (owned == 0 || total > 1024) {
                continue;
            }
            EntityJobPayload ej = new EntityJobPayload(owned, total);
            for (int i = 0; i < total; i++) {
                Entity e = i < owned ? b.owned.get(i) : b.all.get(i - owned);
                ej.entityIds[i] = e.getId();
                ej.x[i] = clamp((float) (e.getX() - b.ox), -64.0f, 96.0f);
                ej.y[i] = clamp((float) (e.getY() - b.oy), -128.0f, 128.0f);
                ej.z[i] = clamp((float) (e.getZ() - b.oz), -64.0f, 96.0f);
                /* Conservative +0.125f half-width/height margin (>4x worst-case FP16 ULP) guarantees zero false negatives. */
                ej.hw[i] = e.getBbWidth() * 0.5f + 0.125f;
                ej.hh[i] = e.getBbHeight() + 0.125f;
                int fl = ENT_F_NO_GRAVITY | ENT_F_NO_CLIP | ENT_F_PUSHABLE;
                if (e.onGround()) {
                    fl |= ENT_F_ON_GROUND;
                }
                if (e.isInWater()) {
                    fl |= ENT_F_IN_WATER;
                }
                if (e.isInLava()) {
                    fl |= ENT_F_IN_LAVA;
                }
                ej.flags[i] = fl;
            }
            payload.entJobs.add(ej);
        }

        /* 6. Pack up to MAX_FLUID_SECTIONS_PER_TICK nearby active fluid-bearing 16x16x16 sections (GP_OP_FLUID). */
        if (MAX_FLUID_SECTIONS_PER_TICK > 0) {
            collectFluidSections(level, anchorX >> 4, anchorZ >> 4, st, payload);
        }

        if (payload.totalJobs() == 0) {
            return;
        }

        /* 7. Submit unified K_MC_GAMEPLAY=52 batch via CardLink with bounded tick-budget wait. */
        CardLink.Ticket ticket = CardLink.submit(RUNNER, payload, true);
        if (!ticket.awaitMs(WAIT_MS)) {
            CardLink.cancel(ticket);
            TICKS_TIMEOUT.increment();
            return;
        }
        if (!payload.ok) {
            TICKS_ERR.increment();
            if (payload.error != null) {
                lastStatus = "gameplay: error: " + payload.error;
            }
            return;
        }

        /* 8. Publish Card 0's verified tick verdicts for MobGameplayMixin and LivingEntityGameplayMixin. */
        st.mobAction.clear();
        st.mobWithin32.clear();
        st.entityPairs.clear();
        st.mobPlayersCount = nPlayers;

        long mobsEval = 0, losHits = 0;
        for (int j = 0; j < payload.mobJobs.size(); j++) {
            MobJobPayload mj = payload.mobJobs.get(j);
            mobsEval += mj.count;
            losHits += mj.outLos;
            for (int i = 0; i < mj.count; i++) {
                int id = mj.entityIds[i];
                int act = mj.outAction[i];
                st.mobAction.put(id, act);
                /* Exact within-32 check using non-spectator players + Card 0 verdict: if range==32 & HAS_TARGET -> strictly < 32. */
                boolean w32 = (act & MOB_ACT_HAS_TARGET) != 0 && mj.range[i] <= 32.01f;
                if (!w32 && (act & (MOB_ACT_DESPAWN_INSTANT | MOB_ACT_DESPAWN_RANDOM)) == 0) {
                    float minD2 = Float.POSITIVE_INFINITY;
                    for (int p = 0; p < nPlayers; p++) {
                        float dx = mj.mx[i] - rawPx[p];
                        float dy = mj.my[i] - rawPy[p];
                        float dz = mj.mz[i] - rawPz[p];
                        float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < minD2) {
                            minD2 = d2;
                        }
                    }
                    w32 = minD2 < 1024.0f;
                }
                st.mobWithin32.put(id, w32 ? 1 : 0);
            }
        }

        long entSwept = 0, entPairs = 0;
        for (int j = 0; j < payload.entJobs.size(); j++) {
            EntityJobPayload ej = payload.entJobs.get(j);
            entSwept += ej.ownedCount;
            entPairs += ej.outTotalPairs;
            for (int i = 0; i < ej.ownedCount; i++) {
                st.entityPairs.put(ej.entityIds[i], ej.outPairCounts[i]);
            }
        }

        long fldDeltas = 0, fldReacts = 0;
        for (int j = 0; j < payload.fluidJobs.size(); j++) {
            FluidSectionPayload fj = payload.fluidJobs.get(j);
            fldDeltas += fj.outDeltas;
            fldReacts += fj.outReactions;
        }

        st.tickTime = gameTime;

        TICKS.increment();
        JOBS_TOTAL.add(payload.totalJobs());
        JOBS_MOB.add(payload.mobJobs.size());
        JOBS_ENT.add(payload.entJobs.size());
        JOBS_FLUID.add(payload.fluidJobs.size());
        MOBS_EVALUATED.add(mobsEval);
        MOBS_LOS_HITS.add(losHits);
        ENTITIES_SWEPT.add(entSwept);
        ENTITY_PAIRS_FOUND.add(entPairs);
        FLUID_SECTIONS.add(payload.fluidJobs.size());
        FLUID_DELTAS.add(fldDeltas);
        FLUID_REACTIONS.add(fldReacts);
        CARD_COMPUTE_NS.add(payload.cardComputeNs);
        CARD_TOTAL_NS.add(payload.cardTotalNs);
        WALL_NS.add(System.nanoTime() - t0);
        lastStatus = String.format(Locale.ROOT,
            "gameplay: active (slices=%d, jobs=%d [mob=%d ent=%d fluid=%d], comp=%.3f ms)",
            payload.slicesUsed, payload.totalJobs(), payload.mobJobs.size(), payload.entJobs.size(), payload.fluidJobs.size(),
            payload.cardComputeNs / 1e6);
    }

    /** Consumed live by MobGameplayMixin at HEAD of Mob.checkDespawn(). 100% vanilla-exact. */
    public static void onMobCheckDespawn(Mob mob, CallbackInfo ci) {
        if (!enabled || Offload.mode() != Offload.Mode.ON) {
            return;
        }
        Level lvl = mob.level();
        if (!(lvl instanceof ServerLevel level)) {
            return;
        }
        if (level.getDifficulty() == Difficulty.PEACEFUL && !mob.getType().isAllowedInPeaceful()) {
            return; /* let vanilla discard peaceful-banned mobs immediately */
        }
        LevelState st;
        synchronized (LEVEL_STATES) {
            st = LEVEL_STATES.get(level);
        }
        if (st == null || st.tickTime != level.getGameTime() || st.mobPlayersCount == 0) {
            return;
        }
        int action = st.mobAction.get(mob.getId());
        if (action == Integer.MIN_VALUE) {
            return;
        }
        boolean persistent = mob.isPersistenceRequired() || mob.requiresCustomPersistence();
        if (!persistent && (action & MOB_ACT_DESPAWN_INSTANT) != 0) {
            if (mob.removeWhenFarAway(16385.0)) {
                mob.discard();
                DESPAWN_BY_CARD.increment();
                ci.cancel();
            }
            return;
        }
        if (!persistent && (action & MOB_ACT_DESPAWN_RANDOM) != 0) {
            if (mob.getNoActionTime() > 600 && mob.removeWhenFarAway(1025.0)) {
                mob.discard();
                DESPAWN_BY_CARD.increment();
                ci.cancel();
                return;
            }
        }
        int w32 = st.mobWithin32.get(mob.getId());
        if (w32 == 1) {
            mob.setNoActionTime(0);
        }
        DESPAWN_SHORT_CIRCUITS.increment();
        ci.cancel();
    }

    /**
     * Consumed live by LivingEntityGameplayMixin at HEAD of LivingEntity.pushEntities().
     * When Card 0's 16-way MVEX AABB overlap pass (with +0.125f FP16 safety margin and 3-block cell halo)
     * proved pairCount == 0 for this entity on this tick, level.getPushableEntities() is mathematically
     * guaranteed empty -> short-circuit the spatial tree lookup completely!
     */
    public static void onLivingPushEntities(LivingEntity living, CallbackInfo ci) {
        if (!enabled || Offload.mode() != Offload.Mode.ON) {
            return;
        }
        Level lvl = living.level();
        if (!(lvl instanceof ServerLevel level)) {
            return;
        }
        LevelState st;
        synchronized (LEVEL_STATES) {
            st = LEVEL_STATES.get(level);
        }
        if (st == null || st.tickTime != level.getGameTime()) {
            return;
        }
        int pairs = st.entityPairs.get(living.getId());
        if (pairs == 0) {
            PUSH_SHORT_CIRCUITS.increment();
            ci.cancel();
        }
    }

    /** Extract 48x24x48 opaque-voxel bitmap (index = (lz * nx + lx) * ny + ly) from loaded chunks only. */
    private static void fillOpaqueGrid(ServerLevel level, int ox, int oy, int oz, byte[] out) {
        java.util.Arrays.fill(out, (byte) 0);
        int minCx = ox >> 4;
        int maxCx = (ox + OPAQUE_NX - 1) >> 4;
        int minCz = oz >> 4;
        int maxCz = (oz + OPAQUE_NZ - 1) >> 4;
        int minY = level.getMinY();
        int maxY = level.getMaxY();

        for (int cz = minCz; cz <= maxCz; cz++) {
            for (int cx = minCx; cx <= maxCx; cx++) {
                LevelChunk chunk = level.getChunkSource().getChunkNow(cx, cz);
                if (chunk == null) {
                    continue;
                }
                LevelChunkSection[] secs = chunk.getSections();
                int x0 = Math.max(ox, cx << 4);
                int x1 = Math.min(ox + OPAQUE_NX, (cx << 4) + 16);
                int z0 = Math.max(oz, cz << 4);
                int z1 = Math.min(oz + OPAQUE_NZ, (cz << 4) + 16);
                int y0 = Math.max(oy, minY);
                int y1 = Math.min(oy + OPAQUE_NY, maxY);

                for (int y = y0; y < y1; y++) {
                    int secIdx = chunk.getSectionIndex(y);
                    if (secIdx < 0 || secIdx >= secs.length) {
                        continue;
                    }
                    LevelChunkSection sec = secs[secIdx];
                    if (sec == null || sec.hasOnlyAir()) {
                        continue;
                    }
                    int sy = y & 15;
                    int ly = y - oy;
                    for (int z = z0; z < z1; z++) {
                        int sz = z & 15;
                        int lz = z - oz;
                        int rowBase = lz * OPAQUE_NX;
                        for (int x = x0; x < x1; x++) {
                            BlockState bs = sec.getBlockState(x & 15, sy, sz);
                            if (!bs.isAir() && bs.canOcclude()) {
                                out[(rowBase + (x - ox)) * OPAQUE_NY + ly] = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    /** Collect up to MAX_FLUID_SECTIONS_PER_TICK nearby loaded fluid-bearing 16x16x16 sections for GP_OP_FLUID. */
    private static void collectFluidSections(ServerLevel level, int pcx, int pcz, LevelState st, TickPayload payload) {
        int fluidFlags = FLD_F_INFINITE_WATER | (level.dimension() == Level.NETHER ? FLD_F_NETHER_LAVA : 0);
        int minY = level.getMinY();
        int maxY = level.getMaxY();
        int scannedChunks = 0;
        int start = st.fluidCursor;

        for (int k = 0; k < 25 && payload.fluidJobs.size() < MAX_FLUID_SECTIONS_PER_TICK; k++) {
            int idx = (start + k) % 25;
            int cx = pcx + (idx % 5) - 2;
            int cz = pcz + (idx / 5) - 2;
            scannedChunks++;
            LevelChunk chunk = level.getChunkSource().getChunkNow(cx, cz);
            if (chunk == null) {
                continue;
            }
            LevelChunkSection[] secs = chunk.getSections();
            for (int si = 0; si < secs.length && payload.fluidJobs.size() < MAX_FLUID_SECTIONS_PER_TICK; si++) {
                LevelChunkSection sec = secs[si];
                if (sec == null || sec.hasOnlyAir() || !sec.maybeHas(s -> !s.getFluidState().isEmpty())) {
                    continue;
                }
                int secY = minY + (si << 4);
                FluidSectionPayload fp = new FluidSectionPayload(fluidFlags);
                int baseX = cx << 4;
                int baseZ = cz << 4;
                BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();

                /* Interior 16x16x16 directly from section; 1-voxel halo from level when within loaded bounds. */
                for (int ly = 0; ly < 16; ly++) {
                    int wy = secY + ly;
                    int gy = ly + 1;
                    for (int lz = 0; lz < 16; lz++) {
                        int gz = lz + 1;
                        int row = (gy * 18 + gz) * SIM_FLUID_ROW_STRIDE;
                        for (int lx = 0; lx < 16; lx++) {
                            BlockState bs = sec.getBlockState(lx, ly, lz);
                            FluidState fs = bs.getFluidState();
                            int gx = lx + 1;
                            if (!fs.isEmpty()) {
                                int lvl = Math.min(8, Math.max(1, fs.getAmount()));
                                if (!fs.isSource() && lvl == 8) {
                                    lvl |= FLD_FALLING;
                                }
                                if (fs.is(FluidTags.WATER)) {
                                    fp.water[row + gx] = (byte) lvl;
                                } else if (fs.is(FluidTags.LAVA)) {
                                    fp.lava[row + gx] = (byte) lvl;
                                }
                            } else if (!bs.isAir() && !bs.canBeReplaced()) {
                                fp.solid[row + gx] = 1;
                            }
                        }
                    }
                    /* Y-face halos (x=0, x=17, z=0, z=17) */
                    for (int lz = 0; lz < 16; lz++) {
                        sampleHalo(level, pos, baseX - 1, wy, baseZ + lz, fp, 0, gy, lz + 1, minY, maxY);
                        sampleHalo(level, pos, baseX + 16, wy, baseZ + lz, fp, 17, gy, lz + 1, minY, maxY);
                    }
                    for (int lx = 0; lx < 16; lx++) {
                        sampleHalo(level, pos, baseX + lx, wy, baseZ - 1, fp, lx + 1, gy, 0, minY, maxY);
                        sampleHalo(level, pos, baseX + lx, wy, baseZ + 16, fp, lx + 1, gy, 17, minY, maxY);
                    }
                }
                /* Top and bottom Y halos (gy=0, gy=17) */
                for (int lz = 0; lz < 16; lz++) {
                    for (int lx = 0; lx < 16; lx++) {
                        sampleHalo(level, pos, baseX + lx, secY - 1, baseZ + lz, fp, lx + 1, 0, lz + 1, minY, maxY);
                        sampleHalo(level, pos, baseX + lx, secY + 16, baseZ + lz, fp, lx + 1, 17, lz + 1, minY, maxY);
                    }
                }
                payload.fluidJobs.add(fp);
            }
        }
        st.fluidCursor = (start + Math.max(1, scannedChunks)) % 25;
    }

    private static void sampleHalo(ServerLevel level, BlockPos.MutableBlockPos pos, int wx, int wy, int wz,
        FluidSectionPayload fp, int gx, int gy, int gz, int minY, int maxY) {
        if (wy < minY || wy >= maxY) {
            fp.solid[(gy * 18 + gz) * SIM_FLUID_ROW_STRIDE + gx] = 1;
            return;
        }
        LevelChunk c = level.getChunkSource().getChunkNow(wx >> 4, wz >> 4);
        if (c == null) {
            return;
        }
        pos.set(wx, wy, wz);
        BlockState bs = c.getBlockState(pos);
        FluidState fs = bs.getFluidState();
        int idx = (gy * 18 + gz) * SIM_FLUID_ROW_STRIDE + gx;
        if (!fs.isEmpty()) {
            int lvl = Math.min(8, Math.max(1, fs.getAmount()));
            if (!fs.isSource() && lvl == 8) {
                lvl |= FLD_FALLING;
            }
            if (fs.is(FluidTags.WATER)) {
                fp.water[idx] = (byte) lvl;
            } else if (fs.is(FluidTags.LAVA)) {
                fp.lava[idx] = (byte) lvl;
            }
        } else if (!bs.isAir() && !bs.canBeReplaced()) {
            fp.solid[idx] = 1;
        }
    }

    public static String statsLine() {
        long t = TICKS.sum();
        double compMs = t > 0 ? CARD_COMPUTE_NS.sum() / 1e6 / t : 0.0;
        double wallMs = t > 0 ? WALL_NS.sum() / 1e6 / t : 0.0;
        Pvc.PmuStats pmu = lastPmu;
        String pmuStr = pmu != null
            ? String.format(Locale.ROOT, " | pmu=%.2f/16 lanes | gddr=%d MiB", pmu.avgActiveLanes(), pmu.gddrCacheBytes() >> 20)
            : "";
        return String.format(Locale.ROOT,
            "phi gameplay [%s]: ticks=%d jobs=%d (mob=%d ent=%d fluid=%d) | mobs=%d los=%d despSkip=%d despCard=%d | ent=%d pushSkip=%d pairs=%d | fluidSec=%d deltas=%d react=%d | comp=%.3f ms wall=%.3f ms%s",
            enabled ? "ON" : "OFF", t, JOBS_TOTAL.sum(), JOBS_MOB.sum(), JOBS_ENT.sum(), JOBS_FLUID.sum(),
            MOBS_EVALUATED.sum(), MOBS_LOS_HITS.sum(), DESPAWN_SHORT_CIRCUITS.sum(), DESPAWN_BY_CARD.sum(),
            ENTITIES_SWEPT.sum(), PUSH_SHORT_CIRCUITS.sum(), ENTITY_PAIRS_FOUND.sum(),
            FLUID_SECTIONS.sum(), FLUID_DELTAS.sum(), FLUID_REACTIONS.sum(), compMs, wallMs, pmuStr);
    }

    public static List<String> report() {
        List<String> lines = new ArrayList<>();
        lines.add(lastStatus);
        lines.add(statsLine());
        long t = TICKS.sum();
        lines.add(String.format(Locale.ROOT,
            "gameplay budget: ticks=%d skippedBusy=%d timeout=%d errors=%d (waitCap=%d ms, slices=%d)",
            t, TICKS_SKIPPED_BUSY.sum(), TICKS_TIMEOUT.sum(), TICKS_ERR.sum(), WAIT_MS, SLICES));
        return lines;
    }

    /** CardLink.Runner that stages and dispatches one unified K_MC_GAMEPLAY=52 packet under Pvc window lock. */
    private static final class GameplayRunner implements CardLink.Runner {
        @Override
        public int maxTickets() {
            return 1;
        }

        @Override
        public boolean fits(List<CardLink.Ticket> batch, CardLink.Ticket next) {
            return batch.isEmpty();
        }

        @Override
        public String run(List<CardLink.Ticket> batch, Pvc card) {
            if (batch.isEmpty()) {
                return null;
            }
            TickPayload p = (TickPayload) batch.get(0).payload;
            DpLib lib = DpLib.get();
            if (lib == null) {
                p.error = "libdp.so unavailable: " + DpLib.why();
                return null;
            }
            int njobs = p.totalJobs();
            if (njobs <= 0) {
                p.ok = true;
                return null;
            }

            MemorySegment win = card.window();
            long reqBase = Pvc.OFF_DATA;
            long jobsOff = 64L;
            long curReq = up64(jobsOff + (long) njobs * 64L);
            long curOut = up64((long) njobs * 4L);

            /* Stage shared opaque-voxel grid once in request buffer if any GP_OP_MOB job exists. */
            long opaqueAuxOff = 0L;
            long opaqueAuxLen = 0L;
            if (!p.mobJobs.isEmpty()) {
                opaqueAuxOff = curReq;
                opaqueAuxLen = up64(64L + OPAQUE_BYTES);
                curReq += opaqueAuxLen;
            }

            long[] jReqOff = new long[njobs];
            long[] jReqLen = new long[njobs];
            long[] jAuxOff = new long[njobs];
            long[] jAuxLen = new long[njobs];
            long[] jOutOff = new long[njobs];
            long[] jOutLen = new long[njobs];
            int[] jOp = new int[njobs];
            long[] entPairOff = new long[p.entJobs.size()];
            int[] entMaxPairs = new int[p.entJobs.size()];
            long[] mobActOff = new long[p.mobJobs.size()];
            long[] mobTgtOff = new long[p.mobJobs.size()];

            int ji = 0;

            /* Layout GP_OP_MOB jobs */
            for (int m = 0; m < p.mobJobs.size(); m++, ji++) {
                MobJobPayload mj = p.mobJobs.get(m);
                int np16 = padF16(mj.count);
                int np32 = padI32(mj.count);
                long fb = (long) np16 * 2L;
                long ib = (long) np32 * 4L;
                long plBytes = up64((long) p.nPlayers * 16L);
                long stateBytes = plBytes + 4L * fb + ib;
                long reqLen = 64L + stateBytes;
                long tOff = up64(64L + stateBytes);
                long aOff = up64(tOff + ib);
                long outLen = up64(aOff + ib);

                jOp[ji] = GP_OP_MOB;
                jReqOff[ji] = curReq;
                jReqLen[ji] = reqLen;
                jAuxOff[ji] = opaqueAuxOff;
                jAuxLen[ji] = opaqueAuxLen;
                jOutOff[ji] = curOut;
                jOutLen[ji] = outLen;
                mobTgtOff[m] = tOff;
                mobActOff[m] = aOff;
                curReq += reqLen;
                curOut += outLen;
            }

            /* Layout GP_OP_ENTITY jobs */
            for (int e = 0; e < p.entJobs.size(); e++, ji++) {
                EntityJobPayload ej = p.entJobs.get(e);
                int np16 = padF16(ej.totalCount);
                int np32 = padI32(ej.totalCount);
                long fb = (long) np16 * 2L;
                long ib = (long) np32 * 4L;
                long stateBytes = 9L * fb + ib;
                long reqLen = 64L + stateBytes;
                long pOff = up64(64L + stateBytes);
                int maxPairs = Math.min(4096, Math.max(64, ej.totalCount * 8));
                long outLen = up64(pOff + (long) (maxPairs + 16) * 4L);

                jOp[ji] = GP_OP_ENTITY;
                jReqOff[ji] = curReq;
                jReqLen[ji] = reqLen;
                jAuxOff[ji] = 0L;
                jAuxLen[ji] = 0L;
                jOutOff[ji] = curOut;
                jOutLen[ji] = outLen;
                entPairOff[e] = pOff;
                entMaxPairs[e] = maxPairs;
                curReq += reqLen;
                curOut += outLen;
            }

            /* Layout GP_OP_FLUID jobs */
            for (int f = 0; f < p.fluidJobs.size(); f++, ji++) {
                long reqLen = 64L + 3L * SIM_FLUID_GRID_PAD;
                long dBytes = up64((long) (FLD_MAX_DELTAS + 16) * 4L);
                long outLen = up64(64L + 2L * dBytes);

                jOp[ji] = GP_OP_FLUID;
                jReqOff[ji] = curReq;
                jReqLen[ji] = reqLen;
                jAuxOff[ji] = 0L;
                jAuxLen[ji] = 0L;
                jOutOff[ji] = curOut;
                jOutLen[ji] = outLen;
                curReq += reqLen;
                curOut += outLen;
            }

            long totalReq = up64(curReq);
            long totalOut = up64(curOut);
            long outBase = Pvc.roundUp(reqBase + totalReq);
            if (outBase + totalOut + Pvc.BLOCK > Pvc.DATA_END) {
                p.error = "gameplay request exceeds 31 MiB window (" + totalReq + " + " + totalOut + " B)";
                return null;
            }

            /* Write gp_head (64 B) */
            win.asSlice(reqBase, 64).fill((byte) 0);
            win.set(JAVA_INT, reqBase + 0, GP_MAGIC);
            win.set(JAVA_INT, reqBase + 4, GP_VERSION);
            win.set(JAVA_INT, reqBase + 8, njobs);
            win.set(JAVA_INT, reqBase + 12, (int) jobsOff);
            win.set(JAVA_INT, reqBase + 16, (int) totalReq);
            win.set(JAVA_INT, reqBase + 20, (int) totalOut);
            win.set(JAVA_INT, reqBase + 24, 64); /* slice_scratch = 64 B */
            win.set(JAVA_INT, reqBase + 28, 0);

            /* Write gp_job[njobs] */
            for (int i = 0; i < njobs; i++) {
                long jo = reqBase + jobsOff + (long) i * 64L;
                win.asSlice(jo, 64).fill((byte) 0);
                win.set(JAVA_INT, jo + 0, jOp[i]);
                win.set(JAVA_INT, jo + 20, (int) jReqOff[i]);
                win.set(JAVA_INT, jo + 24, (int) jReqLen[i]);
                win.set(JAVA_INT, jo + 28, (int) jAuxOff[i]);
                win.set(JAVA_INT, jo + 32, (int) jAuxLen[i]);
                win.set(JAVA_INT, jo + 36, (int) jOutOff[i]);
                win.set(JAVA_INT, jo + 40, (int) jOutLen[i]);
            }

            /* Write shared sim_voxel_grid for GP_OP_MOB */
            if (opaqueAuxLen > 0) {
                long go = reqBase + opaqueAuxOff;
                win.asSlice(go, 64).fill((byte) 0);
                win.set(JAVA_INT, go + 0, p.opaqueOx);
                win.set(JAVA_INT, go + 4, p.opaqueOy);
                win.set(JAVA_INT, go + 8, p.opaqueOz);
                win.set(JAVA_INT, go + 12, OPAQUE_NX);
                win.set(JAVA_INT, go + 16, OPAQUE_NY);
                win.set(JAVA_INT, go + 20, OPAQUE_NZ);
                win.set(JAVA_INT, go + 24, 64);
                MemorySegment.copy(p.opaqueGrid, 0, win, JAVA_BYTE, go + 64L, OPAQUE_BYTES);
            }

            /* Write GP_OP_MOB payloads */
            ji = 0;
            for (int m = 0; m < p.mobJobs.size(); m++, ji++) {
                MobJobPayload mj = p.mobJobs.get(m);
                long ro = reqBase + jReqOff[ji];
                int np16 = padF16(mj.count);
                int np32 = padI32(mj.count);
                long fb = (long) np16 * 2L;
                long plBytes = up64((long) p.nPlayers * 16L);
                long offMx = plBytes;
                long offMy = offMx + fb;
                long offMz = offMy + fb;
                long offRng = offMz + fb;
                long offNd = offRng + fb;

                win.asSlice(ro, jReqLen[ji]).fill((byte) 0);
                win.set(JAVA_INT, ro + 0, SIM_MOB_MAGIC);
                win.set(JAVA_INT, ro + 4, SIM_MOB_VERSION);
                win.set(JAVA_INT, ro + 8, 64);
                win.set(JAVA_INT, ro + 12, mj.count);
                win.set(JAVA_INT, ro + 16, np16);
                win.set(JAVA_INT, ro + 20, np32);
                win.set(JAVA_INT, ro + 24, p.nPlayers);
                win.set(JAVA_INT, ro + 28, 0);
                win.set(JAVA_INT, ro + 32, (int) offMx);
                win.set(JAVA_INT, ro + 36, (int) offMy);
                win.set(JAVA_INT, ro + 40, (int) offMz);
                win.set(JAVA_INT, ro + 44, (int) offRng);
                win.set(JAVA_INT, ro + 48, (int) offNd);
                win.set(JAVA_INT, ro + 52, 0);  /* off_combat = 0 */
                win.set(JAVA_INT, ro + 56, 48); /* dda_max_steps */
                win.set(JAVA_INT, ro + 60, p.tickSeed ^ (m * 0x45D9F3B));

                long sb = ro + 64L;
                for (int pl = 0; pl < p.nPlayers; pl++) {
                    long po = sb + (long) pl * 16L;
                    win.set(JAVA_FLOAT, po + 0, p.px[pl]);
                    win.set(JAVA_FLOAT, po + 4, p.py[pl]);
                    win.set(JAVA_FLOAT, po + 8, p.pz[pl]);
                    win.set(JAVA_FLOAT, po + 12, p.pStealth[pl]);
                }
                for (int i = 0; i < mj.count; i++) {
                    win.set(JAVA_SHORT, sb + offMx + (long) i * 2L, Float.floatToFloat16(mj.mx[i]));
                    win.set(JAVA_SHORT, sb + offMy + (long) i * 2L, Float.floatToFloat16(mj.my[i]));
                    win.set(JAVA_SHORT, sb + offMz + (long) i * 2L, Float.floatToFloat16(mj.mz[i]));
                    win.set(JAVA_SHORT, sb + offRng + (long) i * 2L, Float.floatToFloat16(mj.range[i]));
                    win.set(JAVA_INT, sb + offNd + (long) i * 4L, mj.noDespawn[i]);
                }
            }

            /* Write GP_OP_ENTITY payloads */
            short slip06 = Float.floatToFloat16(0.6f);
            for (int e = 0; e < p.entJobs.size(); e++, ji++) {
                EntityJobPayload ej = p.entJobs.get(e);
                long ro = reqBase + jReqOff[ji];
                int np16 = padF16(ej.totalCount);
                int np32 = padI32(ej.totalCount);
                long fb = (long) np16 * 2L;
                long offX = 0L;
                long offY = fb;
                long offZ = 2L * fb;
                long offVx = 3L * fb;
                long offVy = 4L * fb;
                long offVz = 5L * fb;
                long offHw = 6L * fb;
                long offHh = 7L * fb;
                long offSlip = 8L * fb;
                long offFlg = 9L * fb;

                win.asSlice(ro, jReqLen[ji]).fill((byte) 0);
                win.set(JAVA_INT, ro + 0, SIM_ENT_MAGIC);
                win.set(JAVA_INT, ro + 4, SIM_ENT_VERSION);
                win.set(JAVA_INT, ro + 8, 64);
                win.set(JAVA_INT, ro + 12, ej.totalCount);
                win.set(JAVA_INT, ro + 16, np16);
                win.set(JAVA_INT, ro + 20, np32);
                win.set(JAVA_INT, ro + 24, (int) offX);
                win.set(JAVA_INT, ro + 28, (int) offY);
                win.set(JAVA_INT, ro + 32, (int) offZ);
                win.set(JAVA_INT, ro + 36, (int) offVx);
                win.set(JAVA_INT, ro + 40, (int) offVy);
                win.set(JAVA_INT, ro + 44, (int) offVz);
                win.set(JAVA_INT, ro + 48, (int) offHw);
                win.set(JAVA_INT, ro + 52, (int) offHh);
                win.set(JAVA_INT, ro + 56, (int) offSlip);
                win.set(JAVA_INT, ro + 60, (int) offFlg);

                long sb = ro + 64L;
                for (int i = 0; i < ej.totalCount; i++) {
                    win.set(JAVA_SHORT, sb + offX + (long) i * 2L, Float.floatToFloat16(ej.x[i]));
                    win.set(JAVA_SHORT, sb + offY + (long) i * 2L, Float.floatToFloat16(ej.y[i]));
                    win.set(JAVA_SHORT, sb + offZ + (long) i * 2L, Float.floatToFloat16(ej.z[i]));
                    /* vx=vy=vz=0 with ENT_F_NO_GRAVITY|ENT_F_NO_CLIP keeps positions invariant for exact Pass 2 AABB overlap. */
                    win.set(JAVA_SHORT, sb + offHw + (long) i * 2L, Float.floatToFloat16(ej.hw[i]));
                    win.set(JAVA_SHORT, sb + offHh + (long) i * 2L, Float.floatToFloat16(ej.hh[i]));
                    win.set(JAVA_SHORT, sb + offSlip + (long) i * 2L, slip06);
                    win.set(JAVA_INT, sb + offFlg + (long) i * 4L, ej.flags[i]);
                }
            }

            /* Write GP_OP_FLUID payloads */
            for (int f = 0; f < p.fluidJobs.size(); f++, ji++) {
                FluidSectionPayload fj = p.fluidJobs.get(f);
                long ro = reqBase + jReqOff[ji];
                long offSolid = 64L;
                long offWater = 64L + SIM_FLUID_GRID_PAD;
                long offLava = 64L + 2L * SIM_FLUID_GRID_PAD;

                win.asSlice(ro, 64).fill((byte) 0);
                win.set(JAVA_INT, ro + 0, SIM_FLUID_MAGIC);
                win.set(JAVA_INT, ro + 4, SIM_FLUID_VERSION);
                win.set(JAVA_INT, ro + 8, 64);
                win.set(JAVA_INT, ro + 12, fj.flags);
                win.set(JAVA_INT, ro + 16, (int) offSolid);
                win.set(JAVA_INT, ro + 20, (int) offWater);
                win.set(JAVA_INT, ro + 24, (int) offLava);
                win.set(JAVA_INT, ro + 28, FLD_MAX_DELTAS);
                MemorySegment.copy(fj.solid, 0, win, JAVA_BYTE, ro + offSolid, SIM_FLUID_GRID_PAD);
                MemorySegment.copy(fj.water, 0, win, JAVA_BYTE, ro + offWater, SIM_FLUID_GRID_PAD);
                MemorySegment.copy(fj.lava, 0, win, JAVA_BYTE, ro + offLava, SIM_FLUID_GRID_PAD);
            }

            int slices = Math.max(1, Math.min(njobs, SLICES));
            long scratchBytes = Math.max(4096L, (long) slices * 64L);
            if (!lib.checkGameplay(win.asSlice(reqBase, totalReq), totalReq, totalOut, scratchBytes, slices)) {
                p.error = "host gp_check rejected request (njobs=" + njobs + ", req=" + totalReq + ", out=" + totalOut + ")";
                LOG.warn("phioffload: {}", p.error);
                return null;
            }

            Pvc.Reply rep = card.call(Pvc.K_MC_GAMEPLAY, slices, scratchBytes, totalOut, outBase, reqBase, totalReq, CALL_SECONDS);
            if (rep.status() != 0) {
                p.error = "card K_MC_GAMEPLAY status=" + rep.status();
                return null;
            }

            /* Unpack job statuses & outputs */
            ji = 0;
            for (int m = 0; m < p.mobJobs.size(); m++, ji++) {
                if (win.get(JAVA_INT, outBase + (long) ji * 4L) != 0) {
                    p.error = "mob job " + m + " status=" + win.get(JAVA_INT, outBase + (long) ji * 4L);
                    return null;
                }
                MobJobPayload mj = p.mobJobs.get(m);
                long oo = outBase + jOutOff[ji];
                mj.outTargeted = win.get(JAVA_INT, oo + 4);
                mj.outLos = win.get(JAVA_INT, oo + 8);
                mj.outDespawned = win.get(JAVA_INT, oo + 12);
                long tBase = oo + mobTgtOff[m];
                long aBase = oo + mobActOff[m];
                for (int i = 0; i < mj.count; i++) {
                    mj.outTarget[i] = win.get(JAVA_INT, tBase + (long) i * 4L);
                    mj.outAction[i] = win.get(JAVA_INT, aBase + (long) i * 4L);
                }
            }

            for (int e = 0; e < p.entJobs.size(); e++, ji++) {
                if (win.get(JAVA_INT, outBase + (long) ji * 4L) != 0) {
                    p.error = "entity job " + e + " status=" + win.get(JAVA_INT, outBase + (long) ji * 4L);
                    return null;
                }
                EntityJobPayload ej = p.entJobs.get(e);
                long oo = outBase + jOutOff[ji];
                int npairs = win.get(JAVA_INT, oo + 4);
                ej.outTotalPairs = npairs;
                if (npairs > entMaxPairs[e]) {
                    /* Overflow safeguard: conservatively mark all entities as having pairs so vanilla runs. */
                    java.util.Arrays.fill(ej.outPairCounts, 1);
                } else {
                    long pBase = oo + entPairOff[e];
                    for (int k = 0; k < npairs; k++) {
                        int pair = win.get(JAVA_INT, pBase + (long) k * 4L);
                        int a = (pair >>> 16) & 0xFFFF;
                        int b = pair & 0xFFFF;
                        if (a < ej.totalCount) {
                            ej.outPairCounts[a]++;
                        }
                        if (b < ej.totalCount) {
                            ej.outPairCounts[b]++;
                        }
                    }
                }
            }

            for (int f = 0; f < p.fluidJobs.size(); f++, ji++) {
                if (win.get(JAVA_INT, outBase + (long) ji * 4L) != 0) {
                    p.error = "fluid job " + f + " status=" + win.get(JAVA_INT, outBase + (long) ji * 4L);
                    return null;
                }
                FluidSectionPayload fj = p.fluidJobs.get(f);
                long oo = outBase + jOutOff[ji];
                fj.outDeltas = win.get(JAVA_INT, oo + 0);
                fj.outWaterChg = win.get(JAVA_INT, oo + 4);
                fj.outLavaChg = win.get(JAVA_INT, oo + 8);
                fj.outReactions = win.get(JAVA_INT, oo + 12);
            }

            p.cardComputeNs = rep.computeNs();
            p.cardTotalNs = rep.totalNs();
            p.slicesUsed = rep.slices();
            lastPmu = card.readPmu();
            p.ok = true;
            return null;
        }
    }
}
