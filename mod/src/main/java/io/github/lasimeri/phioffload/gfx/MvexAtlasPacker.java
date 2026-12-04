package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_INT;

import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.platform.Transparency;
import io.github.lasimeri.phioffload.card.Pvc;
import io.github.lasimeri.phioffload.mixin.SpriteContentsAccessor;
import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.block.BlockStateModelSet;
import net.minecraft.client.renderer.block.FluidModel;
import net.minecraft.client.renderer.block.FluidStateModelSet;
import net.minecraft.client.renderer.block.dispatch.BlockStateModel;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.chunk.ChunkSectionLayer;
import net.minecraft.client.renderer.texture.SpriteContents;
import net.minecraft.client.renderer.texture.TextureAtlas;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.resources.model.ModelManager;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.Direction;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.resources.Identifier;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.LeavesBlock;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.material.FluidState;
import net.minecraft.world.level.material.Fluids;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Extracts Minecraft 26.3's active resource-pack textures (e.g. Faithful 64x or vanilla),
 * builds Morton-swizzled 32/16/8/4 mipmap pyramids + Sobel PBR normal/roughness/emissive maps,
 * compiles the 6-face material table (4096 entries), particle sprite atlas (256x256), and biome
 * tint LUT, and uploads all 4 banks ONCE into Xeon Phi 7120A Partition 1 GDDR5 (WS slots 16..19).
 */
public final class MvexAtlasPacker {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-gfx");

    public static final int SLOT_MAT_LUT = 16;
    public static final int SLOT_ATLAS = 17;
    public static final int SLOT_PARTICLE_ATLAS = 18;
    public static final int SLOT_BIOME_LUT = 19;

    public static final int MAX_MATERIALS = 4096;
    public static final int MAX_TILES = 2048;
    public static final int TILE_WORDS = 2048; /* 8 KiB per Morton tile */
    public static final int PARTICLE_ATLAS_DIM = 256;

    public static final int MAT_F_OPAQUE       = 1 << 0;
    public static final int MAT_F_CUTOUT       = 1 << 1;
    public static final int MAT_F_TRANSLUCENT  = 1 << 2;
    public static final int MAT_F_WATER        = 1 << 3;
    public static final int MAT_F_LAVA         = 1 << 4;
    public static final int MAT_F_EMISSIVE     = 1 << 5;
    public static final int MAT_F_FOLIAGE_SSS  = 1 << 6;
    public static final int MAT_F_TINT_GRASS   = 1 << 7;
    public static final int MAT_F_TINT_FOLIAGE = 1 << 8;
    public static final int MAT_F_TINT_WATER   = 1 << 9;
    public static final int MAT_F_NON_CUBE     = 1 << 10;
    public static final int MAT_F_SPECULAR     = 1 << 11;

    private static final Direction[] FACE_DIRS = {
        Direction.EAST, Direction.WEST, Direction.UP, Direction.DOWN, Direction.SOUTH, Direction.NORTH
    };

    private final IdentityHashMap<BlockState, Integer> stateToMat = new IdentityHashMap<>(4096);
    private final Map<Identifier, Integer> spriteToTile = new HashMap<>(1024);
    private final Map<Identifier, Integer> particleSpriteUv = new HashMap<>(256);

    /* Host shadow tables synced to Partition 1 GDDR5 slots 16..19 */
    private final int[] matTable = new int[MAX_MATERIALS * 8]; /* 32 B = 8 ints/material */
    private final int[] tileAvgAbgr = new int[MAX_TILES];
    private int[] atlasBank = new int[256 * TILE_WORDS];
    private final int[] particleAtlas = new int[PARTICLE_ATLAS_DIM * PARTICLE_ATLAS_DIM];
    private final int[] biomeLut = new int[256 * 4];

    private int nextMatId = 1;
    private int nextTileId = 1; /* 0 = white default tile */
    private int partCursorX = 0;
    private int partCursorY = 0;
    private int partRowH = 0;
    private int matGen = 0;
    private int atlasGen = 0;
    private int partGen = 0;
    private int biomeGen = 0;
    private boolean dirtyMat = true;
    private boolean dirtyAtlas = true;
    private boolean dirtyPart = true;
    private boolean dirtyBiome = true;
    private TextureAtlas lastBlocksAtlas;
    private final RandomSource rand = RandomSource.create(42L);
    private final List<BlockStateModelPart> tmpParts = new ArrayList<>(8);

    public MvexAtlasPacker() {
        initDefaultTile0();
        initDefaultBiomes();
    }

    public int matGen() { return matGen; }
    public int atlasGen() { return atlasGen; }
    public int partGen() { return partGen; }
    public int biomeGen() { return biomeGen; }
    public int tileCount() { return nextTileId; }
    public int materialCount() { return nextMatId; }

    public synchronized void markReloadNeeded() {
        stateToMat.clear();
        spriteToTile.clear();
        particleSpriteUv.clear();
        Arrays.fill(matTable, 0);
        Arrays.fill(particleAtlas, 0);
        nextMatId = 1;
        nextTileId = 1;
        partCursorX = 0;
        partCursorY = 0;
        partRowH = 0;
        initDefaultTile0();
        dirtyMat = true;
        dirtyAtlas = true;
        dirtyPart = true;
        dirtyBiome = true;
    }

    private void initDefaultTile0() {
        int[] white = new int[32 * 32];
        Arrays.fill(white, 0xFFFFFFFF);
        packTileMorton(0, white, 32, 32, 180, 0);
        tileAvgAbgr[0] = 0xFFFFFFFF;
    }

    private void initDefaultBiomes() {
        /* 0 = standard plains grass/foliage/water (0x00BBGGRR) */
        setBiomeEntry(0, 0xFF55BD79, 0xFF44AE60, 0xFFE4763F, 0xFFF5B478);
        /* 1 = forest */
        setBiomeEntry(1, 0xFF4CB56F, 0xFF39A656, 0xFFE4763F, 0xFFF5B478);
        /* 2 = taiga/spruce */
        setBiomeEntry(2, 0xFF6BA66E, 0xFF538E58, 0xFFD96D3D, 0xFFF0B078);
        /* 3 = desert/savanna */
        setBiomeEntry(3, 0xFF55B6BF, 0xFF42A4AC, 0xFFE4763F, 0xFFF5B478);
        /* 4 = jungle */
        setBiomeEntry(4, 0xFF38C959, 0xFF28BA46, 0xFFD0863B, 0xFFF5B478);
        /* 5 = swamp */
        setBiomeEntry(5, 0xFF3E706A, 0xFF3E706A, 0xFF647B61, 0xFFD0B898);
        for (int i = 6; i < 256; i++) {
            setBiomeEntry(i, 0xFF55BD79, 0xFF44AE60, 0xFFE4763F, 0xFFF5B478);
        }
    }

    private void setBiomeEntry(int idx, int grassAbgr, int foliageAbgr, int waterAbgr, int skyAbgr) {
        int b = idx * 4;
        biomeLut[b + 0] = grassAbgr;
        biomeLut[b + 1] = foliageAbgr;
        biomeLut[b + 2] = waterAbgr;
        biomeLut[b + 3] = skyAbgr;
    }

    /** Checks if MC reloaded its block TextureAtlas and resets resident tables automatically. */
    @SuppressWarnings("deprecation")
    public synchronized void checkResourceReload(Minecraft mc) {
        try {
            TextureAtlas cur = mc.getAtlasManager().getAtlasOrThrow(TextureAtlas.LOCATION_BLOCKS);
            if (lastBlocksAtlas != null && cur != lastBlocksAtlas) {
                LOG.info("phioffload-gfx: resource pack reload detected -> rebuilding Card 0 Partition 1 Morton atlas!");
                markReloadNeeded();
            }
            lastBlocksAtlas = cur;
        } catch (RuntimeException ignored) {
        }
    }

    /** Resolves (or lazily registers) a BlockState into a dense 1..4095 Card 0 material ID. */
    public int matIdOf(BlockState state, Minecraft mc) {
        if (state == null || state.isAir()) {
            return 0;
        }
        Integer cached = stateToMat.get(state);
        if (cached != null) {
            return cached;
        }
        return registerBlockState(state, mc);
    }

    public boolean isNonCube(int matId) {
        if (matId <= 0 || matId >= MAX_MATERIALS) return false;
        return (matTable[matId * 8 + 3] & MAT_F_NON_CUBE) != 0;
    }

    public int luxIdOf(int matId) {
        if (matId <= 0 || matId >= MAX_MATERIALS) return 0;
        return matTable[matId * 8 + 7];
    }

    /** True if this block material waves in Lux_v1.2 waving.glsl (grass/plants/crops/vines/fire/lanterns). */
    public boolean isWaving(int matId) {
        int lid = luxIdOf(matId);
        return (lid >= 10100 && lid <= 10108) || lid == 10249 || lid == 10251 || lid == 10252 || lid == 10253;
    }

    /** Exact Lux_v1.2 block.properties material classification by vanilla/modded block registry path. */
    private static int classifyLuxId(Block block) {
        Identifier key = BuiltInRegistries.BLOCK.getKey(block);
        String p = (key != null) ? key.getPath() : "";
        if (p.equals("water")) return 10300;
        if (p.equals("lava")) return 10248;
        if (p.contains("stained_glass") || p.equals("glass") || p.equals("glass_pane") || p.equals("tinted_glass")
            || p.contains("ice") || p.equals("slime_block") || p.equals("honey_block")) {
            return 10301;
        }
        if (p.equals("short_grass") || p.equals("fern") || p.equals("seagrass") || p.equals("dead_bush") || p.equals("bush")) {
            return 10100;
        }
        if (p.equals("tall_grass") || p.equals("large_fern") || p.equals("tall_seagrass")
            || p.equals("sunflower") || p.equals("lilac") || p.equals("rose_bush") || p.equals("peony") || p.equals("pitcher_plant")) {
            return 10103;
        }
        if (p.equals("wheat") || p.equals("carrots") || p.equals("potatoes") || p.equals("beetroots")
            || p.equals("nether_wart") || p.contains("stem") || p.contains("berry_bush") || p.equals("sugar_cane")) {
            return 10102;
        }
        if (p.contains("leaves")) return 10105;
        if (p.contains("vine") || p.equals("hanging_roots")) return 10106;
        if (p.equals("lily_pad")) return 10107;
        if (p.contains("sapling") || p.contains("tulip") || p.equals("dandelion") || p.equals("poppy")
            || p.equals("blue_orchid") || p.equals("allium") || p.equals("azure_bluet") || p.equals("oxeye_daisy")
            || p.equals("cornflower") || p.equals("lily_of_the_valley") || p.equals("wither_rose")
            || p.equals("torchflower") || p.contains("azalea") || p.equals("pink_petals") || p.contains("wildflower")) {
            return 10101;
        }
        if (p.contains("soul_fire") || p.contains("soul_torch") || p.contains("soul_campfire") || p.contains("soul_lantern")) {
            return 10252;
        }
        if (p.equals("fire") || p.equals("campfire") || p.equals("torch") || p.equals("wall_torch")) return 10249;
        if (p.equals("lantern")) return 10251;
        if (p.equals("sea_lantern") || p.equals("beacon") || p.equals("end_rod") || p.equals("pearlescent_froglight")) return 10250;
        if (p.equals("glowstone") || p.equals("shroomlight") || p.equals("jack_o_lantern")
            || p.equals("ochre_froglight") || p.equals("verdant_froglight") || p.equals("redstone_lamp")
            || p.contains("redstone_torch") || p.equals("magma_block") || p.equals("crying_obsidian")
            || p.equals("respawn_anchor") || p.contains("amethyst_cluster") || p.contains("amethyst_bud")
            || p.equals("glow_lichen") || p.contains("sculk_")) {
            return 10254;
        }
        if (p.endsWith("_ore") || p.equals("iron_block") || p.equals("gold_block") || p.equals("diamond_block")
            || p.equals("emerald_block") || p.equals("lapis_block") || p.equals("redstone_block")
            || p.contains("copper") || p.equals("netherite_block") || p.contains("quartz")
            || p.equals("amethyst_block") || p.equals("obsidian") || p.equals("ancient_debris")
            || p.equals("gilded_blackstone") || p.equals("raw_iron_block") || p.equals("raw_gold_block")) {
            return 10402;
        }
        return 0;
    }

    public int tileForFace(int matId, int faceIdx) {
        if (matId <= 0 || matId >= MAX_MATERIALS) return 0;
        int w = matTable[matId * 8 + (faceIdx >> 1)];
        return (w >>> ((faceIdx & 1) << 4)) & 0xFFFF;
    }

    private synchronized int registerBlockState(BlockState state, Minecraft mc) {
        Integer again = stateToMat.get(state);
        if (again != null) return again;
        if (nextMatId >= MAX_MATERIALS) return 1;

        int id = nextMatId++;
        int[] faceTiles = new int[6];
        int flags = 0;
        int lightEmit = state.getLightEmission();
        int rough = 215;
        int metal = 0;
        int alphaBase = 255;

        Block block = state.getBlock();
        int luxId = classifyLuxId(block);
        FluidState fs = state.getFluidState();
        ModelManager mm = mc.getModelManager();

        if (!fs.isEmpty()) {
            FluidStateModelSet fms = mm.getFluidStateModelSet();
            FluidModel fm = fms != null ? fms.get(fs) : null;
            int tid = 0;
            if (fm != null && fm.stillMaterial() != null) {
                tid = registerSprite(fm.stillMaterial().sprite(), 20, 0);
            }
            Arrays.fill(faceTiles, tid);
            if (fs.is(Fluids.LAVA) || fs.is(Fluids.FLOWING_LAVA)) {
                flags = MAT_F_OPAQUE | MAT_F_LAVA | MAT_F_EMISSIVE;
                lightEmit = 15;
                rough = 140;
            } else {
                flags = MAT_F_WATER | MAT_F_TRANSLUCENT | MAT_F_TINT_WATER;
                rough = 12;
                alphaBase = 175;
            }
        } else {
            BlockStateModelSet bsms = mm.getBlockStateModelSet();
            BlockStateModel model = bsms != null ? bsms.get(state) : null;
            int fallbackTile = 0;
            boolean hasAnyCutout = false;
            boolean hasAnyTranslucent = false;
            boolean hasTint = false;

            if (model != null) {
                if (model.particleMaterial() != null) {
                    fallbackTile = registerSprite(model.particleMaterial().sprite(), rough, metal);
                }
                tmpParts.clear();
                rand.setSeed(42L);
                model.collectParts(rand, tmpParts);
                Arrays.fill(faceTiles, -1);

                for (BlockStateModelPart part : tmpParts) {
                    for (int f = 0; f < 6; f++) {
                        List<BakedQuad> quads = part.getQuads(FACE_DIRS[f]);
                        if (quads != null && !quads.isEmpty() && faceTiles[f] < 0) {
                            BakedQuad q = quads.get(0);
                            BakedQuad.MaterialInfo mi = q.materialInfo();
                            if (mi != null) {
                                if (mi.isTinted()) hasTint = true;
                                if (mi.layer() == ChunkSectionLayer.CUTOUT) hasAnyCutout = true;
                                if (mi.layer() == ChunkSectionLayer.TRANSLUCENT) hasAnyTranslucent = true;
                                if (mi.sprite() != null) {
                                    faceTiles[f] = registerSprite(mi.sprite(), rough, metal);
                                }
                            }
                        }
                    }
                    List<BakedQuad> unculled = part.getQuads(null);
                    if (unculled != null && !unculled.isEmpty()) {
                        for (BakedQuad q : unculled) {
                            BakedQuad.MaterialInfo mi = q.materialInfo();
                            if (mi == null) continue;
                            if (mi.isTinted()) hasTint = true;
                            if (mi.layer() == ChunkSectionLayer.CUTOUT) hasAnyCutout = true;
                            if (mi.layer() == ChunkSectionLayer.TRANSLUCENT) hasAnyTranslucent = true;
                            int fIdx = dirToFace(q.direction());
                            if (faceTiles[fIdx] < 0 && mi.sprite() != null) {
                                faceTiles[fIdx] = registerSprite(mi.sprite(), rough, metal);
                            }
                        }
                    }
                }
            }
            for (int f = 0; f < 6; f++) {
                if (faceTiles[f] < 0) faceTiles[f] = fallbackTile;
            }

            if (block instanceof LeavesBlock || luxId == 10105) {
                flags |= MAT_F_CUTOUT | MAT_F_FOLIAGE_SSS | MAT_F_TINT_FOLIAGE;
                rough = 225;
            } else if (hasAnyTranslucent || luxId == 10301 || block == Blocks.ICE || block == Blocks.GLASS || block == Blocks.TINTED_GLASS) {
                flags |= (block == Blocks.GLASS ? MAT_F_CUTOUT : MAT_F_TRANSLUCENT) | MAT_F_SPECULAR;
                rough = 24;
                alphaBase = 160;
            } else if (hasAnyCutout) {
                flags |= MAT_F_CUTOUT;
            } else {
                flags |= MAT_F_OPAQUE;
            }

            if (block == Blocks.GRASS_BLOCK || luxId == 10100 || luxId == 10103) {
                flags |= MAT_F_TINT_GRASS;
                if (block != Blocks.GRASS_BLOCK) {
                    flags |= MAT_F_CUTOUT | MAT_F_FOLIAGE_SSS | MAT_F_NON_CUBE;
                }
            } else if (luxId == 10101 || luxId == 10102 || luxId == 10106 || luxId == 10107) {
                flags |= MAT_F_CUTOUT | MAT_F_FOLIAGE_SSS;
                if (hasTint) flags |= MAT_F_TINT_FOLIAGE;
            } else if (hasTint) {
                flags |= MAT_F_TINT_FOLIAGE;
            }

            if (!state.canOcclude() && !(block instanceof LeavesBlock) && luxId != 10301
                && block != Blocks.GLASS && block != Blocks.ICE) {
                flags |= MAT_F_NON_CUBE;
                flags &= ~MAT_F_OPAQUE;
            }

            if (lightEmit > 0 || (luxId >= 10200 && luxId <= 10254)) {
                flags |= MAT_F_EMISSIVE;
                if (lightEmit == 0) lightEmit = 10;
            }

            /* Exact Lux 10402 specular metallic / ore / polished mineral PBR */
            if (luxId == 10402) {
                flags |= MAT_F_SPECULAR;
                rough = 44;
                metal = 210;
            }
        }

        int fallbackAbgr = tileAvgAbgr[Math.min(faceTiles[2], MAX_TILES - 1)];
        int er = (fallbackAbgr) & 0xFF;
        int eg = (fallbackAbgr >>> 8) & 0xFF;
        int eb = (fallbackAbgr >>> 16) & 0xFF;
        if ((flags & MAT_F_LAVA) != 0 || luxId == 10248) { er = 255; eg = 108; eb = 18; lightEmit = 15; }
        else if (luxId == 10252) { er = 90; eg = 225; eb = 255; lightEmit = Math.max(lightEmit, 14); }
        else if (luxId == 10249 || luxId == 10251) { er = 255; eg = 200; eb = 115; lightEmit = Math.max(lightEmit, 15); }
        else if (luxId == 10250) { er = 215; eg = 248; eb = 255; lightEmit = Math.max(lightEmit, 15); }
        else if (lightEmit >= 12) { er = Math.min(255, er + 60); eg = Math.min(255, eg + 40); }

        int base = id * 8;
        matTable[base + 0] = (faceTiles[0] & 0xFFFF) | ((faceTiles[1] & 0xFFFF) << 16);
        matTable[base + 1] = (faceTiles[2] & 0xFFFF) | ((faceTiles[3] & 0xFFFF) << 16);
        matTable[base + 2] = (faceTiles[4] & 0xFFFF) | ((faceTiles[5] & 0xFFFF) << 16);
        matTable[base + 3] = flags;
        matTable[base + 4] = fallbackAbgr;
        matTable[base + 5] = (er & 0xFF) | ((eg & 0xFF) << 8) | ((eb & 0xFF) << 16) | ((lightEmit & 0xFF) << 24);
        matTable[base + 6] = (rough & 0xFF) | ((metal & 0xFF) << 8) | ((alphaBase & 0xFF) << 16) | (1 << 24);
        matTable[base + 7] = luxId;

        stateToMat.put(state, id);
        dirtyMat = true;
        return id;
    }

    private int registerSprite(TextureAtlasSprite sprite, int baseRough, int baseMetal) {
        if (sprite == null) return 0;
        SpriteContents sc = sprite.contents();
        if (sc == null) return 0;
        Identifier name = sc.name();
        Integer existing = spriteToTile.get(name);
        if (existing != null) return existing;
        if (nextTileId >= MAX_TILES) return 0;

        int tid = nextTileId++;
        if (tid * TILE_WORDS >= atlasBank.length) {
            int newCap = Math.min(MAX_TILES, Math.max(tid + 128, (atlasBank.length / TILE_WORDS) * 2));
            atlasBank = Arrays.copyOf(atlasBank, newCap * TILE_WORDS);
        }

        NativeImage img = ((SpriteContentsAccessor) (Object) sc).phioffload$getOriginalImage();
        int sw = sc.width();
        int sh = sc.height();
        int[] raw;
        if (img != null && sw > 0 && sh > 0) {
            /* For animated vertical sprite strips, take frame 0 (top sw x sw square) */
            int fh = Math.min(sh, sw);
            int[] all = img.getPixelsABGR();
            if (all.length >= sw * fh) {
                raw = all;
                sh = fh;
            } else {
                raw = new int[] { 0xFF808080 };
                sw = 1; sh = 1;
            }
        } else {
            raw = new int[] { 0xFF808080 };
            sw = 1; sh = 1;
        }

        int avg = packTileMorton(tid, raw, sw, sh, baseRough, baseMetal);
        tileAvgAbgr[tid] = avg;
        spriteToTile.put(name, tid);
        dirtyAtlas = true;
        return tid;
    }

    /** Packs a live particle sprite into the 256x256 resident particle atlas and returns packed (u0|v0<<8|du<<16|dv<<24). */
    public synchronized int packParticleSprite(TextureAtlasSprite sprite) {
        if (sprite == null) return 0;
        SpriteContents sc = sprite.contents();
        if (sc == null) return 0;
        Identifier name = sc.name();
        Integer cached = particleSpriteUv.get(name);
        if (cached != null) return cached;

        int dim = 16;
        if (partCursorX + dim > PARTICLE_ATLAS_DIM) {
            partCursorX = 0;
            partCursorY += Math.max(partRowH, dim);
            partRowH = 0;
        }
        if (partCursorY + dim > PARTICLE_ATLAS_DIM) {
            return 0; /* atlas full -> procedural radial fallback */
        }
        int u0 = partCursorX;
        int v0 = partCursorY;
        partCursorX += dim;
        partRowH = Math.max(partRowH, dim);

        NativeImage img = ((SpriteContentsAccessor) (Object) sc).phioffload$getOriginalImage();
        int sw = sc.width();
        int sh = Math.min(sc.height(), sw);
        if (img != null && sw > 0 && sh > 0) {
            int[] src = img.getPixelsABGR();
            if (src.length >= sw * sh) {
                for (int y = 0; y < dim; y++) {
                    int sy = (y * sh) / dim;
                    for (int x = 0; x < dim; x++) {
                        int sx = (x * sw) / dim;
                        particleAtlas[(v0 + y) * PARTICLE_ATLAS_DIM + (u0 + x)] = src[sy * sw + sx];
                    }
                }
            }
        }
        int packed = (u0 & 0xFF) | ((v0 & 0xFF) << 8) | ((dim & 0xFF) << 16) | ((dim & 0xFF) << 24);
        particleSpriteUv.put(name, packed);
        dirtyPart = true;
        return packed;
    }

    private int packTileMorton(int tid, int[] src, int sw, int sh, int baseRough, int baseMetal) {
        int dstBase = tid * TILE_WORDS;
        int[] m32 = new int[32 * 32];
        long sumR = 0, sumG = 0, sumB = 0, cnt = 0;

        /* Resample to 32x32 base mip (box filter when downsampling Faithful 64x, crisp nearest/box on 16x) */
        for (int y = 0; y < 32; y++) {
            int sy0 = (y * sh) / 32;
            int sy1 = Math.max(sy0 + 1, ((y + 1) * sh) / 32);
            for (int x = 0; x < 32; x++) {
                int sx0 = (x * sw) / 32;
                int sx1 = Math.max(sx0 + 1, ((x + 1) * sw) / 32);
                int ar = 0, ag = 0, ab = 0, aa = 0, n = 0;
                for (int py = sy0; py < sy1 && py < sh; py++) {
                    for (int px = sx0; px < sx1 && px < sw; px++) {
                        int c = src[py * sw + px];
                        ar += (c) & 0xFF;
                        ag += (c >>> 8) & 0xFF;
                        ab += (c >>> 16) & 0xFF;
                        aa += (c >>> 24) & 0xFF;
                        n++;
                    }
                }
                if (n == 0) n = 1;
                int cr = ar / n, cg = ag / n, cb = ab / n, ca = aa / n;
                int abgr = (ca << 24) | (cb << 16) | (cg << 8) | cr;
                m32[y * 32 + x] = abgr;
                atlasBank[dstBase + morton5(x, y)] = abgr;
                if (ca >= 64) {
                    sumR += cr; sumG += cg; sumB += cb; cnt++;
                }
            }
        }

        /* Mip 1 (16x16 at +1024), Mip 2 (8x8 at +1280), Mip 3 (4x4 at +1344) */
        int[] m16 = downsample2x(m32, 32);
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++)
                atlasBank[dstBase + 1024 + morton5(x, y)] = m16[y * 16 + x];

        int[] m8 = downsample2x(m16, 16);
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++)
                atlasBank[dstBase + 1280 + morton5(x, y)] = m8[y * 8 + x];

        int[] m4 = downsample2x(m8, 8);
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
                atlasBank[dstBase + 1344 + morton5(x, y)] = m4[y * 4 + x];

        /* Synthesize 16x16 PBR Normal.xy + Roughness + Specular map via Sobel luminance gradient (+1536) */
        float[] luma = new float[256];
        for (int i = 0; i < 256; i++) {
            int c = m16[i];
            luma[i] = ((c & 0xFF) * 0.299f + ((c >>> 8) & 0xFF) * 0.587f + ((c >>> 16) & 0xFF) * 0.114f) / 255.0f;
        }
        for (int y = 0; y < 16; y++) {
            int ym = (y + 15) & 15, yp = (y + 1) & 15;
            for (int x = 0; x < 16; x++) {
                int xm = (x + 15) & 15, xp = (x + 1) & 15;
                float gx = (luma[y * 16 + xp] - luma[y * 16 + xm]) * 2.2f;
                float gy = (luma[yp * 16 + x] - luma[ym * 16 + x]) * 2.2f;
                int nx = Math.max(0, Math.min(255, (int) ((gx * 0.5f + 0.5f) * 255.0f)));
                int ny = Math.max(0, Math.min(255, (int) ((gy * 0.5f + 0.5f) * 255.0f)));
                /* Brighter crevices / highlights have slightly lower roughness for realistic micro-detail */
                int rgh = Math.max(12, Math.min(255, baseRough - (int) ((luma[y * 16 + x] - 0.5f) * 45.0f)));
                int spc = Math.max(baseMetal, (int) (Math.max(0.0f, luma[y * 16 + x] - 0.65f) * 240.0f));
                atlasBank[dstBase + 1536 + morton5(x, y)] = (spc << 24) | (rgh << 16) | (ny << 8) | nx;
            }
        }

        if (cnt == 0) return 0xFF808080;
        return 0xFF000000 | ((int) (sumB / cnt) << 16) | ((int) (sumG / cnt) << 8) | (int) (sumR / cnt);
    }

    private static int[] downsample2x(int[] src, int dim) {
        int nd = dim >> 1;
        int[] out = new int[nd * nd];
        for (int y = 0; y < nd; y++) {
            for (int x = 0; x < nd; x++) {
                int c0 = src[(y * 2) * dim + (x * 2)];
                int c1 = src[(y * 2) * dim + (x * 2 + 1)];
                int c2 = src[(y * 2 + 1) * dim + (x * 2)];
                int c3 = src[(y * 2 + 1) * dim + (x * 2 + 1)];
                int r = ((c0 & 0xFF) + (c1 & 0xFF) + (c2 & 0xFF) + (c3 & 0xFF)) >> 2;
                int g = (((c0 >>> 8) & 0xFF) + ((c1 >>> 8) & 0xFF) + ((c2 >>> 8) & 0xFF) + ((c3 >>> 8) & 0xFF)) >> 2;
                int b = (((c0 >>> 16) & 0xFF) + ((c1 >>> 16) & 0xFF) + ((c2 >>> 16) & 0xFF) + ((c3 >>> 16) & 0xFF)) >> 2;
                int a = (((c0 >>> 24) & 0xFF) + ((c1 >>> 24) & 0xFF) + ((c2 >>> 24) & 0xFF) + ((c3 >>> 24) & 0xFF)) >> 2;
                out[y * nd + x] = (a << 24) | (b << 16) | (g << 8) | r;
            }
        }
        return out;
    }

    private static int morton5(int x, int y) {
        x = (x | (x << 4)) & 0x0F0F;
        x = (x | (x << 2)) & 0x3333;
        x = (x | (x << 1)) & 0x5555;
        y = (y | (y << 4)) & 0x0F0F;
        y = (y | (y << 2)) & 0x3333;
        y = (y | (y << 1)) & 0x5555;
        return x | (y << 1);
    }

    private static int dirToFace(Direction d) {
        if (d == null) return 2;
        return switch (d) {
            case EAST -> 0;
            case WEST -> 1;
            case UP -> 2;
            case DOWN -> 3;
            case SOUTH -> 4;
            case NORTH -> 5;
        };
    }

    /** Uploads any newly registered materials, Morton tiles, particle sprites, or biome colors to Partition 1 GDDR5. */
    public synchronized void syncToCard(Pvc gfxCard) {
        MemorySegment win = gfxCard.window();
        long stage = Pvc.GFX_DATA_BASE; /* Dedicated [512..640) MiB staging area */

        if (dirtyMat) {
            int bytes = MAX_MATERIALS * 32; /* 128 KiB */
            MemorySegment.copy(matTable, 0, win, JAVA_INT, stage + 64L, MAX_MATERIALS * 8);
            matGen++;
            gfxCard.wsPutProg(SLOT_MAT_LUT, matGen, stage, bytes);
            dirtyMat = false;
        }
        if (dirtyAtlas) {
            int words = nextTileId * TILE_WORDS;
            int bytes = words * 4;
            MemorySegment.copy(atlasBank, 0, win, JAVA_INT, stage + 64L, words);
            atlasGen++;
            long hash = gfxCard.wsPutProg(SLOT_ATLAS, atlasGen, stage, bytes);
            dirtyAtlas = false;
            LOG.info("phioffload-gfx: uploaded Partition 1 Morton Atlas gen={} tiles={} mats={} ({} KiB, fnv1a={})",
                atlasGen, nextTileId, nextMatId - 1, bytes / 1024, Long.toHexString(hash));
        }
        if (dirtyPart) {
            int bytes = particleAtlas.length * 4; /* 256 KiB */
            MemorySegment.copy(particleAtlas, 0, win, JAVA_INT, stage + 64L, particleAtlas.length);
            partGen++;
            gfxCard.wsPutProg(SLOT_PARTICLE_ATLAS, partGen, stage, bytes);
            dirtyPart = false;
        }
        if (dirtyBiome) {
            int bytes = biomeLut.length * 4; /* 4 KiB */
            MemorySegment.copy(biomeLut, 0, win, JAVA_INT, stage + 64L, biomeLut.length);
            biomeGen++;
            gfxCard.wsPutProg(SLOT_BIOME_LUT, biomeGen, stage, bytes);
            dirtyBiome = false;
        }
    }
}
