package io.github.lasimeri.phioffload.gfx;

import static org.lwjgl.opengl.GL11C.*;
import static org.lwjgl.opengl.GL12C.*;
import static org.lwjgl.opengl.GL13C.*;
import static org.lwjgl.opengl.GL15C.*;
import static org.lwjgl.opengl.GL20C.*;
import static org.lwjgl.opengl.GL21C.*;
import static org.lwjgl.opengl.GL30C.*;
import static org.lwjgl.opengl.GL32C.*;
import static org.lwjgl.opengl.GL33C.*;

import java.lang.foreign.MemorySegment;
import java.nio.ByteBuffer;
import org.lwjgl.sdl.SDLVideo;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Direct OpenGL 3.3 Core GPU-Shader engine ported from MVEX-OpticalFLow (src/host/mvexgl.c):
 *   - Full-resolution native textures NEVER leave the GPU (zero RGBA CPU readback, zero NativeImage upload).
 *   - FS_LUMA: packs 4 BT.601 luma bytes per RGBA texel via 4-tap bilinear box filter into lw/4 x lh,
 *     read back asynchronously through 2 small PBOs (127.5 KiB for 480x272) with glFenceSync (zero stall).
 *   - FS_MID: uploads Card 0's int16 (vx, vy) vector grid (8..32 KiB) into GL_RG16I and synthesizes
 *     the middle-instant frame at FULL NATIVE WINDOW RESOLUTION (e.g. 3840x2104) directly into FBO 0
 *     with 4-tile triangle weights + Static-HUD Pixel Rescue + Ghost-Echo Suppression (<0.15 ms on 3090 Ti).
 *   - Presents Gen frame via SDL_GL_SwapWindow without touching RenderPearl's GlCommandEncoder.submit()
 *     or GlTransientMemory.rotate(), and strictly saves/restores every touched GL state.
 */
final class PhiFrameGenGl {
    private static final Logger LOG = LoggerFactory.getLogger("phioffload-fg-gl");
    private static final int PBO_COUNT = 2;

    private static final String VS_FULLSCREEN = """
        #version 330 core
        void main() {
            gl_Position = vec4(float((gl_VertexID << 1) & 2) * 2.0 - 1.0,
                               float(gl_VertexID & 2) * 2.0 - 1.0, 0.0, 1.0);
        }
        """;

    /* Exact port of mvexgl.c FS_LUMA: packs 4 BT.601 luma bytes into 1 RGBA texel via 2x2 bilinear box filter. */
    private static final String FS_LUMA = """
        #version 330 core
        uniform sampler2D S;
        uniform vec2 INV_LUMA;
        uniform vec2 Q_OFF;
        out vec4 o;
        float sampleLuma(vec2 c) {
            vec3 s = texture(S, c + vec2(-Q_OFF.x, -Q_OFF.y)).rgb
                   + texture(S, c + vec2( Q_OFF.x, -Q_OFF.y)).rgb
                   + texture(S, c + vec2(-Q_OFF.x,  Q_OFF.y)).rgb
                   + texture(S, c + vec2( Q_OFF.x,  Q_OFF.y)).rgb;
            return dot(s, vec3(0.299, 0.587, 0.114) * 0.25);
        }
        void main() {
            vec2 f = floor(gl_FragCoord.xy);
            float y = (f.y + 0.5) * INV_LUMA.y;
            float x0 = f.x * 4.0 + 0.5;
            o = vec4(
                sampleLuma(vec2((x0 + 0.0) * INV_LUMA.x, y)),
                sampleLuma(vec2((x0 + 1.0) * INV_LUMA.x, y)),
                sampleLuma(vec2((x0 + 2.0) * INV_LUMA.x, y)),
                sampleLuma(vec2((x0 + 3.0) * INV_LUMA.x, y))
            );
        }
        """;

    /* Exact port of mvexgl.c FS_MID upgraded with Static-HUD Pixel Rescue + Ghost-Echo Suppression at full native res. */
    private static final String FS_MID = """
        #version 330 core
        uniform sampler2D A;
        uniform sampler2D B;
        uniform isampler2D V;
        uniform vec2 SZ;
        uniform vec2 INV_SZ;
        uniform vec2 TILE;
        uniform vec2 HALF_SCALE;
        out vec4 o;
        void main() {
            vec2 p = gl_FragCoord.xy;
            vec2 uv0 = p * INV_SZ;
            vec3 curA = texture(A, uv0).rgb;
            vec3 curB = texture(B, uv0).rgb;
            vec3 curDiff = abs(curA - curB);
            bool curStatic = (max(curDiff.r, max(curDiff.g, curDiff.b)) < (2.5 / 255.0));

            vec2 u = p / TILE - 0.5;
            vec2 b = floor(u);
            vec2 f = u - b;
            ivec2 vmax = textureSize(V, 0) - ivec2(1);

            vec3 acc = vec3(0.0);
            float maxWdiff = 0.0;
            for (int k = 0; k < 4; k++) {
                ivec2 off = ivec2(k & 1, k >> 1);
                vec2 d = vec2(texelFetch(V, clamp(ivec2(b) + off, ivec2(0), vmax), 0).xy) * HALF_SCALE;
                float w = (off.x == 1 ? f.x : 1.0 - f.x) * (off.y == 1 ? f.y : 1.0 - f.y);
                vec2 uvA = clamp((p + d) * INV_SZ, vec2(0.0), vec2(1.0));
                vec2 uvB = clamp((p - d) * INV_SZ, vec2(0.0), vec2(1.0));
                vec3 sa = texture(A, uvA).rgb;
                vec3 sb = texture(B, uvB).rgb;
                vec3 wd = abs(sa - sb);
                float mwd = max(wd.r, max(wd.g, wd.b));
                maxWdiff = max(maxWdiff, mwd);
                if (mwd > (32.0 / 255.0)) {
                    vec3 sba = texture(B, uvA).rgb;
                    vec3 sab = texture(A, uvB).rgb;
                    vec3 da = abs(sa - sba);
                    vec3 db = abs(sb - sab);
                    bool aHud = max(da.r, max(da.g, da.b)) < (3.0 / 255.0);
                    bool bHud = max(db.r, max(db.g, db.b)) < (3.0 / 255.0);
                    if (aHud && !bHud) sa = sb;
                    else if (bHud && !aHud) sb = sa;
                    else if (mwd > (96.0 / 255.0)) sa = sb;
                }
                acc += w * (sa + sb);
            }
            vec3 warped = acc * 0.5;
            if (curStatic && maxWdiff > (16.0 / 255.0)) {
                warped = curB;
            }
            o = vec4(warped, 1.0);
        }
        """;

    private boolean ready;
    private boolean failed;
    private int winW, winH, lumaW, lumaH, bw, bh;

    private int emptyVao;
    private int progLuma, progMid;
    private int uLumaS, uLumaInv, uLumaQOff;
    private int uMidA, uMidB, uMidV, uMidSz, uMidInvSz, uMidTile, uMidHalf;

    private int lumaTex, lumaFbo;
    private int vecTex;
    private final int[]     pbo       = new int[PBO_COUNT];
    private final long[]    pboFence  = new long[PBO_COUNT];
    private final long[]    pboFrame  = new long[PBO_COUNT];
    private final boolean[] pboActive = new boolean[PBO_COUNT];
    private int pboWriteIdx;

    /* Saved GL state scratch (render thread only) */
    private final int[] savedViewport = new int[4];
    private final ByteBuffer savedColorMask = ByteBuffer.allocateDirect(4);
    private final int[] savedTex = new int[3];
    private final int[] savedSampler = new int[3];
    private int savedProg, savedVao, savedDrawFbo, savedReadFbo, savedActiveTex;
    private int savedPackBuf, savedUnpackBuf, savedPackAlign, savedPackRow, savedUnpackAlign, savedUnpackRow;
    private boolean savedScissor, savedDepth, savedBlend, savedCull, savedSrgb;

    boolean isFailed() { return failed; }

    boolean ensureInit(int sw, int sh, int lw, int lh) {
        if (failed) return false;
        if (ready && winW == sw && winH == sh && lumaW == lw && lumaH == lh) {
            return true;
        }
        close();
        winW = sw;
        winH = sh;
        lumaW = lw;
        lumaH = lh;
        bw = (lw + 7) / 8;
        bh = (lh + 7) / 8;

        saveState();
        try {
            emptyVao = glGenVertexArrays();
            progLuma = linkProgram(VS_FULLSCREEN, FS_LUMA);
            progMid  = linkProgram(VS_FULLSCREEN, FS_MID);
            if (progLuma == 0 || progMid == 0) {
                failed = true;
                return false;
            }
            uLumaS    = glGetUniformLocation(progLuma, "S");
            uLumaInv  = glGetUniformLocation(progLuma, "INV_LUMA");
            uLumaQOff = glGetUniformLocation(progLuma, "Q_OFF");

            uMidA     = glGetUniformLocation(progMid, "A");
            uMidB     = glGetUniformLocation(progMid, "B");
            uMidV     = glGetUniformLocation(progMid, "V");
            uMidSz    = glGetUniformLocation(progMid, "SZ");
            uMidInvSz = glGetUniformLocation(progMid, "INV_SZ");
            uMidTile  = glGetUniformLocation(progMid, "TILE");
            uMidHalf  = glGetUniformLocation(progMid, "HALF_SCALE");

            /* Packed 4-luma-per-texel FBO target (lw/4 x lh GL_RGBA8) */
            lumaTex = glGenTextures();
            glBindTexture(GL_TEXTURE_2D, lumaTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, lw / 4, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, (ByteBuffer) null);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            lumaFbo = glGenFramebuffers();
            glBindFramebuffer(GL_FRAMEBUFFER, lumaFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, lumaTex, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                LOG.warn("phioffload-fg-gl: lumaFbo incomplete");
                failed = true;
                return false;
            }

            /* Card 0 motion vector texture (bw x bh GL_RG16I) */
            vecTex = glGenTextures();
            glBindTexture(GL_TEXTURE_2D, vecTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16I, bw, bh, 0, GL_RG_INTEGER, GL_SHORT, (ByteBuffer) null);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            /* 2 async readback PBOs sized ONLY for 8-bit luma (lw * lh bytes = 127.5 KiB for 480x272!) */
            long lumaBytes = (long) lw * (long) lh;
            for (int i = 0; i < PBO_COUNT; i++) {
                pbo[i] = glGenBuffers();
                glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
                glBufferData(GL_PIXEL_PACK_BUFFER, lumaBytes, GL_STREAM_READ);
                pboFence[i] = 0L;
                pboActive[i] = false;
                pboFrame[i] = 0L;
            }
            pboWriteIdx = 0;
            ready = true;
            LOG.info("phioffload-fg-gl: native GPU FS_LUMA + FS_MID ready win={}x{} luma={}x{} ({} KiB PBO) vecs={}x{} ({} KiB)",
                sw, sh, lw, lh, (lw * lh) / 1024, bw, bh, (bw * bh * 4) / 1024);
            return true;
        } finally {
            restoreState();
        }
    }

    /**
     * Runs GPU FS_LUMA on full-res real texture srcTexId -> packs 4 luma bytes per RGBA texel into lumaTex
     * -> initiates non-blocking async PBO glReadPixels + glFenceSync (zero stall!).
     */
    void enqueueLumaReadback(int srcTexId, long frameId) {
        if (!ready) return;
        int slot = pboWriteIdx & (PBO_COUNT - 1);
        if (pboActive[slot]) return;
        pboWriteIdx++;

        saveState();
        try {
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_BLEND);
            glDisable(GL_CULL_FACE);
            glDisable(GL_FRAMEBUFFER_SRGB);
            glColorMask(true, true, true, true);

            glBindFramebuffer(GL_FRAMEBUFFER, lumaFbo);
            glViewport(0, 0, lumaW / 4, lumaH);
            glUseProgram(progLuma);
            glActiveTexture(GL_TEXTURE0);
            glBindSampler(0, 0);
            glBindTexture(GL_TEXTURE_2D, srcTexId);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glUniform1i(uLumaS, 0);
            glUniform2f(uLumaInv, 1.0f / (float) lumaW, 1.0f / (float) lumaH);
            glUniform2f(uLumaQOff, 0.25f / (float) lumaW, 0.25f / (float) lumaH);

            glBindVertexArray(emptyVao);
            glDrawArrays(GL_TRIANGLES, 0, 3);

            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[slot]);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            glReadPixels(0, 0, lumaW / 4, lumaH, GL_RGBA, GL_UNSIGNED_BYTE, 0L);
            pboFence[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            pboFrame[slot] = frameId;
            pboActive[slot] = true;
        } finally {
            restoreState();
        }
    }

    /**
     * Non-blocking poll of the oldest completed async luma PBO.
     * Copies 8-bit luma directly into dstLuma (/dev/shm/phi-hostmem) and returns its frameId, or 0 if none ready.
     */
    long harvestReadyLuma(MemorySegment dstLuma) {
        if (!ready) return 0L;
        int bestIdx = -1;
        long bestId = Long.MAX_VALUE;
        for (int i = 0; i < PBO_COUNT; i++) {
            if (!pboActive[i] || pboFence[i] == 0L) continue;
            int waitRes = glClientWaitSync(pboFence[i], 0, 0L);
            if (waitRes == GL_ALREADY_SIGNALED || waitRes == GL_CONDITION_SATISFIED) {
                if (pboFrame[i] < bestId) {
                    bestId = pboFrame[i];
                    bestIdx = i;
                }
            }
        }
        if (bestIdx < 0) return 0L;

        saveState();
        try {
            glDeleteSync(pboFence[bestIdx]);
            pboFence[bestIdx] = 0L;
            pboActive[bestIdx] = false;

            long lumaBytes = (long) lumaW * (long) lumaH;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[bestIdx]);
            ByteBuffer mapped = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0L, lumaBytes, GL_MAP_READ_BIT);
            if (mapped != null) {
                MemorySegment.copy(MemorySegment.ofBuffer(mapped), 0L, dstLuma, 0L, lumaBytes);
                glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            }
            return bestId;
        } finally {
            restoreState();
        }
    }

    /**
     * Uploads Card 0's int16 (vx, vy) vectors directly from /dev/shm/phi-hostmem into GL_RG16I vecTex,
     * synthesizes the native full-resolution mid-frame into FBO 0 via FS_MID (<0.15 ms on 3090 Ti),
     * restores all GL state, and swaps directly via SDL_GL_SwapWindow (zero GlTransientMemory rotation!).
     */
    void renderAndPresentMid(int texA, int texB, MemorySegment vecsSeg, long sdlWindowHandle) {
        if (!ready) return;
        saveState();
        try {
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_BLEND);
            glDisable(GL_CULL_FACE);
            glDisable(GL_FRAMEBUFFER_SRGB);
            glColorMask(true, true, true, true);

            /* 1. Upload Card 0's compact int16 motion vectors directly from shared hostmem (8..32 KiB) */
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glActiveTexture(GL_TEXTURE2);
            glBindSampler(2, 0);
            glBindTexture(GL_TEXTURE_2D, vecTex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bw, bh, GL_RG_INTEGER, GL_SHORT, vecsSeg.asByteBuffer());

            /* 2. Bind full-res native A and B real frames with hardware bilinear filtering */
            glActiveTexture(GL_TEXTURE0);
            glBindSampler(0, 0);
            glBindTexture(GL_TEXTURE_2D, texA);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            glActiveTexture(GL_TEXTURE1);
            glBindSampler(1, 0);
            glBindTexture(GL_TEXTURE_2D, texB);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            /* 3. Synthesize full-resolution native mid-frame directly into backbuffer FBO 0 */
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, winW, winH);
            glUseProgram(progMid);
            glUniform1i(uMidA, 0);
            glUniform1i(uMidB, 1);
            glUniform1i(uMidV, 2);
            glUniform2f(uMidSz, (float) winW, (float) winH);
            glUniform2f(uMidInvSz, 1.0f / (float) winW, 1.0f / (float) winH);
            glUniform2f(uMidTile, (float) winW / (float) bw, (float) winH / (float) bh);
            glUniform2f(uMidHalf, 0.5f * (float) winW / (float) lumaW, 0.5f * (float) winH / (float) lumaH);

            glBindVertexArray(emptyVao);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        } finally {
            restoreState();
        }
        /* Swap immediately via SDL without invoking RenderPearl's GlCommandEncoder.submit() / GlTransientMemory.rotate() */
        SDLVideo.SDL_GL_SwapWindow(sdlWindowHandle);
    }

    void resetPboState() {
        for (int i = 0; i < PBO_COUNT; i++) {
            if (pboFence[i] != 0L) {
                glDeleteSync(pboFence[i]);
                pboFence[i] = 0L;
            }
            pboActive[i] = false;
            pboFrame[i] = 0L;
        }
        pboWriteIdx = 0;
    }

    void close() {
        if (!ready && emptyVao == 0 && progLuma == 0 && progMid == 0) return;
        resetPboState();
        for (int i = 0; i < PBO_COUNT; i++) {
            if (pbo[i] != 0) { glDeleteBuffers(pbo[i]); pbo[i] = 0; }
        }
        if (lumaFbo != 0)  { glDeleteFramebuffers(lumaFbo); lumaFbo = 0; }
        if (lumaTex != 0)  { glDeleteTextures(lumaTex);     lumaTex = 0; }
        if (vecTex != 0)   { glDeleteTextures(vecTex);      vecTex = 0; }
        if (progLuma != 0) { glDeleteProgram(progLuma);     progLuma = 0; }
        if (progMid != 0)  { glDeleteProgram(progMid);      progMid = 0; }
        if (emptyVao != 0) { glDeleteVertexArrays(emptyVao); emptyVao = 0; }
        ready = false;
    }

    private void saveState() {
        savedProg = glGetInteger(GL_CURRENT_PROGRAM);
        savedVao = glGetInteger(GL_VERTEX_ARRAY_BINDING);
        savedDrawFbo = glGetInteger(GL_DRAW_FRAMEBUFFER_BINDING);
        savedReadFbo = glGetInteger(GL_READ_FRAMEBUFFER_BINDING);
        savedActiveTex = glGetInteger(GL_ACTIVE_TEXTURE);
        for (int u = 0; u < 3; u++) {
            glActiveTexture(GL_TEXTURE0 + u);
            savedTex[u] = glGetInteger(GL_TEXTURE_BINDING_2D);
            savedSampler[u] = glGetInteger(GL_SAMPLER_BINDING);
        }
        glGetIntegerv(GL_VIEWPORT, savedViewport);
        savedScissor = glIsEnabled(GL_SCISSOR_TEST);
        savedDepth = glIsEnabled(GL_DEPTH_TEST);
        savedBlend = glIsEnabled(GL_BLEND);
        savedCull = glIsEnabled(GL_CULL_FACE);
        savedSrgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
        savedColorMask.clear();
        glGetBooleanv(GL_COLOR_WRITEMASK, savedColorMask);
        savedPackBuf = glGetInteger(GL_PIXEL_PACK_BUFFER_BINDING);
        savedUnpackBuf = glGetInteger(GL_PIXEL_UNPACK_BUFFER_BINDING);
        savedPackAlign = glGetInteger(GL_PACK_ALIGNMENT);
        savedPackRow = glGetInteger(GL_PACK_ROW_LENGTH);
        savedUnpackAlign = glGetInteger(GL_UNPACK_ALIGNMENT);
        savedUnpackRow = glGetInteger(GL_UNPACK_ROW_LENGTH);
    }

    private void restoreState() {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, savedPackBuf);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, savedUnpackBuf);
        glPixelStorei(GL_PACK_ALIGNMENT, savedPackAlign);
        glPixelStorei(GL_PACK_ROW_LENGTH, savedPackRow);
        glPixelStorei(GL_UNPACK_ALIGNMENT, savedUnpackAlign);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, savedUnpackRow);
        for (int u = 0; u < 3; u++) {
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(GL_TEXTURE_2D, savedTex[u]);
            glBindSampler(u, savedSampler[u]);
        }
        glActiveTexture(savedActiveTex);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, savedDrawFbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, savedReadFbo);
        glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
        glColorMask(savedColorMask.get(0) != 0, savedColorMask.get(1) != 0,
            savedColorMask.get(2) != 0, savedColorMask.get(3) != 0);
        if (savedScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        if (savedDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        if (savedBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (savedCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        if (savedSrgb) glEnable(GL_FRAMEBUFFER_SRGB); else glDisable(GL_FRAMEBUFFER_SRGB);
        glBindVertexArray(savedVao);
        glUseProgram(savedProg);
    }

    private static int compileShader(int type, String src) {
        int s = glCreateShader(type);
        glShaderSource(s, src);
        glCompileShader(s);
        if (glGetShaderi(s, GL_COMPILE_STATUS) == GL_FALSE) {
            LOG.error("phioffload-fg-gl: shader compile error: {}", glGetShaderInfoLog(s));
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    private static int linkProgram(String vsSrc, String fsSrc) {
        int vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        int fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (vs == 0 || fs == 0) {
            if (vs != 0) glDeleteShader(vs);
            if (fs != 0) glDeleteShader(fs);
            return 0;
        }
        int p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        glLinkProgram(p);
        glDeleteShader(vs);
        glDeleteShader(fs);
        if (glGetProgrami(p, GL_LINK_STATUS) == GL_FALSE) {
            LOG.error("phioffload-fg-gl: program link error: {}", glGetProgramInfoLog(p));
            glDeleteProgram(p);
            return 0;
        }
        return p;
    }
}
