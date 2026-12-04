/* gate_f16_live_pcie.c: Hardware gate for 8-Physical-Core AVX2+FMA3+VEX-SSE3+F16C Multi-Image
 * Streaming Engine <-> Real PCIe Gen2 (/dev/shm/phi-hostmem) <-> Live Xeon Phi 7120A Card 0 (0.10.0). */
#define _GNU_SOURCE
#include <immintrin.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "f16_stream.h"
#include "pvc.h"
#include "gameplay.h"
#include "sim_entity.h"

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint16_t ref_f32_to_f16(float x)
{
    __m128i h = _mm_cvtps_ph(_mm_set_ss(x), _MM_FROUND_TO_NEAREST_INT);
    return (uint16_t)_mm_extract_epi16(h, 0);
}

static float ref_f16_to_f32(uint16_t h)
{
    return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128((int)h)));
}

int main(void)
{
    int errs = 0;

    /* ---- G1.1: Physical-Core Topology Pinning (8 phys cores pinned, 8 SMT siblings untouched) ---- */
    struct f16s_pool *pool = f16s_pool_create(8);
    if (!pool) { fprintf(stderr, "G1_1: pool_create failed\n"); return 1; }
    struct f16s_pool_stats st;
    f16s_pool_get_stats(pool, &st);
    printf("G1_1_TOPOLOGY: workers=%u phys_cpus=[", st.n_workers);
    for (uint32_t i = 0; i < st.n_workers; i++) printf("%s%u", i ? "," : "", st.phys_cpus[i]);
    printf("] free_smt=%u smt_cpus=[", st.n_free_smt);
    for (uint32_t i = 0; i < st.n_free_smt; i++) printf("%s%u", i ? "," : "", st.free_smt_cpus[i]);
    printf("] -> %s\n", (st.n_workers == 8 && st.n_free_smt == 8) ? "PASS" : "FAIL");
    if (st.n_workers != 8 || st.n_free_smt != 8) errs++;

    /* ---- G1.2: Host 1T vs 8-Physical-Core F16C Pack/Unpack + AoS4<->SoA4 Throughput & Parity ---- */
    const size_t N = 16u << 20; /* 16,777,216 floats = 64 MiB F32 <-> 32 MiB F16 */
    float *src_f32 = NULL, *dst_f32 = NULL;
    uint16_t *mid_f16 = NULL;
    if (posix_memalign((void **)&src_f32, 64, N * sizeof(float)) != 0 ||
        posix_memalign((void **)&dst_f32, 64, N * sizeof(float)) != 0 ||
        posix_memalign((void **)&mid_f16, 64, N * sizeof(uint16_t)) != 0) {
        fprintf(stderr, "G1_2: alloc failed\n");
        return 1;
    }
    for (size_t i = 0; i < N; i++) {
        src_f32[i] = ((float)((int)(i & 1023u) - 512)) * 0.015625f; /* exact binary16 grid in [-8, +8) */
    }

    double t1_pack = 1e9, t8_pack = 1e9, t1_unpk = 1e9, t8_unpk = 1e9;
    float sum1 = 0.0f, sum8 = 0.0f;
    for (int r = 0; r < 3; r++) {
        double a = now_s();
        f16s_pack_f32_to_f16_avx2(mid_f16, src_f32, N, 1.0f, 0.0f, 1, &sum1);
        double dt = now_s() - a;
        if (dt < t1_pack) t1_pack = dt;

        a = now_s();
        f16s_pack_parallel(pool, mid_f16, src_f32, N, 1.0f, 0.0f, 1, &sum8);
        dt = now_s() - a;
        if (dt < t8_pack) t8_pack = dt;

        a = now_s();
        f16s_unpack_f16_to_f32_avx2(dst_f32, mid_f16, N, 1.0f, 0.0f, 1, NULL);
        dt = now_s() - a;
        if (dt < t1_unpk) t1_unpk = dt;

        a = now_s();
        f16s_unpack_parallel(pool, dst_f32, mid_f16, N, 1.0f, 0.0f, 1, NULL);
        dt = now_s() - a;
        if (dt < t8_unpk) t8_unpk = dt;
    }
    float max_err = 0.0f;
    for (size_t i = 0; i < N; i++) {
        float e = fabsf(dst_f32[i] - src_f32[i]);
        if (e > max_err) max_err = e;
    }
    const double bytes_rw = (double)N * (4.0 + 2.0) / 1e9; /* 64 MiB + 32 MiB = 96 MiB traffic */
    printf("G1_2_HOST_F16C (16M floats, 64MiB<->32MiB): "
           "pack 1T=%.2f ms (%.1f GB/s) 8C=%.2f ms (%.1f GB/s, %.2fx) | "
           "unpack 1T=%.2f ms (%.1f GB/s) 8C=%.2f ms (%.1f GB/s, %.2fx) | "
           "max_err=%.6f sum_diff=%.3f -> %s\n",
           t1_pack * 1e3, bytes_rw / t1_pack, t8_pack * 1e3, bytes_rw / t8_pack, t1_pack / t8_pack,
           t1_unpk * 1e3, bytes_rw / t1_unpk, t8_unpk * 1e3, bytes_rw / t8_unpk, t1_unpk / t8_unpk,
           max_err, fabsf(sum8 - sum1), (max_err == 0.0f && fabsf(sum8 - sum1) < 1e-2f) ? "PASS" : "FAIL");
    if (max_err != 0.0f) errs++;

    /* Test VEX-SSE3 AoS4 <-> SoA4 F16 transpose with FMA3 scale/bias */
    const size_t NV = 65536u;
    float *aos_in = NULL, *aos_out = NULL;
    uint16_t *sx = NULL, *sy = NULL, *sz = NULL, *sw = NULL;
    if (posix_memalign((void **)&aos_in, 64, NV * 4u * sizeof(float)) != 0 ||
        posix_memalign((void **)&aos_out, 64, NV * 4u * sizeof(float)) != 0 ||
        posix_memalign((void **)&sx, 64, NV * sizeof(uint16_t)) != 0 ||
        posix_memalign((void **)&sy, 64, NV * sizeof(uint16_t)) != 0 ||
        posix_memalign((void **)&sz, 64, NV * sizeof(uint16_t)) != 0 ||
        posix_memalign((void **)&sw, 64, NV * sizeof(uint16_t)) != 0) return 1;
    for (size_t i = 0; i < NV * 4u; i++) aos_in[i] = (float)((int)(i % 63u) - 31) * 0.25f;
    f16s_pack_aos4_to_soa4_f16_avx2(sx, sy, sz, sw, aos_in, NV, 2.0f, 1.0f, 1);
    f16s_unpack_soa4_f16_to_aos4_avx2(aos_out, sx, sy, sz, sw, NV, 0.5f, -0.5f, 1);
    float aos_err = 0.0f;
    for (size_t i = 0; i < NV * 4u; i++) {
        float e = fabsf(aos_out[i] - aos_in[i]);
        if (e > aos_err) aos_err = e;
    }
    printf("G1_2B_AOS4_SOA4_F16: n_vecs=%zu max_err=%.6f -> %s\n", NV, aos_err, aos_err == 0.0f ? "PASS" : "FAIL");
    if (aos_err != 0.0f) errs++;

    /* ---- G1.3: Live End-to-End 4-Image Out-of-Order Async PCIe Gen2 Ring <-> Live Card 0 (0.10.0) ---- */
    struct pvc card;
    if (pvc_open(&card, "/dev/shm/phi-hostmem") != 0 || pvc_ready(&card, 5.0) != 0) {
        fprintf(stderr, "G1_3: live card 0 worker not ready\n");
        errs++;
        goto done;
    }
    if (pvc_lock(&card, 10.0) != 0) {
        fprintf(stderr, "G1_3: pvc_lock failed\n");
        errs++;
        goto done;
    }

    /* Stream 32 out-of-order DMA images across all 4 ring slots (4 concurrent in-flight!).
     * Each image runs 60 jobs x 512 entities = 30,720 entities per image (983,040 entity-ticks total!)
     * through GP_OP_ENTITY on real Card 0 60-core MVEX CV_F16 ({float16})! */
    const uint32_t N_IMAGES = 32u;
    const uint32_t JOBS_PER_IMG = 60u;
    const uint32_t ENT_PER_JOB = 512u;
    const uint32_t NP16 = ENT_PER_JOB; /* multiple of 32 -> 1024 B per FP16 channel */
    const uint32_t NP32 = ENT_PER_JOB; /* multiple of 16 -> 2048 B per INT32 channel */
    const uint32_t CH_F16_B = NP16 * 2u; /* 1024 B */
    const uint32_t CH_I32_B = NP32 * 4u; /* 2048 B */
    /* Per-job state block (after 64B sim_ent_req):
     * 9 FP16 channels (x,y,z,vx,vy,vz,hw,hh,slip) + 1 INT32 flags = 9*1024 + 2048 = 11264 B */
    const uint32_t JOB_STATE_B = 9u * CH_F16_B + CH_I32_B;
    const uint32_t JOB_REQ_B   = 64u + JOB_STATE_B; /* 11328 B (multiple of 64!) */
    const uint32_t HEAD_JOBS_B = 64u + JOBS_PER_IMG * 64u; /* 3904 B */
    const uint32_t IMG_REQ_B   = HEAD_JOBS_B + JOBS_PER_IMG * JOB_REQ_B;
    const uint32_t ST_B        = (uint32_t)gp_status_bytes(JOBS_PER_IMG); /* 256 B */
    const uint32_t IMG_OUT_B   = ST_B + JOBS_PER_IMG * JOB_REQ_B;

    /* Host thin FP32 staging buffers (only 1 image worth of FP32 per slot!) */
    const size_t IMG_ENT = (size_t)JOBS_PER_IMG * ENT_PER_JOB; /* 30,720 entities */
    float *h_py_in[4], *h_vy_in[4], *h_py_out[4], *h_vy_out[4];
    for (int s = 0; s < 4; s++) {
        if (posix_memalign((void **)&h_py_in[s],  64, IMG_ENT * sizeof(float)) != 0 ||
            posix_memalign((void **)&h_vy_in[s],  64, IMG_ENT * sizeof(float)) != 0 ||
            posix_memalign((void **)&h_py_out[s], 64, IMG_ENT * sizeof(float)) != 0 ||
            posix_memalign((void **)&h_vy_out[s], 64, IMG_ENT * sizeof(float)) != 0) return 1;
        for (size_t e = 0; e < IMG_ENT; e++) {
            h_py_in[s][e] = 10.0f + (float)(e & 15u) * 0.5f;
            h_vy_in[s][e] = -0.5f;
        }
    }

    /* Pre-format static headers & constant FP16 channels in each of the 4 disjoint DMA images once,
     * then stream py/vy via 8-core F16C vcvtps2ph -> PCIe Gen2 -> Card 0 CV_F16 -> PCIe Gen2 -> 8-core F16C vcvtph2ps! */
    const uint16_t f16_hw   = ref_f32_to_f16(0.3f);
    const uint16_t f16_hh   = ref_f32_to_f16(1.8f);
    const uint16_t f16_slip = ref_f32_to_f16(0.6f);
    uint16_t *slot_py_f16[4], *slot_vy_f16[4];
    for (int s = 0; s < 4; s++) {
        if (posix_memalign((void **)&slot_py_f16[s], 64, IMG_ENT * sizeof(uint16_t)) != 0 ||
            posix_memalign((void **)&slot_vy_f16[s], 64, IMG_ENT * sizeof(uint16_t)) != 0) return 1;
        uint8_t *req_base = (uint8_t *)(card.base + f16s_image_base((uint32_t)s));
        memset(req_base, 0, IMG_REQ_B);
        struct gp_head *gh = (struct gp_head *)req_base;
        gh->magic = GP_MAGIC;
        gh->version = GP_VERSION;
        gh->njobs = JOBS_PER_IMG;
        gh->jobs_off = 64u;
        gh->total_bytes = IMG_REQ_B;
        gh->out_bytes = IMG_OUT_B;
        gh->slice_scratch = 65536u;
        struct gp_job *gj = (struct gp_job *)(req_base + 64u);
        for (uint32_t j = 0; j < JOBS_PER_IMG; j++) {
            uint32_t ro = HEAD_JOBS_B + j * JOB_REQ_B;
            uint32_t oo = ST_B + j * JOB_REQ_B;
            gj[j].op = GP_OP_ENTITY;
            gj[j].req_off = ro;
            gj[j].req_len = JOB_REQ_B;
            gj[j].out_off = oo;
            gj[j].out_len = JOB_REQ_B;
            struct sim_ent_req *er = (struct sim_ent_req *)(req_base + ro);
            er->magic = SIM_ENT_MAGIC;
            er->version = SIM_ENT_VERSION;
            er->size = JOB_REQ_B;
            er->n_ent = ENT_PER_JOB;
            er->npad_f16 = NP16;
            er->npad_i32 = NP32;
            er->off_x = 0u * CH_F16_B;
            er->off_y = 1u * CH_F16_B;
            er->off_z = 2u * CH_F16_B;
            er->off_vx = 3u * CH_F16_B;
            er->off_vy = 4u * CH_F16_B;
            er->off_vz = 5u * CH_F16_B;
            er->off_hw = 6u * CH_F16_B;
            er->off_hh = 7u * CH_F16_B;
            er->off_slip = 8u * CH_F16_B;
            er->off_flags = 9u * CH_F16_B;
            uint8_t *sb = req_base + ro + 64u;
            uint16_t *hw = (uint16_t *)(sb + er->off_hw);
            uint16_t *hh = (uint16_t *)(sb + er->off_hh);
            uint16_t *sl = (uint16_t *)(sb + er->off_slip);
            for (uint32_t e = 0; e < ENT_PER_JOB; e++) {
                hw[e] = f16_hw; hh[e] = f16_hh; sl[e] = f16_slip;
            }
        }
    }

    uint64_t pmu0[8], pmu1[8];
    pvc_read_pmu(&card, pmu0);

    uint32_t submitted = 0, completed = 0;
    int bad_jobs = 0, bad_vals = 0;
    double card_comp_s = 0.0;
    const float expect_vy = ref_f16_to_f32(ref_f32_to_f16((-0.5f - 0.08f) * 0.98f));

    double t0 = now_s();
    while (completed < N_IMAGES) {
        /* 1. Greedily acquire ANY free image slot (0..3), pack via 8 physical cores F16C, and fire! */
        while (submitted < N_IMAGES) {
            int s = f16s_image_acquire(pool, (uint64_t)submitted);
            if (s < 0) break;
            /* 8-physical-core F16C pack (FP32 -> FP16 non-temporal) */
            f16s_pack_parallel(pool, slot_py_f16[s], h_py_in[s], IMG_ENT, 1.0f, 0.0f, 1, NULL);
            f16s_pack_parallel(pool, slot_vy_f16[s], h_vy_in[s], IMG_ENT, 1.0f, 0.0f, 1, NULL);

            uint64_t rbase = f16s_image_base((uint32_t)s);
            uint64_t obase = pvc_round(rbase + IMG_REQ_B);
            uint8_t *req_base = (uint8_t *)(card.base + rbase);
            for (uint32_t j = 0; j < JOBS_PER_IMG; j++) {
                uint8_t *sb = req_base + HEAD_JOBS_B + j * JOB_REQ_B + 64u;
                memcpy(sb + 1u * CH_F16_B, slot_py_f16[s] + (size_t)j * ENT_PER_JOB, CH_F16_B);
                memcpy(sb + 4u * CH_F16_B, slot_vy_f16[s] + (size_t)j * ENT_PER_JOB, CH_F16_B);
            }
            struct vpu_request req = { 0, VPU_K_MC_GAMEPLAY, 60u, 65536ULL * 60ULL, IMG_OUT_B, obase, rbase, IMG_REQ_B };
            f16s_image_submit_raw(pool, &card, (uint32_t)s, req);
            submitted++;
        }

        /* 2. Out-of-order non-blocking poll of ANY completed image slot, 8-core F16C unpack -> GPU buf! */
        struct vpu_reply rep;
        uint64_t tag = 0;
        int done_s = f16s_image_poll_any(pool, &card, &rep, &tag);
        if (done_s >= 0) {
            uint64_t rbase = f16s_image_base((uint32_t)done_s);
            uint64_t obase = pvc_round(rbase + IMG_REQ_B);
            const uint8_t *out_base = (const uint8_t *)(card.base + obase);
            if (rep.status != 0) bad_jobs++;
            card_comp_s += (double)rep.compute_ns * 1e-9;
            const int32_t *jst = (const int32_t *)out_base;
            for (uint32_t j = 0; j < JOBS_PER_IMG; j++) {
                if (jst[j] != 0) bad_jobs++;
                const uint8_t *sb = out_base + ST_B + j * JOB_REQ_B + 64u;
                memcpy(slot_py_f16[done_s] + (size_t)j * ENT_PER_JOB, sb + 1u * CH_F16_B, CH_F16_B);
                memcpy(slot_vy_f16[done_s] + (size_t)j * ENT_PER_JOB, sb + 4u * CH_F16_B, CH_F16_B);
            }
            /* 8-physical-core F16C unpack (FP16 -> FP32) straight into thin GPU staging buffer! */
            f16s_unpack_parallel(pool, h_py_out[done_s], slot_py_f16[done_s], IMG_ENT, 1.0f, 0.0f, 0, NULL);
            f16s_unpack_parallel(pool, h_vy_out[done_s], slot_vy_f16[done_s], IMG_ENT, 1.0f, 0.0f, 0, NULL);
            /* Spot-check exact gravity+drag result across the unpacked FP32 stream */
            for (size_t e = 0; e < IMG_ENT; e += 64u) {
                if (fabsf(h_vy_out[done_s][e] - expect_vy) > 0.002f) bad_vals++;
                if (fabsf((h_py_in[done_s][e] - 0.5f) - h_py_out[done_s][e]) > 0.02f) bad_vals++;
            }
            f16s_image_release(pool, (uint32_t)done_s);
            completed++;
        } else {
            _mm_pause();
        }
    }
    double wall_s = now_s() - t0;
    pvc_read_pmu(&card, pmu1);
    pvc_unlock(&card);

    f16s_pool_get_stats(pool, &st);
    const uint64_t total_ents = (uint64_t)N_IMAGES * IMG_ENT;
    const uint64_t d_inst = pmu1[0] - pmu0[0];
    const uint64_t d_elem = pmu1[1] - pmu0[1];
    const double avg_lanes = d_inst ? (double)d_elem / (double)d_inst : 0.0;
    const double pcie_mb_f16 = (double)N_IMAGES * (double)(IMG_REQ_B + IMG_OUT_B) / (1024.0 * 1024.0);
    const double pcie_mb_saved = (double)N_IMAGES * (double)(JOBS_PER_IMG * 9u * CH_F16_B * 2u) / (1024.0 * 1024.0);

    printf("G1_3_LIVE_PCIE_4IMG_RING: images=%u ents=%llu wall=%.3f s (%.0f ent/s) card_comp=%.3f s | "
           "pcie_f16=%.1f MiB (saved %.1f MiB vs F32, 2.00x on floats) | bad_jobs=%d bad_vals=%d | "
           "pmu_inst=%llu avg_lanes=%.2f/16 -> %s\n",
           N_IMAGES, (unsigned long long)total_ents, wall_s, (double)total_ents / wall_s, card_comp_s,
           pcie_mb_f16, pcie_mb_saved, bad_jobs, bad_vals,
           (unsigned long long)d_inst, avg_lanes,
           (bad_jobs == 0 && bad_vals == 0) ? "PASS" : "FAIL");
    if (bad_jobs != 0 || bad_vals != 0) errs++;

done:
    f16s_pool_destroy(pool);
    printf("F16C_LIVE_PCIE_GATE: errs=%d -> %s\n", errs, errs == 0 ? "PASS" : "FAIL");
    return errs ? 1 : 0;
}
