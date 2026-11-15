BEGIN { total = 0; g = 0; modall = 0 }
# World-generation CPU on the worker pool: by stage (outermost marker) and by what the innermost frames do.
/^jdk\.CPUTimeSample/ { n = 0; thread = ""; next }
/eventThread|sampledThread/ { thread = $0; sub(/^[^"]*"/, "", thread); sub(/".*/, "", thread); gsub(/[-# ]*[0-9]+$/, "", thread) }
/line:/ { f = $1; sub(/\(.*/, "", f); fr[++n] = f; next }
/^}/ {
    total++
    mod = 0; for (i = 1; i <= n; i++) if (fr[i] ~ /lasimeri\.phioffload/) { mod = 1; break }
    if (mod) { modt[thread]++; modall++ }
    gen = 0; for (i = 1; i <= n; i++) if (fr[i] ~ /levelgen|NoiseBasedChunkGenerator|ChunkStatusTasks|worldgen/) { gen = 1; break }
    if (!gen) next
    g++
    st = "other generation"
    for (i = n; i >= 1; i--) {
        s = fr[i]
        if (s ~ /NoiseBasedChunkGenerator\.doFill/) { st = "terrain: doFill (density, interpolation, aquifer, blocks)"; break }
        if (s ~ /NoiseBasedChunkGenerator\.buildSurface/) { st = "terrain: buildSurface (material rules)"; break }
        if (s ~ /NoiseBasedChunkGenerator\.generateCarvers|applyCarvers/) { st = "terrain: carvers"; break }
        if (s ~ /createNoiseChunk|NoiseChunk\.<init>|forChunk/) { st = "terrain: noise chunk setup"; break }
        if (s ~ /generateFeatures|applyBiomeDecoration/) { st = "features (trees, ores, plants)"; break }
        if (s ~ /doCreateBiomes|createBiomes|generateBiomes/) { st = "biomes"; break }
        if (s ~ /StructureStart|generateStructure|createStructures|createReferences/) { st = "structures"; break }
        if (s ~ /iterateNoiseColumn|getBaseHeight|getBaseColumn/) { st = "height queries"; break }
    }
    stage[st]++
    w = "other"
    for (i = 1; i <= n && i <= 6 && w == "other"; i++) {
        s = fr[i]
        if (s ~ /lasimeri\.phioffload/) w = "the mod's own code (serve, copy floats)"
        else if (s ~ /synth\.(NoiseStack|PerlinNoise|ImprovedNoise|SimplexNoise|NormalNoise|SmearedPerlin)|PerlinSimplex/) w = "point noise evaluated on the host"
        else if (s ~ /Aquifer/) w = "aquifer (water, lava placement)"
        else if (s ~ /material\.|SurfaceRules|SurfaceSystem|MaterialRule|MaterialSystem/) w = "surface material rules"
        else if (s ~ /InterpolatedFunction|Interpolat|DensityVolume|fillCell|fillSlice/) w = "density interpolation, volume indexing"
        else if (s ~ /Beardifier/) w = "structure beard (terrain under structures)"
        else if (s ~ /densityfunction|DensityFunction|DensitySampler|CubicSpline|Spline/) w = "density program: splines, ops"
        else if (s ~ /Heightmap|LevelChunkSection|PalettedContainer|ProtoChunk|BitStorage/) w = "block storage, heightmaps"
        else if (s ~ /feature\.|placement\.|structure\.|templatesystem|carver\./) w = "features, structures, carvers code"
        else if (s ~ /RandomSource|Xoroshiro|LegacyRandom|BitRandom|PositionalRandom/) w = "random numbers"
        else if (s ~ /Biome|Climate/) w = "biome lookup"
    }
    inner[w]++
}
END {
    printf "CPU-time samples %d; world generation %d (%.1f %%)\n-- generation by stage\n", total, g, 100 * g / (total + (total == 0))
    for (k in stage) printf "%6d %5.1f %% of generation  %4.1f %% of all  %s\n", stage[k], 100 * stage[k] / g, 100 * stage[k] / (total + (total == 0)), k | "sort -rn"
    close("sort -rn")
    print "-- generation by what the innermost 6 frames do"
    for (k in inner) printf "%6d %5.1f %% of generation  %4.1f %% of all  %s\n", inner[k], 100 * inner[k] / g, 100 * inner[k] / (total + (total == 0)), k | "sort -rn"
    close("sort -rn")
    printf "-- samples with the mod's code anywhere in the stack: %d (%.1f %% of all)\n", modall, 100 * modall / (total + (total == 0))
    for (k in modt) printf "%6d  %s\n", modt[k], k | "sort -rn | head -5"
}
