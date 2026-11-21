package io.github.lasimeri.phioffload.dp.surface;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.DoubleSupplier;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Holder;
import net.minecraft.core.HolderLookup;
import net.minecraft.core.HolderSet;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.Identifier;
import net.minecraft.resources.ResourceKey;
import net.minecraft.util.Mth;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.BiomeManager;
import net.minecraft.world.level.biome.BiomeResolver;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.dimension.DimensionType;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.PositionalRandomFactory;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.WorldGenerationContext;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.material.MaterialRuleContext;
import net.minecraft.world.level.levelgen.material.MaterialSystem;
import net.minecraft.world.level.levelgen.material.condition.AbovePreliminarySurfaceCondition;
import net.minecraft.world.level.levelgen.material.condition.BiomeCondition;
import net.minecraft.world.level.levelgen.material.condition.HoleCondition;
import net.minecraft.world.level.levelgen.material.condition.MaterialCondition;
import net.minecraft.world.level.levelgen.material.condition.NoiseThresholdCondition;
import net.minecraft.world.level.levelgen.material.condition.NotCondition;
import net.minecraft.world.level.levelgen.material.condition.SteepCondition;
import net.minecraft.world.level.levelgen.material.condition.StoneDepthCondition;
import net.minecraft.world.level.levelgen.material.condition.VerticalGradientCondition;
import net.minecraft.world.level.levelgen.material.condition.WaterCondition;
import net.minecraft.world.level.levelgen.material.condition.YCondition;
import net.minecraft.world.level.levelgen.material.rule.BandlandsRule;
import net.minecraft.world.level.levelgen.material.rule.BlockRule;
import net.minecraft.world.level.levelgen.material.rule.ConditionRule;
import net.minecraft.world.level.levelgen.material.rule.MaterialRule;
import net.minecraft.world.level.levelgen.material.rule.OreVeinRule;
import net.minecraft.world.level.levelgen.material.rule.SequenceRule;
import net.minecraft.world.level.levelgen.placement.CaveSurface;
import net.minecraft.world.level.levelgen.synth.Noise;

/**
 * Fills the two blocks of src/card/dp/surface.h from the game's own objects: PARAMS (the flattened rule tree and the constants of one
 * generator preset and seed) once, and CHUNK (everything the game's MaterialRuleContext computes from noise or the climate) per chunk.
 * Every number in a table is produced by calling the game's code (noise samplers, Mth.map, the density samplers, the biome resolver);
 * the only arithmetic done here is the conversion of a float or double comparison into an integer threshold, shown at each place.
 * Plain Java, no mixins. Not for the card: this is the host side of the design (see docs/fronts/surface.md).
 */
public final class SurfaceTables {
    private final HolderLookup.Provider lookup;
    private final NoiseGeneratorSettings settings;
    private final RandomState state;
    private final WorldGenerationContext wgc;
    private final BiomeManager biomeManager;
    private final MaterialSystem system;
    private final int minY;
    private final int height;
    private final int seaLevel;
    private final Map<ResourceKey<Biome>, Integer> biomeIndex = new HashMap<>();
    private final List<int[]> nodes = new ArrayList<>();
    private final List<int[]> sets = new ArrayList<>();
    private final Map<String, Integer> setIds = new HashMap<>();
    private final List<Integer> secRanges = new ArrayList<>();
    private final List<Object[]> n2 = new ArrayList<>(); // {key, min, max}
    private final List<Object[]> n3 = new ArrayList<>();
    private final List<int[]> vgrads = new ArrayList<>();      // true_at, false_at, fact, (thr_off patched at write)
    private final List<Object[]> veins = new ArrayList<>();    // {OreVeinRule, fact}
    private final List<long[]> factories = new ArrayList<>();
    private final Map<String, Integer> factoryIds = new HashMap<>();
    private final byte[] params;
    private final int sulfur;

    public final int biomes;

    private static final Field F_LO, F_HI, F_SEED;
    private static final Field F_BANDS, F_BAND_NOISE, F_BSURF, F_BPIL, F_BROOF, F_ISURF, F_IPIL, F_IROOF, F_NOISE_RANDOM;
    private static final Method M_UPDATE_XZ, M_UPDATE_Y;
    private static final Constructor<MaterialRuleContext> CTX;

    static {
        try {
            Class<?> fc = Class.forName("net.minecraft.world.level.levelgen.XoroshiroRandomSource$XoroshiroPositionalRandomFactory");
            F_LO = fc.getDeclaredField("seedLo");
            F_HI = fc.getDeclaredField("seedHi");
            F_SEED = BiomeManager.class.getDeclaredField("biomeZoomSeed");
            F_BANDS = MaterialSystem.class.getDeclaredField("clayBands");
            F_BAND_NOISE = MaterialSystem.class.getDeclaredField("clayBandsOffsetNoise");
            F_BSURF = MaterialSystem.class.getDeclaredField("badlandsSurfaceNoise");
            F_BPIL = MaterialSystem.class.getDeclaredField("badlandsPillarNoise");
            F_BROOF = MaterialSystem.class.getDeclaredField("badlandsPillarRoofNoise");
            F_ISURF = MaterialSystem.class.getDeclaredField("icebergSurfaceNoise");
            F_IPIL = MaterialSystem.class.getDeclaredField("icebergPillarNoise");
            F_IROOF = MaterialSystem.class.getDeclaredField("icebergPillarRoofNoise");
            F_NOISE_RANDOM = MaterialSystem.class.getDeclaredField("noiseRandom");
            for (Field f : new Field[] {F_LO, F_HI, F_SEED, F_BANDS, F_BAND_NOISE, F_BSURF, F_BPIL, F_BROOF, F_ISURF, F_IPIL, F_IROOF, F_NOISE_RANDOM}) {
                f.setAccessible(true);
            }
            M_UPDATE_XZ = MaterialRuleContext.class.getDeclaredMethod("updateXZ", int.class, int.class, int.class, int.class);
            M_UPDATE_Y = MaterialRuleContext.class.getDeclaredMethod("updateY", int.class, int.class, int.class, int.class);
            M_UPDATE_XZ.setAccessible(true);
            M_UPDATE_Y.setAccessible(true);
            CTX = MaterialRuleContext.class.getDeclaredConstructor(MaterialSystem.class, RandomState.class, DensityVolume.class,
                net.minecraft.world.level.levelgen.densityfunction.DensitySamplerSet.class, java.util.function.Function.class,
                WorldGenerationContext.class, Set.class);
            CTX.setAccessible(true);
        } catch (ReflectiveOperationException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    public SurfaceTables(HolderLookup.Provider lookup, NoiseGeneratorSettings settings, RandomState state, WorldGenerationContext wgc, BiomeManager biomeManager)
        throws ReflectiveOperationException {
        this.lookup = lookup;
        this.settings = settings;
        this.state = state;
        this.wgc = wgc;
        this.biomeManager = biomeManager;
        this.system = state.surfaceSystem();
        this.minY = settings.noiseSettings().minY();
        this.height = settings.noiseSettings().height();
        this.seaLevel = settings.seaLevel();
        int[] n = {0};
        lookup.lookupOrThrow(Registries.BIOME).listElements().forEach(h -> biomeIndex.put(h.key(), n[0]++));
        biomes = n[0];
        if (biomes > 128) throw new IllegalStateException("more than 128 biomes");
        ResourceKey<Biome> sk = ResourceKey.create(Registries.BIOME, Identifier.withDefaultNamespace("sulfur_caves"));
        sulfur = biomeIndex.getOrDefault(sk, -1);
        factory("noise"); // index 0: MaterialSystem.noiseRandom
        flatten(settings.materialRule().value());
        params = writeParams();
    }

    public byte[] params() { return params; }
    public int nodeCount() { return nodes.size(); }
    public int n2d() { return n2.size(); }
    public int n3d() { return n3.size(); }
    public int veinCount() { return veins.size(); }
    public int biomeId(ResourceKey<Biome> k) { return biomeIndex.getOrDefault(k, -1); }
    public int biomeOf(Holder<Biome> h) { return biomeIndex.get(h.unwrapKey().orElseThrow()); }

    // ------------------------------------------------------------------ the program
    private int factory(String name) throws ReflectiveOperationException {
        Integer have = factoryIds.get(name);
        if (have != null) return have;
        PositionalRandomFactory f = name.equals("noise") ? (PositionalRandomFactory) F_NOISE_RANDOM.get(system) : state.getOrCreateRandomFactory(Identifier.parse(name));
        if (!F_LO.getDeclaringClass().isInstance(f)) throw new IllegalStateException("not a Xoroshiro positional factory: " + f.getClass());
        factories.add(new long[] {F_LO.getLong(f), F_HI.getLong(f)});
        factoryIds.put(name, factories.size() - 1);
        return factories.size() - 1;
    }

    private int add(int op, int a, int b, int c, int d) {
        nodes.add(new int[] {op, a, b, c, d, 1});
        return nodes.size() - 1;
    }

    private void close(int idx) { nodes.get(idx)[5] = nodes.size() - idx; }

    private int setOf(HolderSet<Biome> hs) {
        int[] mask = new int[4];
        hs.stream().forEach(h -> {
            int i = biomeIndex.get(h.unwrapKey().orElseThrow());
            mask[i >> 5] |= 1 << (i & 31);
        });
        String key = java.util.Arrays.toString(mask);
        Integer have = setIds.get(key);
        if (have != null) return have;
        sets.add(mask);
        setIds.put(key, sets.size() - 1);
        return sets.size() - 1;
    }

    private void flatten(MaterialRule r) throws ReflectiveOperationException {
        if (r instanceof MaterialRule.HolderHolder h) {
            flatten(h.holder().value());
        } else if (r instanceof SequenceRule s) {
            int i = add(DPS.R_SEQ, s.sequence().size(), 0, 0, 0);
            for (MaterialRule c : s.sequence()) flatten(c);
            close(i);
        } else if (r instanceof ConditionRule c) {
            int i = add(DPS.R_COND, 0, 0, 0, 0);
            cond(c.ifTrue());
            flatten(c.thenRun());
            close(i);
        } else if (r instanceof BlockRule b) {
            add(DPS.R_BLOCK, Block.BLOCK_STATE_REGISTRY.getId(b.resultState()), 0, 0, 0);
        } else if (r == BandlandsRule.INSTANCE) {
            add(DPS.R_BANDS, 0, 0, 0, 0);
        } else if (r instanceof OreVeinRule o) {
            veins.add(new Object[] {o, factory("minecraft:ore")});
            add(DPS.R_VEIN, veins.size() - 1, 0, 0, 0);
        } else {
            throw new UnsupportedOperationException("rule " + r.getClass());
        }
    }

    private void cond(MaterialCondition c) throws ReflectiveOperationException {
        if (c instanceof MaterialCondition.HolderHolder h) {
            cond(h.holder().value());
        } else if (c instanceof NotCondition n) {
            int i = add(DPS.K_NOT, 0, 0, 0, 0);
            cond(n.target());
            close(i);
        } else if (c instanceof BiomeCondition b) {
            add(DPS.K_BIOME, setOf(b.biomes()), 0, 0, 0);
        } else if (c instanceof HoleCondition) {
            add(DPS.K_HOLE, 0, 0, 0, 0);
        } else if (c instanceof SteepCondition) {
            add(DPS.K_STEEP, 0, 0, 0, 0);
        } else if (c instanceof AbovePreliminarySurfaceCondition) {
            add(DPS.K_ABOVE, 0, 0, 0, 0);
        } else if (c instanceof StoneDepthCondition s) {
            int range = s.secondaryDepthRange();
            int tab = -1;
            if (range != 0) {
                tab = secRanges.indexOf(range);
                if (tab < 0) { secRanges.add(range); tab = secRanges.size() - 1; }
            }
            add(DPS.K_STONE, s.offset(), s.addSurfaceDepth() ? 1 : 0, tab, s.surfaceType() == CaveSurface.CEILING ? 1 : 0);
        } else if (c instanceof WaterCondition w) {
            add(DPS.K_WATER, w.offset(), w.surfaceDepthMultiplier(), w.addStoneDepth() ? 1 : 0, 0);
        } else if (c instanceof YCondition y) {
            add(DPS.K_Y, y.anchor().resolveY(wgc), y.surfaceDepthMultiplier(), y.addStoneDepth() ? 1 : 0, 0);
        } else if (c instanceof VerticalGradientCondition g) {
            vgrads.add(new int[] {g.trueAtAndBelow().resolveY(wgc), g.falseAtAndAbove().resolveY(wgc), factory(g.randomName().toString()), 0});
            add(DPS.K_VGRAD, vgrads.size() - 1, 0, 0, 0);
        } else if (c instanceof NoiseThresholdCondition t) {
            if (t.is3d()) { n3.add(new Object[] {t.noise(), t.minThreshold(), t.maxThreshold()}); add(DPS.K_N3, n3.size() - 1, 0, 0, 0); }
            else { n2.add(new Object[] {t.noise(), t.minThreshold(), t.maxThreshold()}); add(DPS.K_N2, n2.size() - 1, 0, 0, 0); }
        } else {
            throw new UnsupportedOperationException("condition " + c.getClass());
        }
    }

    /** The slot, op and table names of surface.h, by their generated values (SurfaceLayout). */
    private static final class DPS {
        static final int R_SEQ = SurfaceLayout.R_SEQ, R_COND = SurfaceLayout.R_COND, R_BLOCK = SurfaceLayout.R_BLOCK, R_BANDS = SurfaceLayout.R_BANDS, R_VEIN = SurfaceLayout.R_VEIN;
        static final int K_NOT = SurfaceLayout.K_NOT, K_BIOME = SurfaceLayout.K_BIOME, K_HOLE = SurfaceLayout.K_HOLE, K_STEEP = SurfaceLayout.K_STEEP,
            K_ABOVE = SurfaceLayout.K_ABOVE, K_STONE = SurfaceLayout.K_STONE, K_WATER = SurfaceLayout.K_WATER, K_Y = SurfaceLayout.K_Y,
            K_VGRAD = SurfaceLayout.K_VGRAD, K_N2 = SurfaceLayout.K_N2, K_N3 = SurfaceLayout.K_N3;
    }

    // ------------------------------------------------------------------ PARAMS
    private static ByteBuffer buf(int cap) { return ByteBuffer.allocate(cap).order(ByteOrder.LITTLE_ENDIAN); }

    private static int align(ByteBuffer b) {
        int p = (b.position() + 63) & ~63;
        b.position(p);
        return p;
    }

    private byte[] writeParams() throws ReflectiveOperationException {
        int nstates = Block.BLOCK_STATE_REGISTRY.size();
        if (nstates > 65536) throw new IllegalStateException("state ids do not fit 16 bits");
        ByteBuffer b = buf(1 << 20);
        b.position(SurfaceLayout.P_SLOTS * 4);
        int classesOff = align(b);
        for (int id = 0; id < nstates; id++) {
            BlockState s = Block.BLOCK_STATE_REGISTRY.byId(id);
            int f = 0;
            if (s.isAir()) f |= 1;
            if (!s.getFluidState().isEmpty()) f |= 2;
            if (s.is(settings.defaultBlock().getBlock())) f |= 4;
            if (s.is(Blocks.WATER)) f |= 8;
            b.put((byte) f);
        }
        int nodesOff = align(b);
        for (int[] n : nodes) for (int v : n) b.putInt(v);
        int setsOff = align(b);
        for (int[] m : sets) for (int v : m) b.putInt(v);
        int factOff = align(b);
        for (long[] f : factories) { b.putLong(f[0]); b.putLong(f[1]); }
        int bandsOff = align(b);
        BlockState[] bands = (BlockState[]) F_BANDS.get(system);
        for (BlockState s : bands) b.putInt(Block.BLOCK_STATE_REGISTRY.getId(s));
        int fidOff = align(b);
        for (int m = 0; m < 1024; m++) b.putLong(Double.doubleToRawLongBits(((double) m / 1024.0 - 0.5) * 0.9));
        int fracOff = align(b);
        for (int f = 0; f < 4; f++) b.putLong(Double.doubleToRawLongBits((double) f / 4.0));
        for (int f = 0; f < 4; f++) b.putLong(Double.doubleToRawLongBits((double) f / 4.0 - 1.0));
        int vgOff = align(b);
        int[] thrOffs = new int[vgrads.size()];
        int tp = vgOff + vgrads.size() * 16;
        for (int i = 0; i < vgrads.size(); i++) {
            int[] g = vgrads.get(i);
            tp = (tp + 63) & ~63;
            thrOffs[i] = tp;
            tp += (g[1] - g[0]) * 4;
        }
        b.position(vgOff);
        for (int i = 0; i < vgrads.size(); i++) { int[] g = vgrads.get(i); b.putInt(g[0]); b.putInt(g[1]); b.putInt(g[2]); b.putInt(thrOffs[i]); }
        for (int i = 0; i < vgrads.size(); i++) {
            int[] g = vgrads.get(i);
            b.position(thrOffs[i]);
            for (int k = 0; k < g[1] - g[0]; k++) {
                int y = g[0] + k + 1; // thr[y - true_at - 1]
                double p = Mth.map((double) y, (double) g[0], (double) g[1], 1.0, 0.0);
                // nextFloat() < p  <=>  k24 * 2^-24 < p  <=>  k24 < ceil(p * 2^24)  (the scale is exact in double)
                b.putInt((int) Math.ceil(p * 16777216.0));
            }
        }
        b.position(tp);
        int veinOff = align(b);
        for (Object[] v : veins) {
            OreVeinRule o = (OreVeinRule) v[0];
            b.putInt(Block.BLOCK_STATE_REGISTRY.getId(o.oreBlock()));
            b.putInt(Block.BLOCK_STATE_REGISTRY.getId(o.rawOreBlock()));
            b.putInt(Block.BLOCK_STATE_REGISTRY.getId(o.fillerBlock()));
            b.putInt((int) Math.ceil((double) o.rawOreChance() * 16777216.0));
            b.putInt((Integer) v[1]);
        }
        int end = align(b);
        byte[] out = new byte[end];
        System.arraycopy(b.array(), 0, out, 0, end);
        ByteBuffer h = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(SurfaceLayout.P_MAGIC * 4, SurfaceLayout.MAGIC_P);
        h.putInt(SurfaceLayout.P_MINY * 4, minY);
        h.putInt(SurfaceLayout.P_HEIGHT * 4, height);
        h.putInt(SurfaceLayout.P_SEALEVEL * 4, seaLevel);
        h.putInt(SurfaceLayout.P_NSTATES * 4, nstates);
        h.putInt(SurfaceLayout.P_CLASSES_OFF * 4, classesOff);
        h.putInt(SurfaceLayout.P_NNODES * 4, nodes.size());
        h.putInt(SurfaceLayout.P_NODES_OFF * 4, nodesOff);
        h.putInt(SurfaceLayout.P_NBIOMES * 4, biomes);
        h.putInt(SurfaceLayout.P_NSETS * 4, sets.size());
        h.putInt(SurfaceLayout.P_SETS_OFF * 4, setsOff);
        h.putInt(SurfaceLayout.P_ERODED * 4, biomeId(Biomes.ERODED_BADLANDS));
        h.putInt(SurfaceLayout.P_FROZEN * 4, biomeId(Biomes.FROZEN_OCEAN));
        h.putInt(SurfaceLayout.P_DEEP_FROZEN * 4, biomeId(Biomes.DEEP_FROZEN_OCEAN));
        h.putInt(SurfaceLayout.P_NSEC * 4, secRanges.size());
        h.putInt(SurfaceLayout.P_NVG * 4, vgrads.size());
        h.putInt(SurfaceLayout.P_VG_OFF * 4, vgOff);
        h.putInt(SurfaceLayout.P_NVEIN * 4, veins.size());
        h.putInt(SurfaceLayout.P_VEIN_OFF * 4, veinOff);
        h.putInt(SurfaceLayout.P_NFACT * 4, factories.size());
        h.putInt(SurfaceLayout.P_FACT_OFF * 4, factOff);
        h.putInt(SurfaceLayout.P_NBANDS * 4, bands.length);
        h.putInt(SurfaceLayout.P_BANDS_OFF * 4, bandsOff);
        h.putInt(SurfaceLayout.P_N2D * 4, n2.size());
        h.putInt(SurfaceLayout.P_N3D * 4, n3.size());
        long zs = F_SEED.getLong(biomeManager);
        h.putInt(SurfaceLayout.P_ZSEED_LO * 4, (int) zs);
        h.putInt(SurfaceLayout.P_ZSEED_HI * 4, (int) (zs >>> 32));
        h.putInt(SurfaceLayout.P_FIDDLE_OFF * 4, fidOff);
        h.putInt(SurfaceLayout.P_FRAC_OFF * 4, fracOff);
        h.putInt(SurfaceLayout.P_DEFAULT_ID * 4, Block.BLOCK_STATE_REGISTRY.getId(settings.defaultBlock()));
        h.putInt(SurfaceLayout.P_AIR_ID * 4, Block.BLOCK_STATE_REGISTRY.getId(Blocks.AIR.defaultBlockState()));
        h.putInt(SurfaceLayout.P_SNOW_ID * 4, Block.BLOCK_STATE_REGISTRY.getId(Blocks.SNOW_BLOCK.defaultBlockState()));
        h.putInt(SurfaceLayout.P_ICE_ID * 4, Block.BLOCK_STATE_REGISTRY.getId(Blocks.PACKED_ICE.defaultBlockState()));
        h.putInt(SurfaceLayout.P_WAY_BELOW * 4, DimensionType.WAY_BELOW_MIN_Y);
        h.putInt(SurfaceLayout.P_NOISE_FACT * 4, 0);
        return out;
    }

    // ------------------------------------------------------------------ CHUNK
    /** What chunk() leaves behind besides the blob: counters for the report. */
    public static final class Info {
        public int hmGame[] = new int[256];
        public int columnsEroded, columnsFrozen;
        public boolean has3d;
        public long veinPointSamples;
        public long nsGrid, nsColumns, nsThreeD, nsVeins, nsAssemble;
    }

    private int resolveBiomeId(BiomeResolver r, int qx, int qy, int qz) { return biomeOf(r.getNoiseBiome(qx, qy, qz)); }

    private static int roundDensityThr(float d) {
        // nextFloat() > d  <=>  k24 > floor(d * 2^24) for d > 0; a NaN or non-positive density is "no vein" (-1)
        if (!(d > 0.0f)) return -1;
        double t = Math.floor((double) d * 16777216.0);
        return (int) Math.min(t, 33554432.0);
    }

    private static int roundRichThr(float rich) {
        // nextFloat() < rich  <=>  k24 < ceil(rich * 2^24); NaN and negative give 0 (never)
        if (!(rich > 0.0f)) return 0;
        double t = Math.ceil((double) rich * 16777216.0);
        return (int) Math.min(t, 33554432.0);
    }

    /** Builds the CHUNK block for a chunk that has just been through doFill, before the game's buildSurface runs on it. */
    public byte[] chunk(ChunkAccess chunk, NoiseChunk noise, BiomeResolver resolver, Set<Holder<Biome>> possible, Info info) throws ReflectiveOperationException {
        final int cx0 = chunk.getPos().getMinBlockX();
        final int cz0 = chunk.getPos().getMinBlockZ();
        // the volume the game gives its context: up to the top of the highest filled section
        DensityVolume nv = noise.volume();
        int topY = chunk.getSectionYFromSectionIndex(chunk.getHighestFilledSectionIndex()) * 16 + 15;
        DensityVolume expected = new DensityVolume(nv.sizeX(), Math.max(topY - nv.minBlockY() + 1, 1), nv.sizeZ(), nv.minBlockX(), nv.minBlockY(), nv.minBlockZ());
        MaterialRuleContext ctx = CTX.newInstance(system, state, expected, noise.cachingSamplers(), (java.util.function.Function<BlockPos, Holder<Biome>>) biomeManager::getBiome, wgc, possible);
        int[] hm = new int[256];
        for (int z = 0; z < 16; z++) for (int x = 0; x < 16; x++) hm[z * 16 + x] = chunk.getHeight(Heightmap.Types.WORLD_SURFACE_WG, x, z) + 1;
        System.arraycopy(hm, 0, info.hmGame, 0, 256);

        long tA = System.nanoTime();
        // biome grid
        int qx0 = (cx0 - 2) >> 2, qz0 = (cz0 - 2) >> 2, qy0 = (minY - 2) >> 2;
        int qy1 = ((minY + height - 1 + 1 - 2) >> 2) + 1;
        int nqx = (((cx0 + 15 - 2) >> 2) + 1) - qx0 + 1, nqz = (((cz0 + 15 - 2) >> 2) + 1) - qz0 + 1, nqy = qy1 - qy0 + 1;
        byte[] grid = new byte[nqx * nqy * nqz];
        boolean sulfurSeen = false;
        for (int qz = 0; qz < nqz; qz++) for (int qx = 0; qx < nqx; qx++) for (int qy = 0; qy < nqy; qy++) {
            int id = resolveBiomeId(resolver, qx0 + qx, qy0 + qy, qz0 + qz);
            grid[(qz * nqx + qx) * nqy + qy] = (byte) id;
            sulfurSeen |= id == sulfur;
        }

        long tB = System.nanoTime();
        // per column tables from the game's context
        int[] depth = new int[256], minSurf = new int[256], band = new int[256];
        int[][] sec = new int[secRanges.size()][256];
        byte[][] t2 = new byte[n2.size()][256];
        Map<ResourceKey<?>, DoubleSupplier> samplers = new HashMap<>();
        for (Object[] n : n2) samplers.computeIfAbsent((ResourceKey<?>) n[0], k -> ctx.getNoiseSampler(castKey(k), false));
        int[] ext = new int[256 * 3];
        byte[] melt = new byte[256];
        Noise bandNoise = (Noise) F_BAND_NOISE.get(system);
        Noise bs = (Noise) F_BSURF.get(system), bp = (Noise) F_BPIL.get(system), br = (Noise) F_BROOF.get(system);
        Noise is = (Noise) F_ISURF.get(system), ip = (Noise) F_IPIL.get(system), ir = (Noise) F_IROOF.get(system);
        int eroded = biomeId(Biomes.ERODED_BADLANDS), frozen = biomeId(Biomes.FROZEN_OCEAN), deep = biomeId(Biomes.DEEP_FROZEN_OCEAN);
        info.columnsEroded = 0;
        info.columnsFrozen = 0;
        for (int zl = 0; zl < 16; zl++) for (int xl = 0; xl < 16; xl++) {
            int col = zl * 16 + xl, x = cx0 + xl, z = cz0 + zl;
            M_UPDATE_XZ.invoke(ctx, x, z, 0, 0);
            depth[col] = ctx.surfaceDepth();
            double s2 = ctx.getSurfaceSecondary();
            for (int i = 0; i < secRanges.size(); i++) sec[i][col] = (int) Mth.map(s2, -1.0, 1.0, 0.0, (double) secRanges.get(i));
            minSurf[col] = ctx.getMinSurfaceLevel();
            for (int i = 0; i < n2.size(); i++) {
                double v = samplers.get(n2.get(i)[0]).getAsDouble();
                double lo = (Double) n2.get(i)[1], hi = (Double) n2.get(i)[2];
                t2[i][col] = (byte) (v >= lo && v <= hi ? 1 : 0); // dcmpl / dcmpg: a NaN gives false
            }
            band[col] = Math.round(bandNoise.get((double) x, 0.0, (double) z) * 4.0f);
            int cb = biomeOf(biomeManager.getBiome(x, hm[col], z));
            if (cb == eroded) {
                ext[col * 3] = Float.floatToRawIntBits(bs.get((double) x, 0.0, (double) z));
                ext[col * 3 + 1] = Float.floatToRawIntBits(bp.get((double) x * 0.2, 0.0, (double) z * 0.2));
                ext[col * 3 + 2] = Float.floatToRawIntBits(br.get((double) x * 0.75, 0.0, (double) z * 0.75));
                info.columnsEroded++;
            } else if (cb == frozen || cb == deep) {
                ext[col * 3] = Float.floatToRawIntBits(is.get((double) x, 0.0, (double) z));
                ext[col * 3 + 1] = Float.floatToRawIntBits(ip.get((double) x * 1.28, 0.0, (double) z * 1.28));
                ext[col * 3 + 2] = Float.floatToRawIntBits(ir.get((double) x * 1.17, 0.0, (double) z * 1.17));
                melt[col] = (byte) (biomeManager.getBiome(x, hm[col], z).value().shouldMeltFrozenOceanIcebergSlightly(new BlockPos(x, seaLevel, z), seaLevel) ? 1 : 0);
                info.columnsFrozen++;
            }
        }

        long tC = System.nanoTime();
        // 3D noise, only when a sulfur cave quart is in the grid
        byte[][] t3 = null;
        info.has3d = false;
        if (!n3.isEmpty() && sulfurSeen) {
            info.has3d = true;
            t3 = new byte[n3.size()][256 * height];
            Map<ResourceKey<?>, DoubleSupplier> s3 = new HashMap<>();
            for (Object[] n : n3) s3.computeIfAbsent((ResourceKey<?>) n[0], k -> ctx.getNoiseSampler(castKey(k), true));
            for (int zl = 0; zl < 16; zl++) for (int xl = 0; xl < 16; xl++) {
                int col = zl * 16 + xl;
                M_UPDATE_XZ.invoke(ctx, cx0 + xl, cz0 + zl, 0, 0);
                for (int yr = 0; yr < height; yr++) {
                    M_UPDATE_Y.invoke(ctx, 1, 1, Integer.MIN_VALUE, minY + yr);
                    for (int i = 0; i < n3.size(); i++) {
                        double v = s3.get(n3.get(i)[0]).getAsDouble();
                        double lo = (Double) n3.get(i)[1], hi = (Double) n3.get(i)[2];
                        t3[i][col * height + yr] = (byte) (v >= lo && v <= hi ? 1 : 0);
                    }
                }
            }
        }

        long tD = System.nanoTime();
        // ore vein volumes: the game's own samplers over the game's own volume
        int vol = expected.sizeY(); // rows inside the game's volume: sampled as a volume, as the game does
        // Rows above it are only reached when the eroded badlands extension has put solid blocks above the highest filled section
        // (the extension reaches y 165 at most: 64 + min(2.5 v^2, 24 + 75)); the game then samples such a point on its own (indexOfBlock == -1).
        int vh = info.columnsEroded > 0 ? Math.min(height, Math.max(vol, 240)) : vol;
        int[][] vein = new int[veins.size()][2 * 256 * vh];
        info.veinPointSamples = 0;
        for (int k = 0; k < veins.size(); k++) {
            OreVeinRule o = (OreVeinRule) veins.get(k)[0];
            DensitySampler.Bound bd = noise.cachingSamplers().get(o.density());
            DensitySampler.Bound br2 = noise.cachingSamplers().get(o.richness());
            DensitySampler.Bound bg = noise.cachingSamplers().get(o.fillerGap());
            DensityBuffer d = DensityBuffer.createUnpooled(expected.size());
            DensityBuffer r = DensityBuffer.createUnpooled(expected.size());
            bd.sampleVolume(d, expected);
            br2.sampleVolume(r, expected);
            for (int zl = 0; zl < 16; zl++) for (int xl = 0; xl < 16; xl++) {
                int col = zl * 16 + xl;
                for (int yr = 0; yr < vh; yr++) {
                    int idx = yr < vol ? expected.indexOfBlock(cx0 + xl, minY + yr, cz0 + zl) : -1;
                    int dt = roundDensityThr(idx >= 0 ? d.get(idx) : bd.sampleValue(cx0 + xl, minY + yr, cz0 + zl));
                    int rt = 0;
                    if (dt >= 0) {
                        rt = roundRichThr(idx >= 0 ? r.get(idx) : br2.sampleValue(cx0 + xl, minY + yr, cz0 + zl));
                        if (rt > 0) { // the filler gap is sampled at the point, as the game does (getDensitiesInChunk(.., false))
                            float gap = bg.sampleValue(cx0 + xl, minY + yr, cz0 + zl);
                            info.veinPointSamples++;
                            if (!(gap < 0.0f)) rt = 0;
                        }
                    }
                    vein[k][col * vh + yr] = dt;
                    vein[k][256 * vh + col * vh + yr] = rt;
                }
            }
        }

        long tE = System.nanoTime();
        // assemble
        ByteBuffer b = buf(1 << 22);
        b.position(SurfaceLayout.C_SLOTS * 4);
        int biomesOff = align(b); b.put(grid);
        int depthOff = align(b); for (int v : depth) b.putInt(v);
        int minSurfOff = align(b); for (int v : minSurf) b.putInt(v);
        int secOff = align(b); for (int[] t : sec) for (int v : t) b.putInt(v);
        int n2Off = align(b); for (byte[] t : t2) b.put(t);
        int n3Off = 0;
        if (t3 != null) { n3Off = align(b); for (byte[] t : t3) b.put(t); }
        int bandOff = align(b); for (int v : band) b.putInt(v);
        int extOff = align(b); for (int v : ext) b.putInt(v);
        int meltOff = align(b); b.put(melt);
        int veinOff = align(b); for (int[] t : vein) for (int v : t) b.putInt(v);
        int hmOff = align(b); for (int v : hm) b.putInt(v);
        int end = align(b);
        byte[] out = new byte[end];
        System.arraycopy(b.array(), 0, out, 0, end);
        ByteBuffer h = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN);
        h.putInt(SurfaceLayout.C_MAGIC * 4, SurfaceLayout.MAGIC_C);
        h.putInt(SurfaceLayout.C_X0 * 4, cx0);
        h.putInt(SurfaceLayout.C_Z0 * 4, cz0);
        h.putInt(SurfaceLayout.C_QX0 * 4, qx0);
        h.putInt(SurfaceLayout.C_QZ0 * 4, qz0);
        h.putInt(SurfaceLayout.C_QY0 * 4, qy0);
        h.putInt(SurfaceLayout.C_NQX * 4, nqx);
        h.putInt(SurfaceLayout.C_NQY * 4, nqy);
        h.putInt(SurfaceLayout.C_NQZ * 4, nqz);
        h.putInt(SurfaceLayout.C_BIOMES_OFF * 4, biomesOff);
        h.putInt(SurfaceLayout.C_DEPTH_OFF * 4, depthOff);
        h.putInt(SurfaceLayout.C_MINSURF_OFF * 4, minSurfOff);
        h.putInt(SurfaceLayout.C_SEC_OFF * 4, secOff);
        h.putInt(SurfaceLayout.C_N2D_OFF * 4, n2Off);
        h.putInt(SurfaceLayout.C_N3D_OFF * 4, n3Off);
        h.putInt(SurfaceLayout.C_BAND_OFF * 4, bandOff);
        h.putInt(SurfaceLayout.C_EXT_OFF * 4, extOff);
        h.putInt(SurfaceLayout.C_MELT_OFF * 4, meltOff);
        h.putInt(SurfaceLayout.C_VEIN_H * 4, vh);
        h.putInt(SurfaceLayout.C_VEIN_OFF * 4, veinOff);
        h.putInt(SurfaceLayout.C_HM_OFF * 4, hmOff);
        info.nsGrid = tB - tA; info.nsColumns = tC - tB; info.nsThreeD = tD - tC; info.nsVeins = tE - tD; info.nsAssemble = System.nanoTime() - tE;
        return out;
    }

    @SuppressWarnings("unchecked")
    private static <T> ResourceKey<net.minecraft.world.level.levelgen.synth.NormalNoise> castKey(ResourceKey<?> k) {
        return (ResourceKey<net.minecraft.world.level.levelgen.synth.NormalNoise>) k;
    }
}
