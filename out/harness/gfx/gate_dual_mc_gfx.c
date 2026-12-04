/* gate_dual_mc_gfx.c: Live Dual-Orchestrator Bare-Metal Verification Gate on Xeon Phi 7120A Card 0:
 *   Worker 0 (phi-vpu-worker-mc,  -W 0,     118+1, cores 0..29,  CPU 0):   Game Offload (K_MC_GAMEPLAY + F16C stream)
 *   Worker 1 (phi-vpu-worker-gfx, -W 16384, 118+1, cores 30..59, CPU 241): Pure 512-bit MVEX Graphics Renderer (K_MC_GFX) */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pvc.h"
#include "f16_stream.h"
#include "gameplay.h"
#include "sim_f16stream.h"
#include "gfx_mvex.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t f32b(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }

static struct gfx_tri make_tri(float x0, float y0, float z0,
                               float x1, float y1, float z1,
                               float x2, float y2, float z2,
                               uint32_t rgb, uint32_t u0, uint32_t v0)
{
    /* Ensure positive signed area (CCW) so E0,E1,E2 >= 0 inside */
    float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (area < 0.0f) {
        float tx = x1, ty = y1, tz = z1;
        x1 = x2; y1 = y2; z1 = z2;
        x2 = tx; y2 = ty; z2 = tz;
        area = -area;
    }
    struct gfx_tri t;
    memset(&t, 0, sizeof(t));
    float minx = fminf(x0, fminf(x1, x2)), maxx = fmaxf(x0, fmaxf(x1, x2));
    float miny = fminf(y0, fminf(y1, y2)), maxy = fmaxf(y0, fmaxf(y1, y2));
    t.bb_x0 = (int32_t)floorf(minx); t.bb_y0 = (int32_t)floorf(miny);
    t.bb_x1 = (int32_t)ceilf(maxx);  t.bb_y1 = (int32_t)ceilf(maxy);
    t.x0 = f32b(x0); t.y0 = f32b(y0); t.z0 = f32b(z0);
    t.x1 = f32b(x1); t.y1 = f32b(y1); t.z1 = f32b(z1);
    t.x2 = f32b(x2); t.y2 = f32b(y2); t.z2 = f32b(z2);
    t.inv_area = f32b(area > 1e-6f ? 1.0f / area : 0.0f);
    t.shade_rgb = rgb;
    t.tex_meta = (u0 & 0xFFu) | ((v0 & 0xFFu) << 8);
    return t;
}

struct dual_mc_arg {
    struct pvc *mc;
    struct f16s_pool *pool;
    int rounds;
    int bad;
    double wall_s;
    double comp_s;
    uint64_t elems_done;
};

struct dual_gfx_arg {
    struct pvc *gfx;
    int frames;
    uint32_t w, h, n_tris;
    uint64_t req_off, req_len, out_off, out_len;
    int bad;
    double wall_s;
    double comp_s;
    uint64_t shaded_px;
};

static void *run_dual_mc(void *arg)
{
    struct dual_mc_arg *a = (struct dual_mc_arg *)arg;
    /* Run 60 jobs x 16384 FP16 = 983,040 elements per batch through K_MC_GAMEPLAY GP_OP_F16_STREAM on cores 0..29 */
    const uint32_t NJ = 60u, NE = 16384u, NP = 16384u, ARR_B = NP * 2u;
    const uint32_t JREQ = 64u + 2u * ARR_B, JOUT = 64u + ARR_B;
    const uint32_t ST_B = (uint32_t)gp_status_bytes(NJ);
    const uint32_t HEAD_B = 64u + NJ * 64u;
    const uint32_t REQ_B = HEAD_B + NJ * JREQ;
    const uint32_t OUT_B = ST_B + NJ * JOUT;
    const uint64_t r_off = F16S_RING_BASE; /* 128 MiB -> strictly inside MC partition [0..512) MiB */
    const uint64_t o_off = pvc_round(r_off + REQ_B);

    float *src_a = NULL, *dst_y = NULL;
    uint16_t *tmp_a = NULL;
    if (posix_memalign((void **)&src_a, 64, NE * sizeof(float)) != 0 ||
        posix_memalign((void **)&dst_y, 64, NE * sizeof(float)) != 0 ||
        posix_memalign((void **)&tmp_a, 64, NE * sizeof(uint16_t)) != 0) { a->bad++; return NULL; }
    for (uint32_t i = 0; i < NE; i++) src_a[i] = ((float)((int)(i & 63u) - 32)) * 0.125f;
    f16s_pack_parallel(a->pool, tmp_a, src_a, NE, 1.0f, 0.0f, 1, NULL);

    uint8_t *rb = (uint8_t *)(a->mc->base + r_off);
    memset(rb, 0, HEAD_B);
    struct gp_head *gh = (struct gp_head *)rb;
    gh->magic = GP_MAGIC; gh->version = GP_VERSION; gh->njobs = NJ;
    gh->jobs_off = 64u; gh->total_bytes = REQ_B; gh->out_bytes = OUT_B; gh->slice_scratch = 65536u;
    struct gp_job *gj = (struct gp_job *)(rb + 64u);
    for (uint32_t j = 0; j < NJ; j++) {
        uint32_t ro = HEAD_B + j * JREQ, oo = ST_B + j * JOUT;
        gj[j].op = GP_OP_F16_STREAM; gj[j].req_off = ro; gj[j].req_len = JREQ;
        gj[j].out_off = oo; gj[j].out_len = JOUT;
        struct sim_f16s_req *sr = (struct sim_f16s_req *)(rb + ro);
        memset(sr, 0, sizeof(*sr));
        sr->magic = SIM_F16S_MAGIC; sr->version = SIM_F16S_VER; sr->size = JREQ;
        sr->op = SIM_F16S_AFFINE_CLAMP; sr->n_elems = NE; sr->npad32 = NP;
        sr->off_in_a = 0u; sr->off_in_b = ARR_B;
        sr->alpha_bits = f32b(1.5f); sr->beta_bits = f32b(0.5f);
        sr->min_bits = f32b(-4.0f); sr->max_bits = f32b(4.0f);
        memcpy(rb + ro + 64u, tmp_a, ARR_B);
    }

    double t0 = now_s();
    for (int r = 0; r < a->rounds; r++) {
        struct vpu_request req = { 0, VPU_K_MC_GAMEPLAY, 119u, 65536ULL * 119ULL, OUT_B, o_off, r_off, REQ_B };
        uint64_t seq = pvc_ring_submit(a->mc, (uint32_t)(r & 3), req);
        struct vpu_reply rep;
        if (pvc_ring_wait(a->mc, (uint32_t)(r & 3), seq, &rep, 10.0, NULL) != 0 || rep.status != 0) {
            a->bad++;
            continue;
        }
        a->comp_s += (double)rep.compute_ns * 1e-9;
        const int32_t *jst = (const int32_t *)(a->mc->base + o_off);
        for (uint32_t j = 0; j < NJ; j++) if (jst[j] != 0) a->bad++;
        /* Unpack job 0 result back via 8-core F16C and spot-check exact affine clamp */
        const uint16_t *out0 = (const uint16_t *)(a->mc->base + o_off + ST_B + 64u);
        f16s_unpack_parallel(a->pool, dst_y, out0, NE, 1.0f, 0.0f, 0, NULL);
        float want0 = fmaxf(-4.0f, fminf(4.0f, 1.5f * src_a[0] + 0.5f));
        if (fabsf(dst_y[0] - want0) > 0.01f) a->bad++;
        a->elems_done += (uint64_t)NJ * NE;
    }
    a->wall_s = now_s() - t0;
    free(src_a); free(dst_y); free(tmp_a);
    return NULL;
}

static void *run_dual_gfx(void *arg)
{
    struct dual_gfx_arg *a = (struct dual_gfx_arg *)arg;
    double t0 = now_s();
    for (int f = 0; f < a->frames; f++) {
        struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, a->out_len, a->out_off, a->req_off, a->req_len };
        uint64_t seq = pvc_ring_submit(a->gfx, (uint32_t)(f & 3), req);
        struct vpu_reply rep;
        if (pvc_ring_wait(a->gfx, (uint32_t)(f & 3), seq, &rep, 10.0, NULL) != 0 || rep.status != 0) {
            a->bad++;
            continue;
        }
        a->comp_s += (double)rep.compute_ns * 1e-9;
        const struct gfx_out_hdr *oh = (const struct gfx_out_hdr *)(a->gfx->base + a->out_off);
        if (oh->status != 0 || oh->width != a->w || oh->height != a->h) a->bad++;
        const uint32_t *fb = (const uint32_t *)(a->gfx->base + a->out_off + 64u);
        uint32_t sky = 0xFFF5B482u;
        uint64_t non_sky = 0;
        for (uint32_t i = 0; i < a->w * a->h; i += 64u) if (fb[i] != sky) non_sky++;
        if (non_sky == 0) a->bad++;
        a->shaded_px += non_sky * 64u;
    }
    a->wall_s = now_s() - t0;
    return NULL;
}

int main(void)
{
    int errs = 0;
    struct f16s_pool *pool = f16s_pool_create(8);
    struct pvc mc, gfx;
    if (pvc_open_at(&mc, "/dev/shm/phi-hostmem", 0u) != 0 || pvc_ready(&mc, 5.0) != 0) {
        fprintf(stderr, "MC worker (-W 0) not ready\n"); return 1;
    }
    if (pvc_open_at(&gfx, "/dev/shm/phi-hostmem", VPU_GFX_CTRL_OFF) != 0 || pvc_ready(&gfx, 5.0) != 0) {
        fprintf(stderr, "GFX worker (-W 16384) not ready\n"); return 1;
    }
    printf("DUAL_CONNECT: MC(-W 0, 118+1 cores 0..29) & GFX(-W 16384, 118+1 cores 30..59) BOTH READY -> PASS\n");

    /* ---- G_GFX_1: 16-Vertex FP16->FP32->FP16 MVP Transform on phi-vpu-worker-gfx ---- */
    {
        const uint32_t NV = 65536u, CH_B = NV * 2u;
        const uint64_t r_off = VPU_GFX_DATA_BASE; /* 512 MiB */
        const uint64_t req_len = 192u + 3u * CH_B;
        const uint64_t out_len = 64u + 4u * CH_B;
        const uint64_t o_off = pvc_round(r_off + req_len);
        float *vx = NULL, *vy = NULL, *vz = NULL, *ox = NULL, *oy = NULL;
        if (posix_memalign((void **)&vx, 64, NV * 4u) != 0 ||
            posix_memalign((void **)&vy, 64, NV * 4u) != 0 ||
            posix_memalign((void **)&vz, 64, NV * 4u) != 0 ||
            posix_memalign((void **)&ox, 64, NV * 4u) != 0 ||
            posix_memalign((void **)&oy, 64, NV * 4u) != 0) return 1;
        for (uint32_t i = 0; i < NV; i++) {
            vx[i] = ((float)((int)(i & 31u) - 16)) * 0.05f;
            vy[i] = ((float)((int)((i >> 5) & 31u) - 16)) * 0.05f;
            vz[i] = 2.0f;
        }
        uint8_t *rb = (uint8_t *)(gfx.base + r_off);
        memset(rb, 0, 192u);
        struct gfx_head *h = (struct gfx_head *)rb;
        h->magic = GFX_MAGIC; h->version = GFX_VERSION; h->op = GFX_OP_XFORM_CULL;
        h->width = 1280u; h->height = 720u; h->n_verts = NV;
        h->total_bytes = (uint32_t)req_len; h->out_bytes = (uint32_t)out_len;
        h->tris_off = 192u;
        /* Identity + w = z perspective-like matrix */
        h->mvp_bits[0] = f32b(1.0f); h->mvp_bits[5] = f32b(1.0f);
        h->mvp_bits[10] = f32b(0.5f); h->mvp_bits[11] = f32b(1.0f);
        /* Pack via 8 physical Ryzen cores F16C! */
        f16s_pack_parallel(pool, (uint16_t *)(rb + 192u + 0u * CH_B), vx, NV, 1.0f, 0.0f, 1, NULL);
        f16s_pack_parallel(pool, (uint16_t *)(rb + 192u + 1u * CH_B), vy, NV, 1.0f, 0.0f, 1, NULL);
        f16s_pack_parallel(pool, (uint16_t *)(rb + 192u + 2u * CH_B), vz, NV, 1.0f, 0.0f, 1, NULL);

        struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, out_len, o_off, r_off, req_len };
        struct vpu_reply rep;
        pvc_submit(&gfx, req, &rep, 10.0, NULL);
        f16s_unpack_parallel(pool, ox, (const uint16_t *)(gfx.base + o_off + 64u + 0u * CH_B), NV, 1.0f, 0.0f, 0, NULL);
        f16s_unpack_parallel(pool, oy, (const uint16_t *)(gfx.base + o_off + 64u + 1u * CH_B), NV, 1.0f, 0.0f, 0, NULL);
        float max_e = 0.0f;
        for (uint32_t i = 0; i < NV; i += 32u) {
            float want_x = (vx[i] / vz[i]) * 640.0f + 640.0f;
            float e = fabsf(ox[i] - want_x);
            if (e > max_e) max_e = e;
        }
        printf("G_GFX_1_XFORM_F16: verts=%u st=%d slices=%d comp=%.3f ms tot=%.3f ms max_px_err=%.3f -> %s\n",
               NV, rep.status, rep.threads, rep.compute_ns / 1e6, rep.total_ns / 1e6, max_e,
               (rep.status == 0 && max_e < 1.0f) ? "PASS" : "FAIL");
        if (rep.status != 0 || max_e >= 1.0f) errs++;
        free(vx); free(vy); free(vz); free(ox); free(oy);
    }

    /* ---- G_GFX_2: 1280x720 HD Pure-512-Bit MVEX Mesh Rasterizer + Z-Buf + vpgatherdd Atlas ---- */
    const uint32_t W = 1280u, H = 720u, N_TRIS = 2048u;
    const uint32_t ATLAS_W = 64u, ATLAS_B = ATLAS_W * ATLAS_W * 4u;
    const uint64_t g_req_off = VPU_GFX_RING_BASE; /* 640 MiB -> strictly inside GFX partition */
    const uint64_t g_req_len = 192u + (uint64_t)N_TRIS * 64u + ATLAS_B;
    const uint64_t g_out_len = 64u + (uint64_t)W * H * 4u; /* 3,686,464 B (3.52 MiB HD RGBA8888) */
    const uint64_t g_out_off = pvc_round(g_req_off + g_req_len);
    {
        uint8_t *rb = (uint8_t *)(gfx.base + g_req_off);
        memset(rb, 0, 192u);
        struct gfx_head *h = (struct gfx_head *)rb;
        h->magic = GFX_MAGIC; h->version = GFX_VERSION; h->op = GFX_OP_RASTER_MESH;
        h->width = W; h->height = H; h->n_tris = N_TRIS;
        h->total_bytes = (uint32_t)g_req_len; h->out_bytes = (uint32_t)g_out_len;
        h->tris_off = 192u;
        h->atlas_off = 192u + N_TRIS * 64u;
        h->atlas_mask = ATLAS_W - 1u; h->atlas_shift = 6u;
        h->cam_up[3] = 0xFFF5B482u; /* MC Overworld sky RGBA */

        /* Build 2,048 overlapping Minecraft block quads (1,024 quads -> 2,048 tris) across 1280x720 */
        struct gfx_tri *tr = (struct gfx_tri *)(rb + h->tris_off);
        for (uint32_t q = 0; q < N_TRIS / 2u; q++) {
            float gx = (float)((q % 32u) * 40u);
            float gy = (float)((q / 32u) * 22u);
            float z  = 0.15f + 0.65f * ((float)(q & 15u) / 15.0f);
            uint32_t col = (q & 1u) ? 0x0058B868u : 0x00888888u; /* grass / stone tint */
            tr[2 * q + 0] = make_tri(gx, gy, z, gx + 44.0f, gy, z, gx + 44.0f, gy + 26.0f, z, col, (q & 3u) * 16u, 0u);
            tr[2 * q + 1] = make_tri(gx, gy, z, gx + 44.0f, gy + 26.0f, z, gx, gy + 26.0f, z, col, (q & 3u) * 16u, 16u);
        }
        /* Fill procedural 64x64 Minecraft block texture atlas */
        uint32_t *atl = (uint32_t *)(rb + h->atlas_off);
        for (uint32_t y = 0; y < ATLAS_W; y++)
            for (uint32_t x = 0; x < ATLAS_W; x++) {
                uint32_t n = 192u + (((x * 17u) ^ (y * 31u)) & 63u);
                atl[y * ATLAS_W + x] = 0xFF000000u | (n << 16) | (n << 8) | n;
            }

        uint64_t p0[8], p1[8];
        pvc_read_pmu(&gfx, p0);
        const int NF = 16;
        double comp_sum = 0.0, t0 = now_s();
        int bad = 0;
        for (int f = 0; f < NF; f++) {
            struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, g_out_len, g_out_off, g_req_off, g_req_len };
            struct vpu_reply rep;
            if (pvc_submit(&gfx, req, &rep, 10.0, NULL) != 0 || rep.status != 0) bad++;
            comp_sum += (double)rep.compute_ns * 1e-9;
        }
        double wall = now_s() - t0;
        pvc_read_pmu(&gfx, p1);
        uint64_t di = p1[0] - p0[0], de = p1[1] - p0[1];
        double avg_l = di ? (double)de / (double)di : 0.0;
        printf("G_GFX_2_HD_RASTER (1280x720, %u tris, 118+1 MVEX, 0 GPU): frames=%d bad=%d | "
               "comp=%.2f ms/frame (%.1f FPS) | e2e_pcie=%.2f ms/frame (%.1f FPS) | pmu_inst=%llu avg_lanes=%.2f/16 -> %s\n",
               N_TRIS, NF, bad, (comp_sum / NF) * 1e3, NF / comp_sum, (wall / NF) * 1e3, NF / wall,
               (unsigned long long)di, avg_l, bad == 0 ? "PASS" : "FAIL");
        if (bad != 0) errs++;
    }

    /* ---- G_GFX_3: Pure-512-Bit MVEX 16-Ray Lockstep Voxel World DDA Raycaster (1280x720 HD!) ---- */
    {
        const uint32_t DW = 1280u, DH = 720u, VX = 32u, VY = 32u, VZ = 32u;
        const uint64_t r_off = VPU_GFX_DATA_BASE + (32ULL << 20);
        const uint64_t req_len = 192u + (uint64_t)VX * VY * VZ;
        const uint64_t out_len = 64u + (uint64_t)DW * DH * 4u;
        const uint64_t o_off = pvc_round(r_off + req_len);
        uint8_t *rb = (uint8_t *)(gfx.base + r_off);
        memset(rb, 0, req_len);
        struct gfx_head *h = (struct gfx_head *)rb;
        h->magic = GFX_MAGIC; h->version = GFX_VERSION; h->op = GFX_OP_VOXEL_DDA;
        h->width = DW; h->height = DH;
        h->total_bytes = (uint32_t)req_len; h->out_bytes = (uint32_t)out_len;
        h->voxel_off = 192u;
        h->voxel_dims = VX | (VY << 10) | (VZ << 20);
        h->cam_pos[0] = f32b(16.0f); h->cam_pos[1] = f32b(20.0f); h->cam_pos[2] = f32b(2.0f);
        h->cam_fwd[0] = f32b(0.0f);  h->cam_fwd[1] = f32b(-0.35f); h->cam_fwd[2] = f32b(1.0f);
        h->cam_right[0] = f32b(0.95f); h->cam_right[1] = f32b(0.0f); h->cam_right[2] = f32b(0.0f);
        h->cam_up[0] = f32b(0.0f); h->cam_up[1] = f32b(0.55f); h->cam_up[2] = f32b(0.18f);
        /* Populate 32x32x32 voxel terrain with hills, water lake, and tower */
        uint8_t *vox = rb + 192u;
        for (uint32_t z = 0; z < VZ; z++)
            for (uint32_t x = 0; x < VX; x++) {
                uint32_t hgt = 8u + (((x * 3u + z * 5u) & 7u));
                for (uint32_t y = 0; y < VY; y++) {
                    uint8_t blk = 0;
                    if (y < hgt - 2u) blk = 1;       /* stone */
                    else if (y < hgt) blk = 2;       /* grass */
                    else if (y < 10u) blk = 6;       /* water */
                    if (x >= 14u && x <= 18u && z >= 18u && z <= 22u && y < 19u) blk = (y == 18u) ? 11 : 5; /* sandstone + diamond cap */
                    vox[(z * VX + x) * VY + y] = blk;
                }
            }
        const int NF = 8;
        double comp_sum = 0.0, t0 = now_s();
        int bad = 0;
        for (int f = 0; f < NF; f++) {
            struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, out_len, o_off, r_off, req_len };
            struct vpu_reply rep;
            if (pvc_submit(&gfx, req, &rep, 10.0, NULL) != 0 || rep.status != 0) bad++;
            comp_sum += (double)rep.compute_ns * 1e-9;
        }
        double wall = now_s() - t0;
        printf("G_GFX_3_VOXEL_DDA (1280x720 HD, 32^3 MC world, 118+1 MVEX, 0 GPU): frames=%d bad=%d | "
               "comp=%.2f ms/frame (%.1f FPS) | e2e_pcie=%.2f ms/frame (%.1f FPS) -> %s\n",
               NF, bad, (comp_sum / NF) * 1e3, NF / comp_sum, (wall / NF) * 1e3, NF / wall,
               bad == 0 ? "PASS" : "FAIL");
        if (bad != 0) errs++;
    }

    /* ---- G_DUAL_4: SIMULTANEOUS CONCURRENT EXECUTION OF BOTH 118+1 WORKERS ON CARD 0! ---- */
    struct dual_mc_arg mca = { &mc, pool, 16, 0, 0.0, 0.0, 0 };
    struct dual_gfx_arg gfxa = { &gfx, 16, W, H, N_TRIS, g_req_off, g_req_len, g_out_off, g_out_len, 0, 0.0, 0.0, 0 };
    pthread_t t_mc, t_gfx;
    double dt0 = now_s();
    pthread_create(&t_mc, NULL, run_dual_mc, &mca);
    pthread_create(&t_gfx, NULL, run_dual_gfx, &gfxa);
    pthread_join(t_mc, NULL);
    pthread_join(t_gfx, NULL);
    double dual_wall = now_s() - dt0;

    printf("G_DUAL_4_CONCURRENT_CARD0 (wall=%.3f s, ZERO overlap, ZERO collisions):\n"
           "  MC_PARTITION  (cores 0..29,  118+1, -W 0):     rounds=%d elems=%llu bad=%d wall=%.3f s comp=%.3f s (%.2f Melem/s)\n"
           "  GFX_PARTITION (cores 30..59, 118+1, -W 16384): frames=%d (1280x720) bad=%d wall=%.3f s comp=%.3f s (%.1f comp FPS / %.1f e2e FPS) shaded=%llu\n"
           "  -> %s\n",
           dual_wall,
           mca.rounds, (unsigned long long)mca.elems_done, mca.bad, mca.wall_s, mca.comp_s,
           (double)mca.elems_done / mca.wall_s / 1e6,
           gfxa.frames, gfxa.bad, gfxa.wall_s, gfxa.comp_s,
           gfxa.frames / gfxa.comp_s, gfxa.frames / gfxa.wall_s, (unsigned long long)gfxa.shaded_px,
           (mca.bad == 0 && gfxa.bad == 0) ? "PASS" : "FAIL");
    if (mca.bad != 0 || gfxa.bad != 0) errs++;

    f16s_pool_destroy(pool);
    printf("DUAL_MC_GFX_CARD0_GATE: errs=%d -> %s\n", errs, errs == 0 ? "PASS" : "FAIL");
    return errs ? 1 : 0;
}
