import java.lang.reflect.Method;
import java.util.Map;
import java.util.Set;
import net.minecraft.core.Holder;
import net.minecraft.core.HolderLookup;
import net.minecraft.core.IdMapper;
import net.minecraft.core.registries.Registries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.LevelHeightAccessor;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.BiomeManager;
import net.minecraft.world.level.biome.BiomeResolver;
import net.minecraft.world.level.biome.BiomeSource;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.biome.MultiNoiseBiomeSource;
import net.minecraft.world.level.biome.MultiNoiseBiomeSourceParameterList;
import net.minecraft.world.level.biome.MultiNoiseBiomeSourceParameterLists;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.PalettedContainerFactory;
import net.minecraft.world.level.chunk.ProtoChunk;
import net.minecraft.world.level.chunk.Strategy;
import net.minecraft.world.level.chunk.UpgradeData;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.material.rule.MaterialRule;

/**
 * The game's real terrain + surface stages on a real ProtoChunk, without a server: a generator, a RandomState, a biome source and a
 * BiomeManager the way ChunkMap builds them, and the private doFill and buildSurface of NoiseBasedChunkGenerator by reflection.
 * Everything here calls the game's own code; the only thing built by hand is the glue (the paletted-container factory and the
 * identity map of the biomes).
 */
public final class SurfaceHarness {
    public final long seed;
    public final HolderLookup.Provider lookup;
    public final NoiseGeneratorSettings settings;
    public final Holder<NoiseGeneratorSettings> settingsHolder;
    public final RandomState state;
    public final BiomeSource source;
    public final NoiseBasedChunkGenerator generator;
    public final BiomeResolver resolver;
    public final BiomeManager biomeManager;
    public final PalettedContainerFactory factory;
    public final Set<Holder<Biome>> possible;
    public final MaterialRule rule;
    public final LevelHeightAccessor accessor;
    private final Method doFill;
    private final Method createBiomes;
    private final Method buildSurface;

    @SuppressWarnings({"unchecked", "rawtypes"})
    public SurfaceHarness(long seed, ResourceKey<NoiseGeneratorSettings> key) throws ReflectiveOperationException {
        this.seed = seed;
        lookup = Boot.lookup();
        settingsHolder = lookup.lookupOrThrow(Registries.NOISE_SETTINGS).getOrThrow(key);
        settings = settingsHolder.value();
        state = Boot.randomState(settings, seed);
        Holder<MultiNoiseBiomeSourceParameterList> preset = lookup.lookupOrThrow(Registries.MULTI_NOISE_BIOME_SOURCE_PARAMETER_LIST)
            .getOrThrow(MultiNoiseBiomeSourceParameterLists.OVERWORLD);
        source = MultiNoiseBiomeSource.createFromPreset(preset);
        generator = new NoiseBasedChunkGenerator(source, settingsHolder);
        IdMapper<Holder<Biome>> ids = new IdMapper<>();
        lookup.lookupOrThrow(Registries.BIOME).listElements().forEach(h -> ids.add((Holder<Biome>) (Holder) h));
        Holder<Biome> plains = lookup.lookupOrThrow(Registries.BIOME).getOrThrow(Biomes.PLAINS);
        factory = new PalettedContainerFactory(Strategy.createForBlockStates(Block.BLOCK_STATE_REGISTRY), net.minecraft.world.level.block.Blocks.AIR.defaultBlockState(), null,
            Strategy.createForBiomes(ids), plains, null);
        createBiomes = net.minecraft.world.level.chunk.ChunkGenerator.class.getDeclaredMethod("doCreateBiomes", net.minecraft.world.level.levelgen.blending.Blender.class, RandomState.class, ChunkAccess.class);
        createBiomes.setAccessible(true);
        accessor = LevelHeightAccessor.create(settings.noiseSettings().minY(), settings.noiseSettings().height());
        resolver = new StoredBiomes();
        biomeManager = new BiomeManager(resolver, BiomeManager.obfuscateSeed(seed));
        possible = source.possibleBiomes();
        rule = settings.materialRule().value();
        doFill = NoiseBasedChunkGenerator.class.getDeclaredMethod("doFill", NoiseChunk.class, ChunkAccess.class);
        doFill.setAccessible(true);
        buildSurface = NoiseBasedChunkGenerator.class.getDeclaredMethod("buildSurface", ChunkAccess.class, NoiseChunk.class, RandomState.class,
            BiomeManager.class, Set.class, MaterialRule.class);
        buildSurface.setAccessible(true);
    }

    /**
     * The biomes the surface stage reads: the ones the game stores in its chunks. A chunk is given its biomes by the game's own
     * ChunkGenerator.doCreateBiomes (the biome stage), kept in a small least-recently-used map; BiomeManager reads quart cells of the 3 x 3
     * chunks around the one being built through it, as a WorldGenRegion does. (The bare climate resolver BiomeSource.createUncachedResolver
     * answers differently on a second call for the same cell: its samplers keep state, so it cannot stand for stored biomes.)
     */
    private final class StoredBiomes implements BiomeResolver {
        private final java.util.LinkedHashMap<Long, ProtoChunk> map = new java.util.LinkedHashMap<>(64, 0.75f, true) {
            @Override protected boolean removeEldestEntry(Map.Entry<Long, ProtoChunk> e) { return size() > 96; }
        };
        @Override public Holder<Biome> getNoiseBiome(int qx, int qy, int qz) {
            long key = ((long) (qx >> 2) << 32) ^ ((qz >> 2) & 0xffffffffL);
            ProtoChunk c = map.get(key);
            if (c == null) {
                c = new ProtoChunk(new ChunkPos(qx >> 2, qz >> 2), UpgradeData.EMPTY, accessor, factory, null);
                try {
                    createBiomes.invoke(generator, net.minecraft.world.level.levelgen.blending.Blender.empty(), state, c);
                } catch (ReflectiveOperationException e) {
                    throw new IllegalStateException(e);
                }
                c.setPersistedStatus(net.minecraft.world.level.chunk.status.ChunkStatus.BIOMES);
                map.put(key, c);
            }
            return c.getNoiseBiome(qx, qy, qz);
        }
    }

    public int minY() { return settings.noiseSettings().minY(); }
    public int height() { return settings.noiseSettings().height(); }

    /** A chunk after the terrain fill (aquifer substance, block storage, heightmaps), before the surface stage; the noise chunk stays open for the surface stage. */
    public static final class Fresh implements AutoCloseable {
        public final ProtoChunk chunk;
        public final NoiseChunk noise;
        Fresh(ProtoChunk c, NoiseChunk n) { chunk = c; noise = n; }
        @Override public void close() { noise.close(); }
    }

    public Fresh fill(int cx, int cz) throws ReflectiveOperationException {
        ProtoChunk chunk = new ProtoChunk(new ChunkPos(cx, cz), UpgradeData.EMPTY, accessor, factory, null);
        chunk.setPersistedStatus(net.minecraft.world.level.chunk.status.ChunkStatus.BIOMES);
        NoiseChunk noise = Boot.noiseChunk(settings, state, cx, cz);
        doFill.invoke(generator, noise, chunk);
        return new Fresh(chunk, noise);
    }

    /** The game's own private NoiseBasedChunkGenerator.buildSurface. */
    public void surface(Fresh f) throws ReflectiveOperationException {
        buildSurface.invoke(generator, f.chunk, f.noise, state, biomeManager, possible, rule);
    }

    /** Every block state id of the chunk, index (z * 16 + x) * height + (y - minY). */
    public int[] snapshot(ChunkAccess chunk) {
        int h = height();
        int minY = minY();
        int[] out = new int[16 * 16 * h];
        net.minecraft.core.BlockPos.MutableBlockPos p = new net.minecraft.core.BlockPos.MutableBlockPos();
        int x0 = chunk.getPos().getMinBlockX();
        int z0 = chunk.getPos().getMinBlockZ();
        for (int z = 0; z < 16; z++) {
            for (int x = 0; x < 16; x++) {
                for (int y = 0; y < h; y++) {
                    BlockState s = chunk.getBlockState(p.set(x0 + x, minY + y, z0 + z));
                    out[(z * 16 + x) * h + y] = Block.BLOCK_STATE_REGISTRY.getId(s);
                }
            }
        }
        return out;
    }

    public int[] heightmap(ChunkAccess chunk) {
        int[] hm = new int[256];
        for (int z = 0; z < 16; z++) {
            for (int x = 0; x < 16; x++) {
                hm[z * 16 + x] = chunk.getHeight(Heightmap.Types.WORLD_SURFACE_WG, x, z) + 1;
            }
        }
        return hm;
    }

    public static void main(String[] a) throws Exception {
        Boot.lookup();
        long t0 = System.nanoTime();
        SurfaceHarness h = new SurfaceHarness(20261115L, NoiseGeneratorSettings.OVERWORLD);
        Boot.out(String.format("harness built in %.0f ms", (System.nanoTime() - t0) / 1e6));
        int[][] spots = {{0, 0}, {40, -7}, {-33, 90}};
        for (int[] s : spots) {
            long t1 = System.nanoTime();
            try (Fresh f = h.fill(s[0], s[1])) {
                int[] before = h.snapshot(f.chunk);
                int[] hmBefore = h.heightmap(f.chunk);
                long t2 = System.nanoTime();
                h.surface(f);
                int[] after = h.snapshot(f.chunk);
                int[] hmAfter = h.heightmap(f.chunk);
                long t3 = System.nanoTime();
                int diff = 0, hdiff = 0;
                for (int i = 0; i < before.length; i++) diff += before[i] != after[i] ? 1 : 0;
                for (int i = 0; i < 256; i++) hdiff += hmBefore[i] != hmAfter[i] ? 1 : 0;
                Boot.out(String.format("chunk (%d,%d): fill %.1f ms, surface %.1f ms, blocks changed by buildSurface %d of %d, heightmap columns changed %d, centre biome %s",
                    s[0], s[1], (t2 - t1) / 1e6, (t3 - t2) / 1e6, diff, before.length, hdiff,
                    h.biomeManager.getBiome(new net.minecraft.core.BlockPos(s[0] * 16 + 8, 64, s[1] * 16 + 8)).unwrapKey().get().identifier()));
            }
        }
        System.exit(0);
    }
}
