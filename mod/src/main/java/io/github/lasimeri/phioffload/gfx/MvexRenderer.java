package io.github.lasimeri.phioffload.gfx;

import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;

import com.mojang.blaze3d.pipeline.RenderTarget;
import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.textures.GpuTexture;
import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.Pvc;
import java.lang.foreign.MemorySegment;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.player.LocalPlayer;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.core.BlockPos;
import net.minecraft.world.effect.MobEffects;
import net.minecraft.world.item.ItemStack;
import net.minecraft.world.item.Items;
import net.minecraft.world.level.LightLayer;
import net.minecraft.world.level.material.FluidState;
import net.minecraft.world.level.material.Fluids;
import net.minecraft.world.phys.BlockHitResult;
import net.minecraft.world.phys.HitResult;
import net.minecraft.world.phys.Vec3;
import org.joml.Vector3fc;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Complete 6-Stage Pure 512-Bit MVEX Rendering Engine for Minecraft 26.3 running exclusively
 * on Xeon Phi 7120A Card 0 Partition 1 (phi-vpu-worker-gfx: 118+1 threads on cores 30..59,
 * -W 16384, [512..1024) MiB, >12 GiB GDDR5) + 8-Physical-Core Pure-VEX Ryzen Host Post-Processor.
 *
 * Stages active on every frame (zero GPU 3D passes; GPU fallback DISABLED):
 *   1. Card-resident Morton-swizzled active resource-pack atlas + Sobel PBR maps + real MC lightmaps
 *   2. Pure MVEX shader core: 27-neighbor AO, 16-ray sun/moon shadow DDA, GGX PBR + rain wetness,
 *      animated water Fresnel reflection + Beer-Lambert depth absorption + caustics, foliage SSS, HDR emissives
 *   3. Persistent 269 MiB GDDR5 toroidal 512x256x512 world ring + dirty-section delta + 4x4x4 far LOD
 *   4. Hybrid L1d Z-tested quad pipeline: non-cube blocks, articulated entities/mobs, held item, block outline
 *   5. Z-tested MVEX ParticleEngine billboards + Rayleigh/Mie sky + sun/moon/stars + 3D clouds + godrays + rain
 *   6. 8-core pure-VEX AVX2+FMA3+F16C quarter-res Bloom + Auto-Exposure + clamped CAS + ACES + sRGB + 2x upscale
 */
public final class MvexRenderer {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-gfx");
    private static final String WINDOW = "/dev/shm/phi-hostmem";
    private static final int GFX_MAGIC = 0x31584647;
    private static final int GFX_OP_UNIFIED_SCENE = 7;
    private static final int GFX_F_HDR_F16 = 1 << 0;
    private static final int GFX_F_WORLD_RESIDENT = 1 << 1;

    public static final int SH_TEXTURES    = 1 << 0;
    public static final int SH_LIGHTMAP    = 1 << 1;
    public static final int SH_AO          = 1 << 2;
    public static final int SH_SHADOWS     = 1 << 3;
    public static final int SH_SOFT_SHADOW = 1 << 4;
    public static final int SH_PBR         = 1 << 5;
    public static final int SH_WATER_REFL  = 1 << 6;
    public static final int SH_CLOUDS      = 1 << 7;
    public static final int SH_GODRAYS     = 1 << 8;
    public static final int SH_FOG         = 1 << 9;
    public static final int SH_WEATHER     = 1 << 10;
    public static final int SH_FOLIAGE_SSS = 1 << 11;
    public static final int SH_AURORA      = 1 << 12;
    public static final int SH_STARS       = 1 << 13;
    public static final int SH_LUX_DESAT   = 1 << 14;
    public static final int SH_BORDER_FOG  = 1 << 15;

    public static final int PRESET_FAST     = SH_TEXTURES | SH_LIGHTMAP | SH_AO | SH_FOG;
    public static final int PRESET_BALANCED = SH_TEXTURES | SH_LIGHTMAP | SH_AO | SH_SHADOWS | SH_PBR
        | SH_WATER_REFL | SH_CLOUDS | SH_FOG | SH_WEATHER | SH_FOLIAGE_SSS
        | SH_STARS | SH_LUX_DESAT | SH_BORDER_FOG;
    public static final int PRESET_ULTRA    = PRESET_BALANCED | SH_SOFT_SHADOW | SH_GODRAYS | SH_AURORA;
    public static final int PRESET_LUX      = PRESET_ULTRA;

    private static volatile boolean enabled;
    private static volatile boolean activeThisFrame;
    private static volatile int scaleDiv = 2; /* 2 = 960x544->1920x1080 CAS upscale; 1 = native 1920x1072 */
    private static volatile int shaderFlags = PRESET_LUX;
    private static volatile String presetName = "lux";
    private static volatile boolean bloomEnabled = true;
    private static float smoothEyeSky = 1.0f;

    private static Pvc gfxCard;
    private static NativeImage fbImage;
    private static int fbW;
    private static int fbH;
    private static int lastRenderW;
    private static int lastRenderH;
    private static int ringSlot;
    private static final MvexAtlasPacker ATLAS = new MvexAtlasPacker();
    private static final MvexWorldCache WORLD = new MvexWorldCache();
    private static final MvexOverlayExtractor OVERLAY = new MvexOverlayExtractor();
    private static final float[] TMP_MVP_ARR = new float[16];
    private static final long START_NS = System.nanoTime();

    /* Live telemetry */
    private static volatile long totalFrames;
    private static volatile double lastCompMs;
    private static volatile double lastPostMs;
    private static volatile double lastTotalMs;
    private static volatile double lastAvgLanes;
    private static volatile int lastQuads;
    private static volatile int lastParts;
    private static volatile String lastStatus = "mvex-gfx: disabled (use /phi gfx on)";

    private MvexRenderer() {}

    public static boolean isEnabled() { return enabled; }
    public static boolean wasActiveThisFrame() { return activeThisFrame; }
    public static long totalFrames() { return totalFrames; }
    public static int getScaleDiv() { return scaleDiv; }
    public static String getPresetName() { return presetName; }
    public static boolean isBloomEnabled() { return bloomEnabled; }
    public static int getDistanceChunks() { return WORLD.getRadiusChunks(); }

    public static synchronized void setScaleDiv(int div) {
        scaleDiv = (div <= 1) ? 1 : 2;
    }

    public static synchronized void setPreset(String name) {
        switch (name.toLowerCase(java.util.Locale.ROOT)) {
            case "fast" -> { shaderFlags = PRESET_FAST; presetName = "fast"; }
            case "balanced" -> { shaderFlags = PRESET_BALANCED; presetName = "balanced"; }
            case "ultra" -> { shaderFlags = PRESET_ULTRA; presetName = "ultra"; }
            default -> { shaderFlags = PRESET_LUX; presetName = "lux"; }
        }
    }

    public static synchronized void setBloomEnabled(boolean on) {
        bloomEnabled = on;
    }

    public static synchronized void setDistanceChunks(int chunks) {
        WORLD.setRadiusChunks(chunks);
    }

    public static synchronized void triggerAtlasReload() {
        ATLAS.markReloadNeeded();
        WORLD.reset();
    }

    public static synchronized void setEnabled(boolean on) {
        enabled = on;
        activeThisFrame = false;
        if (!on) {
            lastStatus = "mvex-gfx: disabled";
            closeResources();
        } else {
            lastStatus = "mvex-gfx: armed (Complete 6-Stage Pure 512-Bit MVEX Pipeline)";
        }
    }

    public static String statsLine() {
        return String.format(
            "%s | preset=%s frames=%d knc=%dx%d->win=%dx%d secs=%d(delta=%d) tiles=%d quads=%d parts=%d knc_comp=%.2f ms (%.1f FPS) 8c_post=%.2f ms tot=%.2f ms lanes=%.2f/16",
            lastStatus, presetName, totalFrames, lastRenderW, lastRenderH, fbW, fbH,
            WORLD.activeRingSections(), WORLD.lastUploadedCount(), ATLAS.tileCount(), lastQuads, lastParts,
            lastCompMs, lastCompMs > 0.01 ? 1000.0 / lastCompMs : 0.0,
            lastPostMs, lastTotalMs, lastAvgLanes);
    }

    private static void closeResources() {
        if (fbImage != null) { fbImage.close(); fbImage = null; }
        if (gfxCard != null) {
            try { gfxCard.close(); } catch (RuntimeException ignored) {}
            gfxCard = null;
        }
        fbW = 0; fbH = 0; lastRenderW = 0; lastRenderH = 0;
        WORLD.reset();
    }

    private static void ensureCard() {
        if (gfxCard != null) return;
        String lib = NativeLib.path();
        if (lib == null) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; libpvc.so missing (" + NativeLib.why() + ")");
        }
        try {
            gfxCard = Pvc.openAt(lib, WINDOW, Pvc.GFX_CTRL_OFF);
            lastStatus = "mvex-gfx: FORCED ON Partition 1 (118+1 MVEX cores 30..59, 6-Stage Unified Engine, GPU fallback DISABLED)";
            LOG.info("phioffload-gfx: {}", lastStatus);
        } catch (RuntimeException e) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; Partition 1 worker unavailable at "
                + WINDOW + " ctrlOff=" + Pvc.GFX_CTRL_OFF + ": " + e.getMessage(), e);
        }
    }

    /** Called from GameRendererMvex at HEAD of GameRenderer.renderLevel(). Zero GPU 3D passes! */
    public static boolean renderLevel(GameRenderer gr) {
        activeThisFrame = false;
        if (!enabled) return false;

        Minecraft mc = Minecraft.getInstance();
        ClientLevel level = mc.level;
        if (level == null) return false;

        Camera cam = gr.mainCamera();
        if (cam == null || !cam.isInitialized()) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; mainCamera null or uninitialized");
        }
        RenderTarget target = gr.mainRenderTarget();
        if (target == null || target.getColorTexture() == null) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; mainRenderTarget null");
        }
        GpuTexture colorTex = target.getColorTexture();
        if (colorTex.isClosed()
            || (colorTex.usage() & GpuTexture.USAGE_COPY_DST) == 0
            || colorTex.getFormat().componentType() != GpuFormat.ComponentType.UNORM_8) {
            throw new IllegalStateException("mvex-gfx: GPU fallback disabled; incompatible MainRenderTarget format="
                + colorTex.getFormat() + " usage=" + colorTex.usage());
        }
        ensureCard();

        int tw = colorTex.getWidth(0);
        int th = colorTex.getHeight(0);
        if (tw < 16 || th < 16) {
            throw new IllegalStateException("mvex-gfx: invalid MainRenderTarget dims " + tw + "x" + th);
        }
        int effScale = (scaleDiv >= 2 && (tw > 1280 || th > 720)) ? 2 : 1;
        int rw = Math.max(16, Math.min(1920, (tw / effScale) & ~15));
        int rh = Math.max(16, Math.min(1072, (th / effScale) & ~15));
        if (fbImage == null || fbW != tw || fbH != th) {
            if (fbImage != null) fbImage.close();
            fbImage = new NativeImage(NativeImage.Format.RGBA, tw, th, false);
            fbW = tw; fbH = th;
        }
        lastRenderW = rw;
        lastRenderH = rh;

        long tStart = System.nanoTime();
        Vec3 pos = cam.position();

        /* Stage 1 & Stage 3: Resource reload detection + dirty chunk delta sync to Partition 1 GDDR5 */
        ATLAS.checkResourceReload(mc);
        WORLD.syncDirtySections(gfxCard, level, mc, pos, ATLAS);
        ATLAS.syncToCard(gfxCard);

        int originBx = (int) Math.floor(pos.x);
        int originBy = (int) Math.floor(pos.y);
        int originBz = (int) Math.floor(pos.z);
        float fracX = (float) (pos.x - originBx);
        float fracY = (float) (pos.y - originBy);
        float fracZ = (float) (pos.z - originBz);

        MemorySegment win = gfxCard.window();
        int slot = ringSlot++ & (Pvc.RING_SLOTS - 1);
        long reqOff = Pvc.GFX_RING_BASE + (long) slot * Pvc.RING_STRIDE;

        /* Stage 4 & Stage 5: Extract dynamic overlays (non-cubes, entities, held item, live ParticleEngine) */
        MvexOverlayExtractor.PackedOffsets ov = OVERLAY.extractAndStage(
            mc, level, cam, ATLAS, originBx, originBy, originBz, win, reqOff, reqOff + 192L + 256L);
        lastQuads = ov.nQuads();
        lastParts = ov.nParts();

        long reqLen = (ov.endOff() - reqOff + 63L) & ~63L;
        long npx = (long) rw * (long) rh;
        long planeBytes = ((npx * 2L) + 63L) & ~63L;
        long outLen = 64L + 3L * planeBytes;
        long outOff = Pvc.roundUp(reqOff + reqLen);

        /* Camera basis + dynamic MC 26.3 FOV (options.txt = 90 deg -> tan(45)=1.0, plus sprint/underwater!) */
        Vector3fc fwd = cam.forwardVector();
        Vector3fc left = cam.leftVector();
        Vector3fc up = cam.upVector();
        float aspect = (float) tw / (float) th;
        double fovDeg = 70.0;
        try {
            fovDeg = mc.options.fov().get().doubleValue();
        } catch (RuntimeException ignored) {}
        if (mc.player != null && mc.player.isSprinting()) {
            fovDeg *= 1.07;
        }
        fovDeg = Math.max(30.0, Math.min(115.0, fovDeg));
        float tanHalfV = (float) Math.tan(Math.toRadians(fovDeg * 0.5));
        float tanHalfH = tanHalfV * aspect;

        float rx = -left.x(), ry = -left.y(), rz = -left.z();
        /* Build exact column-major VP matching DDA ray basis (zero JOML Matrix4f dependency) */
        float invH = 1.0f / tanHalfH;
        float invV = 1.0f / tanHalfV;
        TMP_MVP_ARR[ 0] = rx * invH;
        TMP_MVP_ARR[ 1] = up.x() * invV;
        TMP_MVP_ARR[ 2] = fwd.x();
        TMP_MVP_ARR[ 3] = fwd.x();
        TMP_MVP_ARR[ 4] = ry * invH;
        TMP_MVP_ARR[ 5] = up.y() * invV;
        TMP_MVP_ARR[ 6] = fwd.y();
        TMP_MVP_ARR[ 7] = fwd.y();
        TMP_MVP_ARR[ 8] = rz * invH;
        TMP_MVP_ARR[ 9] = up.z() * invV;
        TMP_MVP_ARR[10] = fwd.z();
        TMP_MVP_ARR[11] = fwd.z();
        TMP_MVP_ARR[12] = -(rx * fracX + ry * fracY + rz * fracZ) * invH;
        TMP_MVP_ARR[13] = -(up.x() * fracX + up.y() * fracY + up.z() * fracZ) * invV;
        TMP_MVP_ARR[14] = -(fwd.x() * fracX + fwd.y() * fracY + fwd.z() * fracZ);
        TMP_MVP_ARR[15] = -(fwd.x() * fracX + fwd.y() * fracY + fwd.z() * fracZ);

        /* Header (192 B) */
        win.asSlice(reqOff, 192L + 256L).fill((byte) 0);
        win.set(JAVA_INT, reqOff + 0, GFX_MAGIC);
        win.set(JAVA_INT, reqOff + 4, 1);
        win.set(JAVA_INT, reqOff + 8, GFX_OP_UNIFIED_SCENE);
        win.set(JAVA_INT, reqOff + 12, GFX_F_HDR_F16 | GFX_F_WORLD_RESIDENT);
        win.set(JAVA_INT, reqOff + 16, rw);
        win.set(JAVA_INT, reqOff + 20, rh);
        win.set(JAVA_INT, reqOff + 32, (int) reqLen);
        win.set(JAVA_INT, reqOff + 36, (int) outLen);
        for (int i = 0; i < 16; i++) {
            win.set(JAVA_FLOAT, reqOff + 64L + (long) i * 4L, TMP_MVP_ARR[i]);
        }
        win.set(JAVA_FLOAT, reqOff + 144, fwd.x());
        win.set(JAVA_FLOAT, reqOff + 148, fwd.y());
        win.set(JAVA_FLOAT, reqOff + 152, fwd.z());
        win.set(JAVA_FLOAT, reqOff + 160, rx * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 164, ry * tanHalfH);
        win.set(JAVA_FLOAT, reqOff + 168, rz * tanHalfH);
        /* Negate cam_up for RenderPearl OpenGL bottom-up writeToTexture row-0 = bottom! */
        win.set(JAVA_FLOAT, reqOff + 176, -up.x() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 180, -up.y() * tanHalfV);
        win.set(JAVA_FLOAT, reqOff + 184, -up.z() * tanHalfV);

        /* Unified Scene Uniforms (256 B at reqOff + 192) */
        long uOff = reqOff + 192L;
        int dimId = MvexWorldCache.dimensionId(level);
        int maxDist = Math.min(352, WORLD.getRadiusChunks() * 16);
        int lodDist = Math.min(maxDist - 16, 112);

        win.set(JAVA_INT, uOff + 0, originBx);
        win.set(JAVA_INT, uOff + 4, originBy);
        win.set(JAVA_INT, uOff + 8, originBz);
        win.set(JAVA_INT, uOff + 12, dimId);
        win.set(JAVA_INT, uOff + 16, shaderFlags);
        win.set(JAVA_INT, uOff + 20, ATLAS.matGen());
        win.set(JAVA_INT, uOff + 24, ATLAS.atlasGen());
        win.set(JAVA_INT, uOff + 28, ATLAS.partGen());
        win.set(JAVA_INT, uOff + 32, ATLAS.biomeGen());
        win.set(JAVA_INT, uOff + 36, maxDist);
        win.set(JAVA_INT, uOff + 40, lodDist);
        win.set(JAVA_INT, uOff + 44, (int) (level.getOverworldClockTime() & 0x7FFFFFFFL));
        win.set(JAVA_INT, uOff + 48, (int) ov.quadsOff());
        win.set(JAVA_INT, uOff + 52, ov.nQuads());
        win.set(JAVA_INT, uOff + 56, (int) ov.partsOff());
        win.set(JAVA_INT, uOff + 60, ov.nParts());

        /* Exact Iris + Lux_v1.2 sunPathRotation = -40.0 deg celestial vector! */
        long dayTicks = level.getOverworldClockTime() % 24000L;
        if (dayTicks < 0L) dayTicks += 24000L;
        double timeAngle = (double) dayTicks / 24000.0;
        double ang = timeAngle - 0.25;
        ang = ang - Math.floor(ang);
        ang = (ang + (Math.cos(ang * Math.PI) * -0.5 + 0.5 - ang) / 3.0) * (Math.PI * 2.0);
        double rotRad = Math.toRadians(-40.0);
        double rotCos = Math.cos(rotRad);
        double rotSinNeg = -Math.sin(rotRad);
        float sx = (float) (-Math.sin(ang));
        float sy = (float) (Math.cos(ang) * rotCos);
        float sz = (float) (Math.cos(ang) * rotSinNeg);
        float sLen = (float) Math.sqrt(sx * sx + sy * sy + sz * sz);
        if (sLen > 1e-5f) { sx /= sLen; sy /= sLen; sz /= sLen; }
        float dayF = Math.max(0.0f, Math.min(1.0f, (sy + 0.05f) * 10.0f));
        float worldSec = (float) ((System.nanoTime() - START_NS) * 1e-9);

        win.set(JAVA_FLOAT, uOff + 64, sx);
        win.set(JAVA_FLOAT, uOff + 68, sy);
        win.set(JAVA_FLOAT, uOff + 72, sz);
        win.set(JAVA_FLOAT, uOff + 76, sy);
        win.set(JAVA_FLOAT, uOff + 80, 1.0f);
        win.set(JAVA_FLOAT, uOff + 84, 0.96f);
        win.set(JAVA_FLOAT, uOff + 88, 0.90f);
        win.set(JAVA_FLOAT, uOff + 92, dayF);
        win.set(JAVA_FLOAT, uOff + 96, 0.1417f);
        win.set(JAVA_FLOAT, uOff + 100, 0.3937f);
        win.set(JAVA_FLOAT, uOff + 104, 0.7443f);
        win.set(JAVA_FLOAT, uOff + 108, 1.0f / (float) Math.max(64, maxDist));
        win.set(JAVA_FLOAT, uOff + 112, 0.2784f);
        win.set(JAVA_FLOAT, uOff + 116, 0.5765f);
        win.set(JAVA_FLOAT, uOff + 120, 0.8588f);
        win.set(JAVA_FLOAT, uOff + 124, worldSec);

        /* Weather, exact eyeBrightnessSmooth (eBS), isEyeInWater (0/1/2), MobEffects & Nether 5-biome color */
        float rain = level.getRainLevel(1.0f);
        float thunder = level.getThunderLevel(1.0f);
        BlockPos camBp = BlockPos.containing(pos.x, pos.y, pos.z);
        FluidState camFluid = level.getFluidState(camBp);
        boolean inLava = camFluid.is(Fluids.LAVA) || camFluid.is(Fluids.FLOWING_LAVA);
        boolean inWater = !camFluid.isEmpty() && !inLava;
        float underwater = inWater ? 1.0f : 0.0f;
        float heldLight = computeHeldLight(mc.player);

        float targetSky = Math.max(0.0f, Math.min(1.0f, level.getBrightness(LightLayer.SKY, camBp) / 15.0f));
        smoothEyeSky = smoothEyeSky * 0.92f + targetSky * 0.08f;

        float blindFactor = 0.0f;
        float nightVision = 0.0f;
        if (mc.player != null) {
            if (mc.player.hasEffect(MobEffects.BLINDNESS) || mc.player.hasEffect(MobEffects.DARKNESS)) blindFactor = 0.85f;
            if (mc.player.hasEffect(MobEffects.NIGHT_VISION)) nightVision = 1.0f;
        }
        int netherAbgr = netherBiomeColorAbgr(level, camBp);
        int luxFlags = (inWater ? 1 : 0) | (inLava ? 2 : 0) | 4; /* bit 2: AURORA_ALLOWED */
        float gammaOpt = 1.0f;
        try {
            gammaOpt = mc.options.gamma().get().floatValue();
        } catch (RuntimeException ignored) {}

        win.set(JAVA_FLOAT, uOff + 128, rain);
        win.set(JAVA_FLOAT, uOff + 132, thunder);
        win.set(JAVA_FLOAT, uOff + 136, underwater);
        win.set(JAVA_FLOAT, uOff + 140, heldLight);
        win.set(JAVA_FLOAT, uOff + 144, fracX);
        win.set(JAVA_FLOAT, uOff + 148, fracY);
        win.set(JAVA_FLOAT, uOff + 152, fracZ);
        win.set(JAVA_FLOAT, uOff + 156, tanHalfV);

        /* Targeted block wireframe outline (Minecraft.hitResult) */
        HitResult hit = mc.hitResult;
        if (hit instanceof BlockHitResult bhr && hit.getType() == HitResult.Type.BLOCK) {
            BlockPos bp = bhr.getBlockPos();
            win.set(JAVA_INT, uOff + 160, bp.getX());
            win.set(JAVA_INT, uOff + 164, bp.getY());
            win.set(JAVA_INT, uOff + 168, bp.getZ());
            win.set(JAVA_INT, uOff + 172, 1);
        }

        win.set(JAVA_FLOAT, uOff + 176, fwd.x());
        win.set(JAVA_FLOAT, uOff + 180, fwd.y());
        win.set(JAVA_FLOAT, uOff + 184, fwd.z());
        win.set(JAVA_FLOAT, uOff + 188, (2.0f * tanHalfV) / (float) rh);

        /* CL 3: Lux Clouds + Water + Exact Lux/Iris Environment Uniforms (uOff + 192..255) */
        win.set(JAVA_FLOAT, uOff + 192, 192.0f);
        win.set(JAVA_FLOAT, uOff + 196, 214.0f);
        win.set(JAVA_FLOAT, uOff + 200, 0.54f);
        win.set(JAVA_FLOAT, uOff + 204, 0.75f); /* Lux VOLUMETRIC_FOG_STRENGTH */
        win.set(JAVA_FLOAT, uOff + 208, 0.26f);
        win.set(JAVA_FLOAT, uOff + 212, 0.11f);
        win.set(JAVA_FLOAT, uOff + 216, 0.055f);
        win.set(JAVA_FLOAT, uOff + 220, 0.045f);
        win.set(JAVA_FLOAT, uOff + 224, (float) timeAngle);
        win.set(JAVA_FLOAT, uOff + 228, smoothEyeSky);
        win.set(JAVA_FLOAT, uOff + 232, blindFactor);
        win.set(JAVA_FLOAT, uOff + 236, nightVision);
        win.set(JAVA_INT,   uOff + 240, netherAbgr);
        win.set(JAVA_INT,   uOff + 244, luxFlags);
        win.set(JAVA_FLOAT, uOff + 248, (float) maxDist);
        win.set(JAVA_FLOAT, uOff + 252, gammaOpt);

        /* worker.S .Lreq_gfx: n=scratchBytes (>0), in_off=outLen, out_off=outOff, aux_off=reqOff, aux_len=reqLen */
        long scratchBytes = 4096L + (long) ov.nQuads() * 128L + (long) ov.nParts() * 32L;
        long seq = gfxCard.ringSubmit(slot, Pvc.K_MC_GFX, 119, scratchBytes, outLen, outOff, reqOff, reqLen);
        Pvc.Reply rep = gfxCard.ringWait(slot, seq, 5.0);
        if (rep.status() != 0) {
            throw new IllegalStateException("mvex-gfx: GFX_OP_UNIFIED_SCENE failed status=" + rep.status()
                + " knc=" + rw + "x" + rh + " quads=" + ov.nQuads() + " parts=" + ov.nParts());
        }

        /* Stage 6: 8-Physical-Core Pure-VEX Lux_v1.2 Post-Processor (Bloom + Auto-Exposure + TonemapPrism2024 + Vignette + IEC sRGB + ColorGrade + Sharpen2 + 2x Upscale) */
        long tPost0 = System.nanoTime();
        MemorySegment srcR = win.asSlice(outOff + 64L, planeBytes);
        MemorySegment srcG = win.asSlice(outOff + 64L + planeBytes, planeBytes);
        MemorySegment srcB = win.asSlice(outOff + 64L + 2L * planeBytes, planeBytes);
        float bloomStr = bloomEnabled ? 0.28f : 0.0f;
        float sharpStr = (effScale >= 2) ? 0.50f : 0.35f;
        gfxCard.hdrF16Post(fbImage.getPointer(), srcR, srcG, srcB, rw, rh, tw, th,
            0.0f, bloomStr, sharpStr, 2);
        long tPost1 = System.nanoTime();

        /* Single 2D blit onto MainRenderTarget (zero GPU 3D passes!) */
        CommandEncoder encoder = RenderSystem.getDevice().createCommandEncoder();
        encoder.writeToTexture(colorTex, fbImage, 0, 0, 0, 0);

        long tEnd = System.nanoTime();
        totalFrames++;
        lastCompMs = rep.computeNs() * 1e-6;
        lastPostMs = (tPost1 - tPost0) * 1e-6;
        lastTotalMs = (tEnd - tStart) * 1e-6;
        if ((totalFrames & 31L) == 1L) {
            lastAvgLanes = gfxCard.readPmu().avgActiveLanes();
        }
        if (totalFrames == 1L) {
            LOG.info("phioffload-gfx: FIRST COMPLETE 6-STAGE MVEX FRAME! preset={} knc={}x{}->win={}x{} secs={} tiles={} quads={} parts={} comp={}ms 8c_post={}ms tot={}ms",
                presetName, rw, rh, tw, th, WORLD.activeRingSections(), ATLAS.tileCount(), ov.nQuads(), ov.nParts(),
                String.format("%.2f", lastCompMs), String.format("%.2f", lastPostMs), String.format("%.2f", lastTotalMs));
        }
        activeThisFrame = true;
        return true;
    }

    /** Exact Lux_v1.2 lib/color/netherColor.glsl 5-biome packed 0xFFBBGGRR color. */
    private static int netherBiomeColorAbgr(ClientLevel level, BlockPos pos) {
        try {
            var keyOpt = level.getBiome(pos).unwrapKey();
            if (keyOpt.isPresent()) {
                String p = keyOpt.get().identifier().getPath();
                if (p.contains("soul_sand")) return 0xFFBF9966; /* (102, 153, 191) */
                if (p.contains("crimson"))   return 0xFF232DF5; /* (245,  45,  35) */
                if (p.contains("warped"))    return 0xFFAFBE23; /* ( 35, 190, 175) */
                if (p.contains("basalt"))    return 0xFFAA9696; /* (150, 150, 170) */
            }
        } catch (RuntimeException ignored) {}
        return 0xFF0C3CFF; /* Nether Wastes (255, 60, 12) */
    }

    private static float computeHeldLight(LocalPlayer p) {
        if (p == null) return 0.0f;
        float a = itemLight(p.getMainHandItem());
        float b = itemLight(p.getOffhandItem());
        return Math.max(a, b);
    }

    private static float itemLight(ItemStack st) {
        if (st == null || st.isEmpty()) return 0.0f;
        if (st.is(Items.TORCH) || st.is(Items.SOUL_TORCH) || st.is(Items.LANTERN)
            || st.is(Items.SOUL_LANTERN) || st.is(Items.GLOWSTONE) || st.is(Items.LAVA_BUCKET)
            || st.is(Items.JACK_O_LANTERN) || st.is(Items.SEA_LANTERN) || st.is(Items.SHROOMLIGHT)) {
            return 1.0f;
        }
        return 0.0f;
    }
}
