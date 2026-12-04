/* gate_gfx_v2_card0.c: Live Hardware Gate for the 512-Bit F16-via-F32 MVEX Renderer (v2)
 * on Xeon Phi 7120A Card 0 Partition 1 (phi-vpu-worker-gfx, 118+1, cores 30..59, -W 16384)
 * paired with Host 8-Physical-Core Ryzen 7 5800X F16C Pack & ACES Filmic Tonemapper! */
#define _GNU_SOURCE
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pvc.h"
#include "f16_stream.h"
#include "gfx_mvex.h"

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static uint32_t f32b(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }

static void write_ppm(const char *path, const uint32_t *rgba, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    uint8_t *row = malloc((size_t)w * 3u);
    if (!row) { fclose(f); return; }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t p = rgba[(size_t)y * w + x];
            row[x * 3u + 0u] = (uint8_t)(p & 0xFFu);
            row[x * 3u + 1u] = (uint8_t)((p >> 8) & 0xFFu);
            row[x * 3u + 2u] = (uint8_t)((p >> 16) & 0xFFu);
        }
        fwrite(row, 1, (size_t)w * 3u, f);
    }
    free(row);
    fclose(f);
}

/* Simple look-at + perspective 4x4 column-major MVP matrix */
static void make_mvp(float m[16], float ex, float ey, float ez, float tx, float ty, float tz, float aspect)
{
    float fx = tx - ex, fy = ty - ey, fz = tz - ez;
    float fl = sqrtf(fx*fx + fy*fy + fz*fz);
    fx /= fl; fy /= fl; fz /= fl;
    /* right = normalize(fwd x up(0,1,0)) */
    float rx = -fz, ry = 0.0f, rz = fx;
    float rl = sqrtf(rx*rx + rz*rz);
    rx /= rl; rz /= rl;
    /* up = right x fwd */
    float ux = ry*fz - rz*fy, uy = rz*fx - rx*fz, uz = rx*fy - ry*fx;
    float fov_s = 1.25f; /* ~77 deg vertical FOV */
    float sx = fov_s / aspect, sy = fov_s;
    float zn = 0.2f, zf = 96.0f;
    float a = zf / (zf - zn), b = -(zf * zn) / (zf - zn);

    /* Column-major: clip_x = (rx*dx + rz*dz)*sx, clip_y = (ux*dx+uy*dy+uz*dz)*sy, clip_z = a*depth+b, clip_w = depth */
    float d0 = -(rx*ex + ry*ey + rz*ez);
    float d1 = -(ux*ex + uy*ey + uz*ez);
    float d2 = -(fx*ex + fy*ey + fz*ez);
    m[ 0] = rx * sx; m[ 1] = ux * sy; m[ 2] = fx * a; m[ 3] = fx;
    m[ 4] = ry * sx; m[ 5] = uy * sy; m[ 6] = fy * a; m[ 7] = fy;
    m[ 8] = rz * sx; m[ 9] = uz * sy; m[10] = fz * a; m[11] = fz;
    m[12] = d0 * sx; m[13] = d1 * sy; m[14] = d2 * a + b; m[15] = d2;
}

int main(int argc, char **argv)
{
    const char *out_dir = argc > 1 ? argv[1] : "/tmp";
    int errs = 0;
    struct f16s_pool *pool = f16s_pool_create(8);
    struct pvc gfx;
    if (pvc_open_at(&gfx, "/dev/shm/phi-hostmem", VPU_GFX_CTRL_OFF) != 0 || pvc_ready(&gfx, 5.0) != 0) {
        fprintf(stderr, "GFX worker (-W 16384) not ready\n");
        return 1;
    }
    pvc_lock(&gfx, 10.0);

    const uint32_t W = 1280u, H = 720u;
    const size_t NPX = (size_t)W * H;
    const uint64_t PLANE_F16_ELEMS = ((((uint64_t)NPX * 2u) + 63u) & ~(uint64_t)63u) >> 1;
    uint32_t *rgba_fb = NULL;
    if (posix_memalign((void **)&rgba_fb, 64, NPX * 4u) != 0) return 1;

    /* ---- G_V2_1: GFX_OP_QUAD_PIPELINE (1,024 3D Minecraft Cube Quads -> F16 SoA -> KNC MVEX -> F16 HDR -> 8C ACES RGBA8) ---- */
    {
        const uint32_t NQ = 1024u;
        const uint32_t NP32 = KV32_PAD_F16(NQ), NP16 = KV32_PAD_F32(NQ);
        const uint32_t CF = NP32 * 2u, CU = NP16 * 4u;
        const uint32_t ATLAS_W = 64u, ATLAS_B = ATLAS_W * ATLAS_W * 4u;
        const uint64_t QUAD_BLK_B = 64u + 12u * CF + 2u * CU;
        const uint64_t r_off = VPU_GFX_DATA_BASE; /* 512 MiB */
        const uint64_t req_len = 192u + QUAD_BLK_B + ATLAS_B;
        const uint64_t out_len = 64u + gfx_fb_bytes(W, H, GFX_F_HDR_F16); /* 64 + 3*1.84 MiB = 5.53 MiB F16 HDR (2x < FP32 HDR) */
        const uint64_t o_off = pvc_round(r_off + req_len);
        const uint64_t sc_bytes = 128u + (uint64_t)NQ * 2u * sizeof(struct gfx_tri);

        /* Build 1,024 3D Minecraft voxel top/side quads in host FP32 SoA, then pack via 8-core F16C! */
        float *fx[4], *fy[4], *fz[4];
        for (int c = 0; c < 4; c++) {
            if (posix_memalign((void **)&fx[c], 64, NP32 * 4u) != 0 ||
                posix_memalign((void **)&fy[c], 64, NP32 * 4u) != 0 ||
                posix_memalign((void **)&fz[c], 64, NP32 * 4u) != 0) return 1;
            memset(fx[c], 0, NP32 * 4u); memset(fy[c], 0, NP32 * 4u); memset(fz[c], 0, NP32 * 4u);
        }
        uint8_t *rb = (uint8_t *)(gfx.base + r_off);
        memset(rb, 0, req_len);
        struct gfx_head *h = (struct gfx_head *)rb;
        h->magic = GFX_MAGIC; h->version = GFX_VERSION;
        h->op = GFX_OP_QUAD_PIPELINE; h->flags = GFX_F_HDR_F16;
        h->width = W; h->height = H; h->n_tris = NQ;
        h->total_bytes = (uint32_t)req_len; h->out_bytes = (uint32_t)out_len;
        h->tris_off = 192u;
        h->atlas_off = 192u + (uint32_t)QUAD_BLK_B;
        h->atlas_mask = ATLAS_W - 1u; h->atlas_shift = 6u;
        h->cam_up[3] = 0xFFF5C48Au;
        float mvp[16];
        make_mvp(mvp, 16.0f, 15.0f, -6.0f, 16.0f, 4.0f, 18.0f, (float)W / (float)H);
        for (int k = 0; k < 16; k++) h->mvp_bits[k] = f32b(mvp[k]);

        struct gfx_quad_soa_hdr *qh = (struct gfx_quad_soa_hdr *)(rb + 192u);
        qh->n_quads = NQ; qh->npad32 = NP32; qh->npad16 = NP16; qh->ch_f16_b = CF; qh->ch_u32_b = CU;
        uint8_t *qb = rb + 192u + 64u;
        uint32_t *qcol = (uint32_t *)(qb + 12u * CF);
        uint32_t *qtex = (uint32_t *)(qb + 12u * CF + CU);

        /* 32x32 grid of 3D Minecraft terrain blocks (top faces at varying heights) */
        for (uint32_t q = 0; q < NQ; q++) {
            float bx = (float)(q & 31u);
            float bz = (float)(q >> 5);
            float by = 2.0f + floorf(3.0f * sinf(bx * 0.25f) * cosf(bz * 0.25f) + 3.0f);
            /* Counter-clockwise top quad as viewed from above (+Y) */
            fx[0][q] = bx;        fy[0][q] = by; fz[0][q] = bz;
            fx[1][q] = bx + 1.0f; fy[1][q] = by; fz[1][q] = bz;
            fx[2][q] = bx + 1.0f; fy[2][q] = by; fz[2][q] = bz + 1.0f;
            fx[3][q] = bx;        fy[3][q] = by; fz[3][q] = bz + 1.0f;
            qcol[q] = (by <= 3.0f) ? 0x00E07828u : ((by >= 7.0f) ? 0x00D8D8D8u : 0x0052B466u);
            qtex[q] = ((q & 3u) * 16u) | (((q >> 2) & 3u) * 16u << 8);
        }
        /* Pack all 12 vertex coordinate channels to padded FP16 via 8 physical Ryzen cores (F16C)! */
        for (int c = 0; c < 4; c++) {
            f16s_pack_parallel(pool, (uint16_t *)(qb + (c*3u + 0u) * CF), fx[c], NP32, 1.0f, 0.0f, 1, NULL);
            f16s_pack_parallel(pool, (uint16_t *)(qb + (c*3u + 1u) * CF), fy[c], NP32, 1.0f, 0.0f, 1, NULL);
            f16s_pack_parallel(pool, (uint16_t *)(qb + (c*3u + 2u) * CF), fz[c], NP32, 1.0f, 0.0f, 1, NULL);
        }
        uint32_t *atl = (uint32_t *)(rb + h->atlas_off);
        for (uint32_t y = 0; y < ATLAS_W; y++)
            for (uint32_t x = 0; x < ATLAS_W; x++) {
                uint32_t v = 200u + (((x * 13u) ^ (y * 29u)) & 55u);
                atl[y * ATLAS_W + x] = 0xFF000000u | (v << 16) | (v << 8) | v;
            }

        uint64_t p0[8], p1[8];
        pvc_read_pmu(&gfx, p0);
        const int NF = 12;
        double comp_s = 0.0, tm_s = 0.0, t0 = now_s();
        int bad = 0;
        for (int f = 0; f < NF; f++) {
            struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, sc_bytes, out_len, o_off, r_off, req_len };
            struct vpu_reply rep;
            if (pvc_exchange(&gfx, req, &rep, 10.0, NULL) != 0 || rep.status != 0) bad++;
            comp_s += (double)rep.compute_ns * 1e-9;
            double ta = now_s();
            const uint16_t *pr = (const uint16_t *)(gfx.base + o_off + 64u);
            f16s_hdr_f16_to_rgba8_parallel(pool, rgba_fb, pr, pr + PLANE_F16_ELEMS, pr + 2u * PLANE_F16_ELEMS,
                                           NPX, 1.15f, 1, 0);
            tm_s += now_s() - ta;
        }
        double wall = now_s() - t0;
        pvc_read_pmu(&gfx, p1);
        uint64_t di = p1[0] - p0[0], de = p1[1] - p0[1];
        double avg_l = di ? (double)de / (double)di : 0.0;
        uint32_t distinct = 0;
        uint32_t prev = rgba_fb[0];
        for (size_t i = 1; i < NPX; i += 64u) if (rgba_fb[i] != prev) { distinct++; prev = rgba_fb[i]; }
        char ppm_path[256];
        snprintf(ppm_path, sizeof(ppm_path), "%s/gfx_v2_quad_hd.ppm", out_dir);
        write_ppm(ppm_path, rgba_fb, W, H);
        printf("G_V2_1_QUAD_F16_HDR (1280x720, %u F16 quads -> MVEX -> F16 HDR -> 8C ACES): "
               "bad=%d comp=%.2f ms (%.1f FPS) | 8C_tonemap=%.2f ms | e2e=%.2f ms (%.1f FPS) | "
               "avg_lanes=%.2f/16 transitions=%u -> %s\n",
               NQ, bad, (comp_s / NF) * 1e3, NF / comp_s, (tm_s / NF) * 1e3,
               (wall / NF) * 1e3, NF / wall, avg_l, distinct,
               (bad == 0 && distinct > 20) ? "PASS" : "FAIL");
        if (bad != 0 || distinct <= 20) errs++;
        for (int c = 0; c < 4; c++) { free(fx[c]); free(fy[c]); free(fz[c]); }
    }

    /* ---- G_V2_2: GFX_OP_WORLD_VOXEL_F16 (128x64x128 Live MC World + 4x4x4 Hierarchical Skip + F16 HDR + Open-Sky A/B!) ---- */
    {
        const uint32_t VX = 128u, VY = 64u, VZ = 128u;
        const uint32_t MX = VX >> 2, MY = VY >> 2, MZ = VZ >> 2;
        const uint64_t VOX_B = (uint64_t)VX * VY * VZ; /* 1,048,576 B = 1 MiB */
        const uint64_t MAC_B = (uint64_t)MX * MY * MZ; /* 16,384 B = 16 KiB (L1d-resident!) */
        const uint64_t r_off = VPU_GFX_RING_BASE; /* 640 MiB */
        const uint64_t req_len = 192u + VOX_B + MAC_B;
        const uint64_t out_len = 64u + gfx_fb_bytes(W, H, GFX_F_HDR_F16);
        const uint64_t o_off = pvc_round(r_off + req_len);

        uint8_t *rb = (uint8_t *)(gfx.base + r_off);
        memset(rb, 0, req_len);
        struct gfx_head *h = (struct gfx_head *)rb;
        h->magic = GFX_MAGIC; h->version = GFX_VERSION;
        h->op = GFX_OP_WORLD_VOXEL_F16; h->flags = GFX_F_HDR_F16;
        h->width = W; h->height = H;
        h->total_bytes = (uint32_t)req_len; h->out_bytes = (uint32_t)out_len;
        h->voxel_off = 192u;
        h->n_verts = 192u + (uint32_t)VOX_B; /* macro grid offset */
        h->voxel_dims = VX | (VY << 10) | (VZ << 20);

        /* Populate 128x64x128 Minecraft Overworld: hills, lake, forest trees, tower, lava crater */
        uint8_t *vox = rb + 192u;
        uint8_t *mac = rb + 192u + VOX_B;
        for (uint32_t z = 0; z < VZ; z++) {
            for (uint32_t x = 0; x < VX; x++) {
                float hf = 16.0f + 7.0f * sinf((float)x * 0.08f) * cosf((float)z * 0.08f)
                                 + 4.0f * sinf((float)(x + z) * 0.14f);
                uint32_t hgt = (uint32_t)(hf < 4.0f ? 4.0f : (hf > 48.0f ? 48.0f : hf));
                for (uint32_t y = 0; y < VY; y++) {
                    uint8_t blk = 0;
                    if (y < hgt - 3u) blk = 1;       /* stone */
                    else if (y < hgt - 1u) blk = 3;  /* dirt */
                    else if (y < hgt) blk = (hgt <= 15u) ? 5 : 2; /* sand / grass */
                    else if (y < 14u) blk = 6;       /* water lake */
                    vox[(z * VX + x) * VY + y] = blk;
                }
                /* Procedural oak trees on grass hills */
                if ((x % 13u == 5u) && (z % 13u == 7u) && hgt > 16u && hgt < 40u) {
                    for (uint32_t ty = 0; ty < 6u; ty++) vox[(z * VX + x) * VY + hgt + ty] = 8; /* oak log */
                    for (int dz = -2; dz <= 2; dz++)
                        for (int dx = -2; dx <= 2; dx++)
                            for (int dy = 4; dy <= 6; dy++) {
                                uint32_t lx = x + (uint32_t)dx, lz = z + (uint32_t)dz, ly = hgt + (uint32_t)dy;
                                if (lx < VX && lz < VZ && ly < VY && (abs(dx) + abs(dz) <= 3))
                                    vox[(lz * VX + lx) * VY + ly] = 9; /* leaves */
                            }
                }
            }
        }
        /* Central sandstone castle tower with glowstone & diamond spire */
        for (uint32_t z = 58u; z <= 70u; z++)
            for (uint32_t x = 58u; x <= 70u; x++)
                for (uint32_t y = 10u; y <= 38u; y++) {
                    if (x == 58u || x == 70u || z == 58u || z == 70u || y == 38u)
                        vox[(z * VX + x) * VY + y] = (y == 38u && ((x + z) & 1u)) ? 11 : ((y % 6u == 0u) ? 12 : 5);
                }
        /* Build 4x4x4 L1d macro-occupancy grid */
        for (uint32_t z = 0; z < VZ; z++)
            for (uint32_t x = 0; x < VX; x++)
                for (uint32_t y = 0; y < VY; y++)
                    if (vox[(z * VX + x) * VY + y] != 0u)
                        mac[((z >> 2) * MX + (x >> 2)) * MY + (y >> 2)] = 1u;

        /* Camera overlooking the Minecraft landscape & castle tower with sun in the sky */
        h->cam_pos[0] = f32b(64.0f); h->cam_pos[1] = f32b(34.0f); h->cam_pos[2] = f32b(16.0f);
        h->cam_fwd[0] = f32b(0.0f);  h->cam_fwd[1] = f32b(-0.18f); h->cam_fwd[2] = f32b(1.0f);
        h->cam_right[0] = f32b(1.10f); h->cam_right[1] = f32b(0.0f); h->cam_right[2] = f32b(0.0f);
        h->cam_up[0] = f32b(0.0f);   h->cam_up[1] = f32b(0.62f); h->cam_up[2] = f32b(0.11f);

        /* Run A/B: first WITHOUT macro skip (GFX_OP_VOXEL_DDA), then WITH 4x4x4 macro skip (GFX_OP_WORLD_VOXEL_F16)! */
        const int NF = 8;
        double comp_nomac = 0.0, comp_mac = 0.0, tm_s = 0.0;
        int bad = 0;

        h->op = GFX_OP_VOXEL_DDA;
        for (int f = 0; f < NF; f++) {
            struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, out_len, o_off, r_off, req_len };
            struct vpu_reply rep;
            if (pvc_exchange(&gfx, req, &rep, 10.0, NULL) != 0 || rep.status != 0) bad++;
            comp_nomac += (double)rep.compute_ns * 1e-9;
        }

        uint64_t p0[8], p1[8];
        pvc_read_pmu(&gfx, p0);
        h->op = GFX_OP_WORLD_VOXEL_F16;
        double t0 = now_s();
        for (int f = 0; f < NF; f++) {
            struct vpu_request req = { 0, VPU_K_MC_GFX, 119u, 65536ULL, out_len, o_off, r_off, req_len };
            struct vpu_reply rep;
            if (pvc_exchange(&gfx, req, &rep, 10.0, NULL) != 0 || rep.status != 0) bad++;
            comp_mac += (double)rep.compute_ns * 1e-9;
            double ta = now_s();
            const uint16_t *pr = (const uint16_t *)(gfx.base + o_off + 64u);
            f16s_hdr_f16_to_rgba8_parallel(pool, rgba_fb, pr, pr + PLANE_F16_ELEMS, pr + 2u * PLANE_F16_ELEMS,
                                           NPX, 1.15f, 1, 0);
            tm_s += now_s() - ta;
        }
        double wall = now_s() - t0;
        pvc_read_pmu(&gfx, p1);
        uint64_t di = p1[0] - p0[0], de = p1[1] - p0[1];
        double avg_l = di ? (double)de / (double)di : 0.0;

        char ppm_path[256];
        snprintf(ppm_path, sizeof(ppm_path), "%s/gfx_v2_world_hd.ppm", out_dir);
        write_ppm(ppm_path, rgba_fb, W, H);
        printf("G_V2_2_WORLD_VOXEL_F16_HDR (1280x720, 128x64x128 MC World, F16 HDR -> 8C ACES): "
               "bad=%d | no_macro=%.2f ms (%.1f FPS) vs 4x4x4_macro=%.2f ms (%.1f FPS, %.2fx) | "
               "8C_tonemap=%.2f ms | e2e=%.2f ms (%.1f FPS) | avg_lanes=%.2f/16 -> %s\n",
               bad, (comp_nomac / NF) * 1e3, NF / comp_nomac,
               (comp_mac / NF) * 1e3, NF / comp_mac, comp_nomac / comp_mac,
               (tm_s / NF) * 1e3, (wall / NF) * 1e3, NF / wall, avg_l,
               bad == 0 ? "PASS" : "FAIL");
        if (bad != 0) errs++;
    }

    pvc_unlock(&gfx);
    free(rgba_fb);
    f16s_pool_destroy(pool);
    printf("GFX_V2_CARD0_GATE: errs=%d -> %s\n", errs, errs == 0 ? "PASS" : "FAIL");
    return errs ? 1 : 0;
}
