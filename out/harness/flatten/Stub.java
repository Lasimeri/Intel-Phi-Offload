import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.SamplerContext;

/**
 * A sampler that returns a register already computed. The game's own sampler of one node is
 * rebuilt with these in place of its children; when it asks the stub for a volume the stub checks
 * that the volume is the one the program says the input lives on (the flattener's domain), which is
 * how the gate proves the domain derivation against the game's own requests.
 */
public final class Stub implements DensitySampler {
    static long calls;
    static long mismatches;
    static String firstMismatch = "";

    private final float[] reg;
    private final DensityVolume expected;
    private final String what;

    Stub(float[] reg, DensityVolume expected, String what) {
        this.reg = reg;
        this.expected = expected;
        this.what = what;
    }

    @Override
    public void sampleVolume(SamplerContext context, DensityBuffer buffer, DensityVolume volume) {
        calls++;
        if (!volume.equals(expected)) {
            mismatches++;
            if (firstMismatch.isEmpty()) {
                firstMismatch = what + ": asked " + volume + " program says " + expected;
            }
        }
        int n = Math.min(volume.size(), reg.length);
        for (int i = 0; i < n; i++) {
            buffer.set(i, reg[i]);
        }
    }

    @Override
    public float sampleValue(SamplerContext context, int x, int y, int z) {
        throw new UnsupportedOperationException("the gate evaluates volumes only");
    }
}
