# CPU-time samples by thread group and by what the stack is doing (first matching class of work, outermost meaning first)
/^jdk\.CPUTimeSample/ { n = 0; thread = ""; next }
/eventThread|sampledThread/ { thread = $0; sub(/^[^"]*"/, "", thread); sub(/".*/, "", thread); gsub(/[-# ]*[0-9]+$/, "", thread) }
/line:/ { f = $1; sub(/\(.*/, "", f); fr[++n] = f; next }
/^}/ {
    total++; t[thread]++
    w = "other"
    for (i = 1; i <= n && w == "other"; i++) {
        s = fr[i]
        if (s ~ /SerializableChunkData|ChunkSerializer|RegionFile|IOWorker|NbtIo|NbtAccounter|CompoundTag|ListTag|zip\.Inflater|lz4|PalettedContainer.*(unpack|read)|ChunkStorage/) w = "load from disk: read, inflate, NBT, palettes"
        else if (s ~ /sodium.*(compile|ChunkBuild|mesh|render\.chunk)|ChunkBuilderMeshingTask|BlockRenderer|ModelBlockRenderer|iris.*(vertex|Vertex)/) w = "client: Sodium chunk meshing"
        else if (s ~ /LightEngine|lighting\.|ThreadedLevelLightEngine|SkyLight|BlockLight/) w = "light"
        else if (s ~ /ClientboundLevelChunk|ChunkBiomeContainer|LevelChunkSection\.(write|read)|FriendlyByteBuf|PlayerChunkSender|ChunkHolder.*broadcast|Connection\./) w = "chunk packets: build, send, read"
        else if (s ~ /ServerLevel\.tick|ServerChunkCache\.tick|tickChunk|NaturalSpawner|Entity.*tick|EntityTickList|PersistentEntitySectionManager/) w = "server tick: chunks, entities, spawning"
        else if (s ~ /levelgen|NoiseBasedChunkGenerator|ChunkStatusTasks|worldgen/) w = "world generation"
        else if (s ~ /GameRenderer|LevelRenderer|RenderSystem|lwjgl|opengl|GlStateManager|blaze3d|iris|sodium/) w = "client: frame rendering"
        else if (s ~ /xaero/) w = "minimap (Xaero)"
        else if (s ~ /essential|gg\.essential/) w = "Essential"
    }
    c[w]++; tw[thread " | " w]++
}
END {
    printf "CPU-time samples: %d\n-- by kind of work\n", total
    for (k in c) printf "%7d %5.1f %%  %s\n", c[k], 100 * c[k] / total, k | "sort -rn"
    close("sort -rn")
    print "-- by thread group"
    for (k in t) printf "%7d %5.1f %%  %s\n", t[k], 100 * t[k] / total, k | "sort -rn | head -12"
    close("sort -rn | head -12")
    print "-- thread group x work, top"
    for (k in tw) printf "%7d %5.1f %%  %s\n", tw[k], 100 * tw[k] / total, k | "sort -rn | head -16"
}
