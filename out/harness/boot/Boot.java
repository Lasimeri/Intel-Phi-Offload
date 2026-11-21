import java.lang.reflect.Method;
import net.minecraft.SharedConstants;
import net.minecraft.core.HolderLookup;
import net.minecraft.core.registries.Registries;
import net.minecraft.data.registries.VanillaRegistries;
import net.minecraft.resources.ResourceKey;
import net.minecraft.server.Bootstrap;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.Beardifier;
import net.minecraft.world.level.levelgen.NoiseBasedChunkGenerator;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.blending.Blender;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * The game's world generation classes without a world, a server or a mod loader: the shared base of
 * every gate that compares new code with the game's own. One JVM, the game's jar and its libraries
 * on the class path (out/harness/classpath.txt), nothing else.
 *
 * What it gives: the built-in registries (lookup), a generator preset's settings, a RandomState for
 * a seed (the object that owns the noises and compiles density functions into samplers), the
 * volume of a chunk, a density function evaluated over a volume by the game's own sampler, and a
 * NoiseChunk (the per-chunk object of the terrain stage, with its aquifer) built the way
 * NoiseBasedChunkGenerator builds it, with no structures and no blending.
 *
 * Rules for a gate built on it: call Boot.lookup() before touching ANY game class (a static
 * initializer of the game that runs before the bootstrap throws "Not bootstrapped"); print with
 * Boot.out (after the bootstrap System.out goes through the game's logger); run the JVM from a scratch
 * directory of your own, because the game creates a logs folder in the working directory.
 *
 * What it does not give (not driven headless here): a chunk object (ProtoChunk), biomes, the
 * surface stage. main() is the proof that the rest works: per preset it evaluates finalDensity over
 * two chunk volumes, prints a checksum of the floats, repeats the evaluation and requires the same
 * bits, and asks the aquifer for the substance of every block of one chunk.
 */
public final class Boot {
    private static HolderLookup.Provider lookup;

    private Boot() {}

    /** The built-in registries of the game (worldgen included). Boots the game's static state once. */
    public static synchronized HolderLookup.Provider lookup() {
        if (lookup == null) {
            SharedConstants.tryDetectVersion();
            Bootstrap.bootStrap();
            lookup = VanillaRegistries.createWorldLookup();
        }
        return lookup;
    }

    /** The settings of a generator preset: NoiseGeneratorSettings.OVERWORLD, NETHER, END, AMPLIFIED, LARGE_BIOMES, CAVES, FLOATING_ISLANDS. */
    public static NoiseGeneratorSettings settings(ResourceKey<NoiseGeneratorSettings> key) {
        return lookup().lookupOrThrow(Registries.NOISE_SETTINGS).getOrThrow(key).value();
    }

    public static RandomState randomState(NoiseGeneratorSettings settings, long seed) {
        return RandomState.create(lookup().lookupOrThrow(Registries.NOISE), seed, settings);
    }

    /** The block volume of one chunk, step 1: what doFill asks finalDensity for. */
    public static DensityVolume chunkVolume(NoiseGeneratorSettings settings, int chunkX, int chunkZ) {
        return new DensityVolume(16, settings.noiseSettings().height(), 16, chunkX * 16, settings.noiseSettings().minY(), chunkZ * 16);
    }

    /** The game's compiled sampler of a density function, without caches and without a context (no structures, no blending). */
    public static DensitySampler sampler(RandomState state, DensityFunction function) {
        return state.getSampler(function);
    }

    /** A density function over a volume, by the game's own code. Index order: DensityVolume.indexUnchecked(x, y, z) = y + (x + z * sizeX) * sizeY. */
    public static float[] sample(RandomState state, DensityFunction function, DensityVolume volume) {
        DensityBuffer buffer = DensityBuffer.createUnpooled(volume.size());
        sampler(state, function).bind(SamplerContext.EMPTY_UNCACHED).sampleVolume(buffer, volume);
        float[] out = new float[volume.size()];
        for (int i = 0; i < out.length; i++) {
            out[i] = buffer.get(i);
        }
        return out;
    }

    /** The terrain stage's per-chunk object, as createNoiseChunk builds it but with no structures (Beardifier.EMPTY) and no blending. Close it. */
    public static NoiseChunk noiseChunk(NoiseGeneratorSettings settings, RandomState state, int chunkX, int chunkZ) throws ReflectiveOperationException {
        Method picker = NoiseBasedChunkGenerator.class.getDeclaredMethod("createFluidPicker", NoiseGeneratorSettings.class);
        picker.setAccessible(true);
        Aquifer.FluidPicker fluids = (Aquifer.FluidPicker) picker.invoke(null, settings);
        return new NoiseChunk(state, Beardifier.EMPTY, settings, fluids, Blender.empty(), chunkVolume(settings, chunkX, chunkZ));
    }

    /** A line on the real standard output: after the bootstrap the game routes System.out through its logger. */
    public static void out(String line) {
        Bootstrap.realStdoutPrintln(line);
    }

    private static long checksum(float[] values) {
        long h = 0xcbf29ce484222325L;
        for (float v : values) {
            h = (h ^ Float.floatToRawIntBits(v)) * 0x100000001b3L;
        }
        return h;
    }

    public static void main(String[] args) throws Exception {
        lookup(); // first: touching any game class before the bootstrap fails with "Not bootstrapped"
        long seed = args.length > 0 ? Long.parseLong(args[0]) : 20261115L;
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        java.util.List<ResourceKey<NoiseGeneratorSettings>> keys = java.util.List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES,
            NoiseGeneratorSettings.AMPLIFIED, NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES,
            NoiseGeneratorSettings.FLOATING_ISLANDS);
        int bad = 0;
        for (int k = 0; k < names.length; k++) {
            NoiseGeneratorSettings settings = settings(keys.get(k));
            RandomState state = randomState(settings, seed);
            DensityFunction density = settings.noiseRouter().finalDensity();
            long points = 0;
            long sum = 0;
            long t0 = System.nanoTime();
            for (int c = 0; c < 2; c++) {
                DensityVolume volume = chunkVolume(settings, 3 + 40 * c, -7 - 11 * c);
                float[] first = sample(state, density, volume);
                float[] again = sample(state, density, volume);
                points += first.length;
                sum ^= checksum(first);
                bad += checksum(first) == checksum(again) ? 0 : 1;
            }
            double ms = (System.nanoTime() - t0) / 1e6;
            long solid = 0;
            long fluidOrAir = 0;
            try (NoiseChunk chunk = noiseChunk(settings, state, 3, -7)) {
                DensityVolume volume = chunk.volume();
                float[] d = sample(state, density, volume);
                Aquifer aquifer = chunk.aquifer();
                for (int z = 0; z < volume.sizeZ(); z++) {
                    for (int x = 0; x < volume.sizeX(); x++) {
                        for (int y = 0; y < volume.sizeY(); y++) {
                            BlockState s = aquifer.computeSubstance(volume.blockX(x), volume.blockY(y), volume.blockZ(z), d[volume.indexUnchecked(x, y, z)]);
                            if (s == null) {
                                solid++;
                            } else {
                                fluidOrAir++;
                            }
                        }
                    }
                }
            }
            out(String.format("%-17s height %3d minY %4d: finalDensity over 2 chunks, %d floats, checksum %016x, %.1f ms for 4 evaluations; "
                + "aquifer over 1 chunk: default block %d, air or fluid %d", names[k], settings.noiseSettings().height(), settings.noiseSettings().minY(),
                points, sum, ms, solid, fluidOrAir));
        }
        out(bad == 0 ? "Boot: PASS (every repeated evaluation gave the same bits)" : "Boot: FAIL, " + bad + " evaluations differed from their repeat");
        System.exit(bad == 0 ? 0 : 1);
    }
}
