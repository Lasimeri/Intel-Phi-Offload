package io.github.lasimeri.phioffload.dp.aquifer;

import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashMap;
import java.util.Map;
import net.minecraft.resources.Identifier;
import net.minecraft.util.RandomSource;
import net.minecraft.util.Mth;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.dimension.DimensionType;
import net.minecraft.world.level.levelgen.Aquifer;
import net.minecraft.world.level.levelgen.NoiseChunk;
import net.minecraft.world.level.levelgen.NoiseGeneratorSettings;
import net.minecraft.world.level.levelgen.PositionalRandomFactory;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.levelgen.densityfunction.DensitySampler;
import net.minecraft.world.level.levelgen.densityfunction.DensitySamplerSet;
import net.minecraft.world.level.levelgen.densityfunction.DensityVolume;
import net.minecraft.world.level.levelgen.densityfunction.ScopedDensityBuffer;

/**
 * Fills the params block of the aquifer kernel (src/card/dp/aquifer.h) from the game's objects of one chunk:
 * the settings, the random state (the aquifer's positional random factory) and the NoiseChunk (the volume and
 * the caching sampler set the aquifer itself reads). Every sampler value is taken by the same call the game
 * makes, at the same point, from the same kind of Bound. The grid, the surface-level cache and the position
 * hash are mirrored from Aquifer$NoiseBasedAquifer's bytecode (decode notes: docs/fronts/aquifer.md).
 *
 * The block it returns is the input of dp_aquifer_prepare (the host stage that turns the samples into fluid
 * statuses) and then of dp_aquifer_chunk. Plain Java, no mixins.
 */
public final class AquiferTables {
    private static final int[][] SURFACE_OFFSETS = {{0, 0}, {-2, -1}, {-1, -1}, {0, -1}, {1, -1}, {-3, 0}, {-2, 0}, {-1, 0}, {1, 0}, {-2, 1}, {-1, 1}, {0, 1}, {1, 1}};
    private static final int LAVA_LEVEL = -54;

    private AquiferTables() {}

    /** The block (little endian, position 0, limit = size, a multiple of 64) and the cell centres the game's random factory gave. */
    public record Built(ByteBuffer block, int[] centers, int cells) {}

    private static int fluidClass(BlockState state) {
        if (state.is(Blocks.WATER)) {
            return 2;
        }
        if (state.is(Blocks.LAVA)) {
            return 3;
        }
        if (state.isAir()) {
            return 1;
        }
        throw new IllegalArgumentException("fluid is neither air, water nor lava: " + state);
    }

    private static int align64(int v) {
        return (v + 63) & ~63;
    }

    private static int gridY(int y) {
        return Math.floorDiv(y, 12);
    }

    private static long privateLong(Object o, String name) {
        try {
            Field f = o.getClass().getDeclaredField(name);
            f.setAccessible(true);
            return f.getLong(o);
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("random factory field " + name + " of " + o.getClass().getName(), e);
        }
    }

    public static Built build(NoiseGeneratorSettings settings, RandomState state, NoiseChunk chunk) {
        DensityVolume vol = chunk.volume();
        int sx = vol.sizeX(), sy = vol.sizeY(), sz = vol.sizeZ();
        boolean aq = settings.aquifers().isPresent();
        int seaLevel = settings.seaLevel();
        int seaType = fluidClass(settings.defaultFluid());
        int ytabOff;
        int cells = 0;
        int minGx = 0, minGy = 0, minGz = 0, gsx = 0, gsy = 0, gsz = 0, skipAbove = 0, kmax = 16;
        int offCells = 0, offBarrier = 0, offP = 0, offIn = 0, offSim = 0, offCx = 0, offCy = 0, offCz = 0, offCl = 0, offCt = 0;
        if (aq) {
            minGx = ((vol.minBlockX() - 5) >> 4);
            int maxGx = ((vol.maxBlockX() - 5) >> 4) + 1;
            gsx = maxGx - minGx + 1;
            minGy = gridY(vol.minBlockY() + 1) - 1;
            int maxGy = gridY(vol.maxBlockY() + 1) + 1;
            gsy = maxGy - minGy + 1;
            minGz = ((vol.minBlockZ() - 5) >> 4);
            int maxGz = ((vol.maxBlockZ() - 5) >> 4) + 1;
            gsz = maxGz - minGz + 1;
            cells = gsx * gsy * gsz;
            int span = sy + 512;
            kmax = (2 * span + 16 + 15) & ~15;
        }
        int pos = AquiferLayout.HEAD;
        if (aq) {
            offCells = pos; pos = align64(pos + cells * AquiferLayout.CELL_SIZE);
            offBarrier = pos; pos = align64(pos + sx * sy * sz * 4);
            int tn = 2 * (2 * kmax + 1);
            offP = pos; pos = align64(pos + tn * 8);
            offIn = pos; pos = align64(pos + tn * 4);
            offSim = pos; pos = align64(pos + 25 * 8);
            offCx = pos; pos = align64(pos + cells * 4);
            offCy = pos; pos = align64(pos + cells * 4);
            offCz = pos; pos = align64(pos + cells * 4);
            offCl = pos; pos = align64(pos + cells * 4);
            offCt = pos; pos = align64(pos + cells * 4);
        }
        ytabOff = pos;
        pos = align64(pos + sy * 4);
        ByteBuffer b = ByteBuffer.allocate(pos).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(AquiferLayout.magic, AquiferLayout.MAGIC);
        b.putInt(AquiferLayout.size, pos);
        b.putInt(AquiferLayout.mode, aq ? 1 : 0);
        b.putInt(AquiferLayout.sx, sx);
        b.putInt(AquiferLayout.sy, sy);
        b.putInt(AquiferLayout.sz, sz);
        b.putInt(AquiferLayout.x0, vol.minBlockX());
        b.putInt(AquiferLayout.y0, vol.minBlockY());
        b.putInt(AquiferLayout.z0, vol.minBlockZ());
        b.putInt(AquiferLayout.sea_level, seaLevel);
        b.putInt(AquiferLayout.sea_type, seaType);
        b.putInt(AquiferLayout.lava_level, LAVA_LEVEL);
        b.putInt(AquiferLayout.way_below_min_y, DimensionType.WAY_BELOW_MIN_Y);
        b.putInt(AquiferLayout.off_ytab, ytabOff);
        b.putInt(AquiferLayout.kmax, kmax);
        if (!aq) {
            return new Built(b, new int[0], 0);
        }
        Aquifer.Config config = settings.aquifers().get();
        DensitySamplerSet samplers = chunk.cachingSamplers();
        DensitySampler.Bound barrier = samplers.get(config.barrierNoise());
        DensitySampler.Bound flood = samplers.get(config.fluidLevelFloodednessNoise());
        DensitySampler.Bound spread = samplers.get(config.fluidLevelSpreadNoise());
        DensitySampler.Bound lava = samplers.get(config.lavaNoise());
        DensitySampler.Bound exclusion = samplers.get(config.exclusion());
        DensitySampler.Bound surface = samplers.get(config.surfaceLevel());
        PositionalRandomFactory factory = state.getOrCreateRandomFactory(Identifier.withDefaultNamespace("aquifer"));
        if (settings.useLegacyRandomSource()) {
            b.putInt(AquiferLayout.rand_mode, 1);
            b.putLong(AquiferLayout.seed_lo, privateLong(factory, "seed"));
        } else {
            b.putInt(AquiferLayout.rand_mode, 0);
            b.putLong(AquiferLayout.seed_lo, privateLong(factory, "seedLo"));
            b.putLong(AquiferLayout.seed_hi, privateLong(factory, "seedHi"));
        }
        b.putInt(AquiferLayout.min_gx, minGx);
        b.putInt(AquiferLayout.min_gy, minGy);
        b.putInt(AquiferLayout.min_gz, minGz);
        b.putInt(AquiferLayout.gsx, gsx);
        b.putInt(AquiferLayout.gsy, gsy);
        b.putInt(AquiferLayout.gsz, gsz);
        b.putInt(AquiferLayout.ncells, cells);
        b.putInt(AquiferLayout.off_cells, offCells);
        b.putInt(AquiferLayout.off_barrier, offBarrier);
        b.putInt(AquiferLayout.off_p, offP);
        b.putInt(AquiferLayout.off_in, offIn);
        b.putInt(AquiferLayout.off_sim, offSim);
        b.putInt(AquiferLayout.off_cx, offCx);
        b.putInt(AquiferLayout.off_cy, offCy);
        b.putInt(AquiferLayout.off_cz, offCz);
        b.putInt(AquiferLayout.off_clevel, offCl);
        b.putInt(AquiferLayout.off_ctype, offCt);


        /* the surface-level cache, as the constructor fills it (maxSurfaceLevel) and as surfaceLevel(x, z) extends it */
        Map<Long, Integer> surfaceCache = new HashMap<>();
        int x0q = ((minGx << 4) + 0) >> 2, z0q = ((minGz << 4) + 0) >> 2;
        int x1q = (((minGx + gsx - 1) << 4) + 9) >> 2, z1q = (((minGz + gsz - 1) << 4) + 9) >> 2;
        /* constructor: maxSurfaceLevel(fromGridX(minGridX, 0), fromGridZ(minGridZ, 0), fromGridX(maxGx, 9), fromGridZ(maxGz, 9)) */
        DensityVolume sv = new DensityVolume(x1q - x0q + 1, 1, z1q - z0q + 1, x0q << 2, 0, z0q << 2, 4, 1, 4);
        int maxSurface = Integer.MIN_VALUE;
        try (ScopedDensityBuffer buf = surface.sampleVolume(sv)) {
            for (int z = 0; z < sv.sizeZ(); z++) {
                for (int x = 0; x < sv.sizeX(); x++) {
                    int v = Mth.floor(buf.get(sv.indexUnchecked(x, 0, z)));
                    surfaceCache.put(pack(sv.blockX(x), sv.blockZ(z)), v);
                    maxSurface = Math.max(maxSurface, v);
                }
            }
        }
        skipAbove = (gridY(maxSurface + 8 + 12) + 1) * 12 + 11 - 1;
        b.putInt(AquiferLayout.skip_above_y, skipAbove);

        /* The barrier noise: the game reads it by sampleValue(x, y, z) at the block, lazily, and never above skipSamplingAboveY (the decision returns
         * before it). The table holds the volume form from the volume's lowest block up to skipSamplingAboveY (the noise at a point does not depend on the
         * volume it is sampled in: gate, barrier table against sampleValue); the rows above stay 0.0 and are never read by the kernel. */
        int top = Math.max(0, Math.min(sy, skipAbove - vol.minBlockY() + 1));
        if (top > 0) {
            DensityVolume bv = new DensityVolume(sx, top, sz, vol.minBlockX(), vol.minBlockY(), vol.minBlockZ());
            try (ScopedDensityBuffer buf = barrier.sampleVolume(bv)) {
                for (int zx = 0; zx < sx * sz; zx++) {
                    int from = zx * top, to = offBarrier + 4 * zx * sy;
                    for (int y = 0; y < top; y++) {
                        b.putFloat(to + 4 * y, buf.get(from + y));
                    }
                }
            }
        }

        int[] centers = new int[cells * 3];
        for (int gy = 0; gy < gsy; gy++) {
            for (int gz = 0; gz < gsz; gz++) {
                for (int gx = 0; gx < gsx; gx++) {
                    int idx = (gy * gsz + gz) * gsx + gx;
                    int agx = minGx + gx, agy = minGy + gy, agz = minGz + gz;
                    RandomSource r = factory.at(agx, agy, agz);
                    int cx = (agx << 4) + r.nextInt(10);
                    int cy = agy * 12 + r.nextInt(9);
                    int cz = (agz << 4) + r.nextInt(10);
                    centers[idx * 3] = cx;
                    centers[idx * 3 + 1] = cy;
                    centers[idx * 3 + 2] = cz;
                    int o = offCells + idx * AquiferLayout.CELL_SIZE;
                    b.putFloat(o + AquiferLayout.CELL_excl, exclusion.sampleValue(cx, cy, cz));
                    b.putFloat(o + AquiferLayout.CELL_flood, flood.sampleValue(cx, cy, cz));
                    b.putFloat(o + AquiferLayout.CELL_spread, spread.sampleValue(Math.floorDiv(cx, 16), Math.floorDiv(cy, 40), Math.floorDiv(cz, 16)));
                    b.putFloat(o + AquiferLayout.CELL_lava, lava.sampleValue(Math.floorDiv(cx, 64), Math.floorDiv(cy, 40), Math.floorDiv(cz, 64)));
                    for (int k = 0; k < SURFACE_OFFSETS.length; k++) {
                        int bx = cx + (SURFACE_OFFSETS[k][0] << 4), bz = cz + (SURFACE_OFFSETS[k][1] << 4);
                        int qx = (bx >> 2) << 2, qz = (bz >> 2) << 2;
                        Integer cached = surfaceCache.get(pack(qx, qz));
                        int v;
                        if (cached == null) {
                            v = Mth.floor(surface.sampleValue(qx, 0, qz));
                            surfaceCache.put(pack(qx, qz), v);
                        } else {
                            v = cached;
                        }
                        b.putInt(o + AquiferLayout.CELL_surf + 4 * k, v);
                    }
                }
            }
        }

        /* the pressure tables: Java's own double division, so the kernel never divides */
        int n = 2 * kmax + 1;
        for (int br = 0; br < 2; br++) {
            for (int i = 0; i < n; i++) {
                int kv = i - kmax;
                double v = (double) kv / 2.0;
                double p;
                if (br == 0) {
                    p = v > 0.0 ? v / 1.5 : v / 2.5;
                } else {
                    p = v > 0.0 ? v / 3.0 : v / 10.0;
                }
                b.putDouble(offP + 8 * (br * n + i), p);
                b.putInt(offIn + 4 * (br * n + i), (p < -2.0 || p > 2.0) ? 0 : -1);
            }
        }
        for (int i = 0; i < 25; i++) {
            b.putDouble(offSim + 8 * i, 1.0 - (double) i / 25.0);
        }
        b.position(0);
        return new Built(b, centers, cells);
    }

    private static long pack(int x, int z) {
        return (x & 0xFFFFFFFFL) | ((z & 0xFFFFFFFFL) << 32);
    }
}
