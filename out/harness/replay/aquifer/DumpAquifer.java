import io.github.lasimeri.phioffload.dp.aquifer.AquiferTables;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.SymbolLookup;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensityFunction;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;

/**
 * Writes out/harness/replay/aquifer/cases.bin: for every preset a spread of chunks (the aquifer gate's own chunkList, its own game()
 * walk in doFill's order over the game's NoiseChunk) with the game's byte for every block (class and fluid-update flag), and the
 * PREPARED params block the kernel reads (AquiferTables.build, then dp_aquifer_prepare from the host build: the card never runs prepare,
 * it receives the block with the cell arrays already written). Of the chunks of a preset the ones with the most fluid-update flags and
 * non-default liquid blocks are kept, since a chunk with no water or lava would not exercise the decision.
 * Kernel 1: dp_aquifer_chunk(params, density, out). Args: output path, libaquifer_prep.so, [chunks examined a preset=40] [kept a preset=4] [seed].
 */
@SuppressWarnings("restricted")
public final class DumpAquifer {
    record Pick(int score, int[] pos, byte[] block, float[] dens, byte[] game) {}

    static byte[] blockOf(MemorySegment seg, int size) {
        return seg.asSlice(0, size).toArray(ValueLayout.JAVA_BYTE);
    }

    public static void main(String[] args) throws Throwable {
        Boot.lookup();
        Linker linker = Linker.nativeLinker();
        SymbolLookup lib = SymbolLookup.libraryLookup(Path.of(args[1]), Arena.global());
        MethodHandle hPrepare = linker.downcallHandle(lib.find("dp_aquifer_prepare").orElseThrow(), FunctionDescriptor.of(ValueLayout.JAVA_INT, ValueLayout.ADDRESS));
        MethodHandle hChunk = linker.downcallHandle(lib.find("dp_aquifer_chunk").orElseThrow(),
            FunctionDescriptor.ofVoid(ValueLayout.ADDRESS, ValueLayout.ADDRESS, ValueLayout.ADDRESS));
        int examine = args.length > 2 ? Integer.parseInt(args[2]) : 40;
        int keep = args.length > 3 ? Integer.parseInt(args[3]) : 4;
        long seed = args.length > 4 ? Long.parseLong(args[4]) : 20261115L;
        String[] names = {"overworld", "large_biomes", "amplified", "nether", "end", "caves", "floating_islands"};
        List<ResourceKey<NoiseGeneratorSettings>> keys = List.of(NoiseGeneratorSettings.OVERWORLD, NoiseGeneratorSettings.LARGE_BIOMES, NoiseGeneratorSettings.AMPLIFIED,
            NoiseGeneratorSettings.NETHER, NoiseGeneratorSettings.END, NoiseGeneratorSettings.CAVES, NoiseGeneratorSettings.FLOATING_ISLANDS);
        List<int[]> chunks = Gate.chunkList(examine);
        try (ReplayFile file = new ReplayFile(args[0], 4)) {
            for (int k = 0; k < names.length; k++) {
                NoiseGeneratorSettings settings = Boot.settings(keys.get(k));
                RandomState state = Boot.randomState(settings, seed);
                DensityFunction density = settings.noiseRouter().finalDensity();
                boolean aq = settings.aquifers().isPresent();
                List<Pick> picks = new ArrayList<>();
                long[] other = new long[1];
                for (int[] c : chunks) {
                    try (NoiseChunk chunk = Boot.noiseChunk(settings, state, c[0], c[1]); Arena arena = Arena.ofConfined()) {
                        DensityVolume vol = chunk.volume();
                        float[] d = Boot.sample(state, density, vol);
                        byte[] g = Gate.game(chunk, d, 0, other);
                        AquiferTables.Built built = AquiferTables.build(settings, state, chunk);
                        MemorySegment params = arena.allocate(built.block().limit(), 64);
                        for (int i = 0; i < built.block().limit(); i++) {
                            params.set(ValueLayout.JAVA_BYTE, i, built.block().get(i));
                        }
                        if ((int) hPrepare.invoke(params) != 0) {
                            throw new IllegalStateException("prepare failed for " + names[k] + " chunk " + c[0] + " " + c[1]);
                        }
                        int score = 0;
                        for (int i = 0; i < d.length; i++) {
                            if ((g[i] & 0x80) != 0 || (!(d[i] > 0.0f) && (g[i] & 3) == 0)) {
                                score++;
                            }
                        }
                        // the host kernel on the same block: a self-check of the dump, the case file must not hold a chunk the host kernel disagrees on
                        MemorySegment dens = arena.allocate(((d.length + 15) & ~15) * 4L, 64);
                        for (int i = 0; i < d.length; i++) {
                            dens.set(ValueLayout.JAVA_FLOAT, 4L * i, d[i]);
                        }
                        MemorySegment out = arena.allocate((d.length + 63L) & ~63L, 64);
                        hChunk.invoke(params, dens, out);
                        int wrong = 0;
                        for (int i = 0; i < d.length; i++) {
                            wrong += out.get(ValueLayout.JAVA_BYTE, i) != g[i] ? 1 : 0;
                        }
                        if (wrong != 0) {
                            throw new IllegalStateException("host kernel differs from the game on " + names[k] + " chunk " + c[0] + " " + c[1] + ": " + wrong);
                        }
                        picks.add(new Pick(score, c, blockOf(params, built.block().limit()), d, g));
                        if (picks.size() > keep + 1) {
                            picks.sort((a, b) -> Integer.compare(b.score, a.score));
                            picks.remove(picks.size() - 1);
                        }
                    }
                }
                picks.sort((a, b) -> Integer.compare(b.score, a.score));
                int take = aq ? Math.min(keep, picks.size()) : Math.min(2, picks.size());
                for (int i = 0; i < take; i++) {
                    Pick p = picks.get(i);
                    int n = p.dens.length, npad = (n + 15) & ~15;
                    float[] dens = java.util.Arrays.copyOf(p.dens, npad);
                    file.add(new ReplayFile.Case(1).params(p.block).inFloats(dens).outBytes(p.game, (n + 63) & ~63, ReplayFile.CMP_BYTES));
                    Boot.out(String.format("%-17s aquifer=%-5s chunk %d %d score %d, params block %d bytes, %d blocks", names[k], aq, p.pos[0], p.pos[1], p.score, p.block.length, n));
                }
            }
            Boot.out("DumpAquifer: " + file.cases() + " cases, " + file.bytes() + " bytes");
        }
        System.exit(0);
    }
}
