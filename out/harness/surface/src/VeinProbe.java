import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import net.minecraft.core.Holder;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.levelgen.WorldGenerationContext;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.densityfunction.DensityBuffer;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensitySamplerSet;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.material.MaterialRuleContext;
import net.minecraft.world.level.levelgen.material.MaterialSystem;
import net.minecraft.world.level.levelgen.material.rule.OreVeinRule;
import net.minecraft.world.level.levelgen.material.rule.RuleEvaluator;
import net.minecraft.world.level.levelgen.material.rule.MaterialRule;
import net.minecraft.world.level.levelgen.material.rule.SequenceRule;
import net.minecraft.world.level.levelgen.RandomState;

/** Debug aid: the game's compiled OreVeinRule evaluator versus the volume/point tables, on one chunk. args: seed cx cz */
public class VeinProbe {
    static OreVeinRule find(MaterialRule r, int n, int[] seen) {
        if (r instanceof MaterialRule.HolderHolder h) return find(h.holder().value(), n, seen);
        if (r instanceof SequenceRule s) { for (MaterialRule c : s.sequence()) { OreVeinRule o = find(c, n, seen); if (o != null) return o; } return null; }
        if (r instanceof OreVeinRule o) { if (seen[0]++ == n) return o; }
        return null;
    }
    public static void main(String[] a) throws Exception {
        Boot.lookup();
        long seed = Long.parseLong(a[0]);
        int cx = Integer.parseInt(a[1]), cz = Integer.parseInt(a[2]);
        SurfaceHarness h = new SurfaceHarness(seed, NoiseGeneratorSettings.OVERWORLD);
        WorldGenerationContext wgc = new WorldGenerationContext(h.generator, h.accessor);
        try (SurfaceHarness.Fresh f = h.fill(cx, cz)) {
            DensityVolume nv = f.noise.volume();
            int topY = f.chunk.getSectionYFromSectionIndex(f.chunk.getHighestFilledSectionIndex()) * 16 + 15;
            DensityVolume exp = new DensityVolume(nv.sizeX(), Math.max(topY - nv.minBlockY() + 1, 1), nv.sizeZ(), nv.minBlockX(), nv.minBlockY(), nv.minBlockZ());
            Constructor<MaterialRuleContext> k = MaterialRuleContext.class.getDeclaredConstructor(MaterialSystem.class, RandomState.class, DensityVolume.class, DensitySamplerSet.class, java.util.function.Function.class, WorldGenerationContext.class, java.util.Set.class);
            k.setAccessible(true);
            Method uxz = MaterialRuleContext.class.getDeclaredMethod("updateXZ", int.class, int.class, int.class, int.class); uxz.setAccessible(true);
            Method uy = MaterialRuleContext.class.getDeclaredMethod("updateY", int.class, int.class, int.class, int.class); uy.setAccessible(true);
            MaterialRuleContext ctx = k.newInstance(h.state.surfaceSystem(), h.state, exp, f.noise.cachingSamplers(), (java.util.function.Function<net.minecraft.core.BlockPos, Holder<Biome>>) h.biomeManager::getBiome, wgc, h.possible);
            for (int vi = 0; vi < 2; vi++) {
                OreVeinRule o = find(h.rule, vi, new int[] {0});
                RuleEvaluator ev = o.compile(ctx);
                DensitySampler.Bound bd = f.noise.cachingSamplers().get(o.density()), br = f.noise.cachingSamplers().get(o.richness()), bg = f.noise.cachingSamplers().get(o.fillerGap());
                DensityBuffer d = DensityBuffer.createUnpooled(exp.size()), r = DensityBuffer.createUnpooled(exp.size());
                bd.sampleVolume(d, exp); br.sampleVolume(r, exp);
                long nonnull = 0, dtNeg = 0, mism = 0, volPointDiffD = 0, volPointDiffR = 0, shown = 0;
                for (int z = 0; z < 16; z++) for (int x = 0; x < 16; x++) {
                    uxz.invoke(ctx, cx * 16 + x, cz * 16 + z, 0, 0);
                    for (int yr = 0; yr < exp.sizeY(); yr++) {
                        int y = h.minY() + yr, bx = cx * 16 + x, bz = cz * 16 + z;
                        uy.invoke(ctx, 1, 1, Integer.MIN_VALUE, y);
                        BlockState s = ev.tryApply(bx, y, bz);
                        int idx = exp.indexOfBlock(bx, y, bz);
                        float dv = d.get(idx), rv = r.get(idx);
                        float dp = bd.sampleValue(bx, y, bz), rp = br.sampleValue(bx, y, bz);
                        if (Float.floatToRawIntBits(dv) != Float.floatToRawIntBits(dp)) volPointDiffD++;
                        if (Float.floatToRawIntBits(rv) != Float.floatToRawIntBits(rp)) volPointDiffR++;
                        boolean dneg = !(dv > 0.0f);
                        if (s != null) nonnull++;
                        if (dneg) dtNeg++;
                        if ((s != null) && dneg) { mism++; if (shown++ < 5) Boot.out(String.format("vein %d: game answers %s at (%d,%d,%d) but density volume %s point %s", vi, s, bx, y, bz, dv, dp)); }
                    }
                }
                Boot.out(String.format("vein %d chunk (%d,%d): rows %d, game non-null %d, volume density <= 0 %d, game non-null where volume density <= 0: %d, volume != point bits: density %d richness %d", vi, cx, cz, exp.sizeY(), nonnull, dtNeg, mism, volPointDiffD, volPointDiffR));
            }
        }
        System.exit(0);
    }
}
