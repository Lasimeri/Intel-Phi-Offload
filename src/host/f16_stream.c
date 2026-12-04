/* f16_stream.c: 8-Physical-Core-Pinned Lock-Free Multi-Image Host Streaming Engine
 * Compiled with: -O3 -mavx2 -mfma -mf16c -msse3 -mvzeroupper -pthread
 *
 * Guarantees:
 *   1. All vector ops are VEX-encoded (AVX2 + FMA3 + VEX-SSE3 + F16C): zero legacy
 *      non-VEX SSE transitions in the hot path.
 *   2. Worker threads pin 1:1 to distinct physical CPU cores (cpu0..cpu7 on Ryzen 7 5800X),
 *      leaving all SMT siblings (cpu8..cpu15) untouched for OS, JVM, and GPU.
 *   3. Zero mutexes on the hot path: cache-line-isolated atomic epochs + CAS image state
 *      machine enable full out-of-order multi-image pipelining over the 4 KNC async ring slots. */
#define _GNU_SOURCE
#include "f16_stream.h"
#include <immintrin.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static inline void f16s_futex_wait(uint32_t *addr, uint32_t expected)
{
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
}

static inline void f16s_futex_wake(uint32_t *addr)
{
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

/* ================================================================ VEX-SSE3 + AVX2 + FMA3 + F16C KERNELS */

static inline float vex_sse3_hsum256(__m256 v)
{
    /* Fold 256 -> 128 via VEX vextractf128 + vaddps, then VEX-encoded SSE3 vhaddps x2! */
    __m128 lo = _mm256_castps256_ps128(v);
    __m128 hi = _mm256_extractf128_ps(v, 1);
    __m128 s  = _mm_add_ps(lo, hi);
    s = _mm_hadd_ps(s, s); /* VEX-encoded SSE3 vhaddps */
    s = _mm_hadd_ps(s, s); /* VEX-encoded SSE3 vhaddps */
    return _mm_cvtss_f32(s);
}

void f16s_pack_f32_to_f16_avx2(uint16_t *dst_f16, const float *src_f32, size_t n,
                               float scale, float bias, int non_temporal, float *out_sum)
{
    const int do_affine = (scale != 1.0f) || (bias != 0.0f);
    const int use_nt = non_temporal && (((uintptr_t)dst_f16 & 31u) == 0u);
    const __m256 vscale = _mm256_set1_ps(scale);
    const __m256 vbias  = _mm256_set1_ps(bias);
    __m256 vsum0 = _mm256_setzero_ps();
    __m256 vsum1 = _mm256_setzero_ps();

    size_t i = 0;
    /* Main unrolled loop: 32 FP32 -> 32 FP16 (64 bytes = 1 full KNC cache line) per iter */
    for (; i + 32u <= n; i += 32u) {
        _mm_prefetch((const char *)(src_f32 + i + 64u), _MM_HINT_T0);
        __m256 f0 = _mm256_loadu_ps(src_f32 + i +  0u);
        __m256 f1 = _mm256_loadu_ps(src_f32 + i +  8u);
        __m256 f2 = _mm256_loadu_ps(src_f32 + i + 16u);
        __m256 f3 = _mm256_loadu_ps(src_f32 + i + 24u);
        if (do_affine) {
            f0 = _mm256_fmadd_ps(f0, vscale, vbias); /* FMA3 vfmadd213ps/231ps */
            f1 = _mm256_fmadd_ps(f1, vscale, vbias);
            f2 = _mm256_fmadd_ps(f2, vscale, vbias);
            f3 = _mm256_fmadd_ps(f3, vscale, vbias);
        }
        if (out_sum) {
            vsum0 = _mm256_add_ps(vsum0, _mm256_add_ps(f0, f1));
            vsum1 = _mm256_add_ps(vsum1, _mm256_add_ps(f2, f3));
        }
        /* Hardware F16C vcvtps2ph (round-to-nearest-even) */
        __m128i h0 = _mm256_cvtps_ph(f0, _MM_FROUND_TO_NEAREST_INT);
        __m128i h1 = _mm256_cvtps_ph(f1, _MM_FROUND_TO_NEAREST_INT);
        __m128i h2 = _mm256_cvtps_ph(f2, _MM_FROUND_TO_NEAREST_INT);
        __m128i h3 = _mm256_cvtps_ph(f3, _MM_FROUND_TO_NEAREST_INT);
        __m256i p01 = _mm256_inserti128_si256(_mm256_castsi128_si256(h0), h1, 1);
        __m256i p23 = _mm256_inserti128_si256(_mm256_castsi128_si256(h2), h3, 1);
        if (use_nt) {
            _mm256_stream_si256((__m256i *)(dst_f16 + i +  0u), p01); /* AVX2 vmovntdq */
            _mm256_stream_si256((__m256i *)(dst_f16 + i + 16u), p23); /* AVX2 vmovntdq */
        } else {
            _mm256_storeu_si256((__m256i *)(dst_f16 + i +  0u), p01);
            _mm256_storeu_si256((__m256i *)(dst_f16 + i + 16u), p23);
        }
    }
    /* 16-lane vector cleanup */
    for (; i + 16u <= n; i += 16u) {
        __m256 f0 = _mm256_loadu_ps(src_f32 + i + 0u);
        __m256 f1 = _mm256_loadu_ps(src_f32 + i + 8u);
        if (do_affine) {
            f0 = _mm256_fmadd_ps(f0, vscale, vbias);
            f1 = _mm256_fmadd_ps(f1, vscale, vbias);
        }
        if (out_sum) vsum0 = _mm256_add_ps(vsum0, _mm256_add_ps(f0, f1));
        __m128i h0 = _mm256_cvtps_ph(f0, _MM_FROUND_TO_NEAREST_INT);
        __m128i h1 = _mm256_cvtps_ph(f1, _MM_FROUND_TO_NEAREST_INT);
        __m256i p01 = _mm256_inserti128_si256(_mm256_castsi128_si256(h0), h1, 1);
        if (use_nt) _mm256_stream_si256((__m256i *)(dst_f16 + i), p01);
        else        _mm256_storeu_si256((__m256i *)(dst_f16 + i), p01);
    }
    /* 4-lane VEX-encoded SSE3 (vlddqu) + F16C cleanup */
    const __m128 vscale4 = _mm_set1_ps(scale);
    const __m128 vbias4  = _mm_set1_ps(bias);
    float tail_sum = 0.0f;
    for (; i + 4u <= n; i += 4u) {
        __m128 f4 = _mm_castsi128_ps(_mm_lddqu_si128((const __m128i *)(src_f32 + i))); /* VEX-SSE3 vlddqu */
        if (do_affine) f4 = _mm_fmadd_ps(f4, vscale4, vbias4);
        if (out_sum) {
            __m128 hs = _mm_hadd_ps(f4, f4);
            hs = _mm_hadd_ps(hs, hs);
            tail_sum += _mm_cvtss_f32(hs);
        }
        __m128i h4 = _mm_cvtps_ph(f4, _MM_FROUND_TO_NEAREST_INT); /* F16C vcvtps2ph xmm */
        _mm_storel_epi64((__m128i *)(dst_f16 + i), h4);
    }
    /* Scalar 1..3 tail via F16C */
    for (; i < n; i++) {
        float x = do_affine ? (src_f32[i] * scale + bias) : src_f32[i];
        if (out_sum) tail_sum += x;
        __m128 f1 = _mm_set_ss(x);
        __m128i h1 = _mm_cvtps_ph(f1, _MM_FROUND_TO_NEAREST_INT);
        dst_f16[i] = (uint16_t)_mm_extract_epi16(h1, 0);
    }
    if (use_nt) _mm_sfence();
    if (out_sum) *out_sum = vex_sse3_hsum256(_mm256_add_ps(vsum0, vsum1)) + tail_sum;
}

void f16s_unpack_f16_to_f32_avx2(float *dst_f32, const uint16_t *src_f16, size_t n,
                                 float scale, float bias, int non_temporal, float *out_sum)
{
    const int do_affine = (scale != 1.0f) || (bias != 0.0f);
    const int use_nt = non_temporal && (((uintptr_t)dst_f32 & 31u) == 0u);
    const __m256 vscale = _mm256_set1_ps(scale);
    const __m256 vbias  = _mm256_set1_ps(bias);
    __m256 vsum0 = _mm256_setzero_ps();
    __m256 vsum1 = _mm256_setzero_ps();

    size_t i = 0;
    /* Main unrolled loop: 32 FP16 (64 bytes) -> 32 FP32 (128 bytes) per iter */
    for (; i + 32u <= n; i += 32u) {
        _mm_prefetch((const char *)(src_f16 + i + 64u), _MM_HINT_T0);
        /* VEX-encoded SSE3 vlddqu unaligned 128-bit loads -> hardware F16C vcvtph2ps ymm */
        __m128i h0 = _mm_lddqu_si128((const __m128i *)(src_f16 + i +  0u));
        __m128i h1 = _mm_lddqu_si128((const __m128i *)(src_f16 + i +  8u));
        __m128i h2 = _mm_lddqu_si128((const __m128i *)(src_f16 + i + 16u));
        __m128i h3 = _mm_lddqu_si128((const __m128i *)(src_f16 + i + 24u));
        __m256 f0 = _mm256_cvtph_ps(h0); /* F16C vcvtph2ps */
        __m256 f1 = _mm256_cvtph_ps(h1);
        __m256 f2 = _mm256_cvtph_ps(h2);
        __m256 f3 = _mm256_cvtph_ps(h3);
        if (do_affine) {
            f0 = _mm256_fmadd_ps(f0, vscale, vbias); /* FMA3 */
            f1 = _mm256_fmadd_ps(f1, vscale, vbias);
            f2 = _mm256_fmadd_ps(f2, vscale, vbias);
            f3 = _mm256_fmadd_ps(f3, vscale, vbias);
        }
        if (out_sum) {
            vsum0 = _mm256_add_ps(vsum0, _mm256_add_ps(f0, f1));
            vsum1 = _mm256_add_ps(vsum1, _mm256_add_ps(f2, f3));
        }
        if (use_nt) {
            _mm256_stream_ps(dst_f32 + i +  0u, f0);
            _mm256_stream_ps(dst_f32 + i +  8u, f1);
            _mm256_stream_ps(dst_f32 + i + 16u, f2);
            _mm256_stream_ps(dst_f32 + i + 24u, f3);
        } else {
            _mm256_storeu_ps(dst_f32 + i +  0u, f0);
            _mm256_storeu_ps(dst_f32 + i +  8u, f1);
            _mm256_storeu_ps(dst_f32 + i + 16u, f2);
            _mm256_storeu_ps(dst_f32 + i + 24u, f3);
        }
    }
    for (; i + 8u <= n; i += 8u) {
        __m128i h0 = _mm_lddqu_si128((const __m128i *)(src_f16 + i));
        __m256 f0 = _mm256_cvtph_ps(h0);
        if (do_affine) f0 = _mm256_fmadd_ps(f0, vscale, vbias);
        if (out_sum) vsum0 = _mm256_add_ps(vsum0, f0);
        if (use_nt) _mm256_stream_ps(dst_f32 + i, f0);
        else        _mm256_storeu_ps(dst_f32 + i, f0);
    }
    float tail_sum = 0.0f;
    for (; i < n; i++) {
        __m128i h1 = _mm_cvtsi32_si128((int)src_f16[i]);
        float x = _mm_cvtss_f32(_mm_cvtph_ps(h1));
        if (do_affine) x = x * scale + bias;
        dst_f32[i] = x;
        if (out_sum) tail_sum += x;
    }
    if (use_nt) _mm_sfence();
    if (out_sum) *out_sum = vex_sse3_hsum256(_mm256_add_ps(vsum0, vsum1)) + tail_sum;
}

void f16s_pack_aos4_to_soa4_f16_avx2(uint16_t *dst_x, uint16_t *dst_y,
                                     uint16_t *dst_z, uint16_t *dst_w,
                                     const float *src_xyzw, size_t n_vecs,
                                     float scale, float bias, int non_temporal)
{
    const int do_affine = (scale != 1.0f) || (bias != 0.0f);
    const int use_nt = non_temporal
        && (((uintptr_t)dst_x & 15u) == 0u) && (((uintptr_t)dst_y & 15u) == 0u)
        && (((uintptr_t)dst_z & 15u) == 0u) && (((uintptr_t)dst_w & 15u) == 0u);
    const __m256 vscale = _mm256_set1_ps(scale);
    const __m256 vbias  = _mm256_set1_ps(bias);

    size_t i = 0;
    /* Transpose 8 AoS4 vectors (32 floats) -> 4 SoA F16 vectors (8 FP16 each = 16 B each)
     * using VEX-SSE3 vmovsldup / vmovshdup + AVX2 shuffles + FMA3 + F16C vcvtps2ph! */
    for (; i + 8u <= n_vecs; i += 8u) {
        const float *p = src_xyzw + i * 4u;
        __m256 a0 = _mm256_loadu_ps(p +  0u); /* [x0 y0 z0 w0 | x1 y1 z1 w1] */
        __m256 a1 = _mm256_loadu_ps(p +  8u); /* [x2 y2 z2 w2 | x3 y3 z3 w3] */
        __m256 a2 = _mm256_loadu_ps(p + 16u); /* [x4 y4 z4 w4 | x5 y5 z5 w5] */
        __m256 a3 = _mm256_loadu_ps(p + 24u); /* [x6 y6 z6 w6 | x7 y7 z7 w7] */
        if (do_affine) {
            a0 = _mm256_fmadd_ps(a0, vscale, vbias);
            a1 = _mm256_fmadd_ps(a1, vscale, vbias);
            a2 = _mm256_fmadd_ps(a2, vscale, vbias);
            a3 = _mm256_fmadd_ps(a3, vscale, vbias);
        }
        /* Re-pack into 2x4 lane groups so lower 128 has vec 0..3 and upper 128 has vec 4..7 */
        __m256 g0 = _mm256_permute2f128_ps(a0, a2, 0x20); /* [v0 | v4] */
        __m256 g1 = _mm256_permute2f128_ps(a0, a2, 0x31); /* [v1 | v5] */
        __m256 g2 = _mm256_permute2f128_ps(a1, a3, 0x20); /* [v2 | v6] */
        __m256 g3 = _mm256_permute2f128_ps(a1, a3, 0x31); /* [v3 | v7] */

        /* VEX-SSE3 vmovsldup / vmovshdup even/odd lane extraction + shuffle transpose */
        __m256 e0 = _mm256_moveldup_ps(g0); /* [x0 x0 z0 z0 | x4 x4 z4 z4] */
        __m256 o0 = _mm256_movehdup_ps(g0); /* [y0 y0 w0 w0 | y4 y4 w4 w4] */
        __m256 e1 = _mm256_moveldup_ps(g1); /* [x1 x1 z1 z1 | x5 x5 z5 z5] */
        __m256 o1 = _mm256_movehdup_ps(g1); /* [y1 y1 w1 w1 | y5 y5 w5 w5] */
        __m256 e2 = _mm256_moveldup_ps(g2);
        __m256 o2 = _mm256_movehdup_ps(g2);
        __m256 e3 = _mm256_moveldup_ps(g3);
        __m256 o3 = _mm256_movehdup_ps(g3);

        __m256 xz01 = _mm256_shuffle_ps(e0, e1, 0x88); /* [x0 z0 x1 z1 | x4 z4 x5 z5] */
        __m256 xz23 = _mm256_shuffle_ps(e2, e3, 0x88); /* [x2 z2 x3 z3 | x6 z6 x7 z7] */
        __m256 yw01 = _mm256_shuffle_ps(o0, o1, 0x88); /* [y0 w0 y1 w1 | y4 w4 y5 w5] */
        __m256 yw23 = _mm256_shuffle_ps(o2, o3, 0x88); /* [y2 w2 y3 w3 | y6 w6 y7 w7] */

        __m256 vx = _mm256_shuffle_ps(xz01, xz23, 0x88); /* [x0 x1 x2 x3 | x4 x5 x6 x7] */
        __m256 vz = _mm256_shuffle_ps(xz01, xz23, 0xDD); /* [z0 z1 z2 z3 | z4 z5 z6 z7] */
        __m256 vy = _mm256_shuffle_ps(yw01, yw23, 0x88); /* [y0 y1 y2 y3 | y4 y5 y6 y7] */
        __m256 vw = _mm256_shuffle_ps(yw01, yw23, 0xDD); /* [w0 w1 w2 w3 | w4 w5 w6 w7] */

        __m128i hx = _mm256_cvtps_ph(vx, _MM_FROUND_TO_NEAREST_INT);
        __m128i hy = _mm256_cvtps_ph(vy, _MM_FROUND_TO_NEAREST_INT);
        __m128i hz = _mm256_cvtps_ph(vz, _MM_FROUND_TO_NEAREST_INT);
        __m128i hw = _mm256_cvtps_ph(vw, _MM_FROUND_TO_NEAREST_INT);

        if (use_nt) {
            _mm_stream_si128((__m128i *)(dst_x + i), hx);
            _mm_stream_si128((__m128i *)(dst_y + i), hy);
            _mm_stream_si128((__m128i *)(dst_z + i), hz);
            _mm_stream_si128((__m128i *)(dst_w + i), hw);
        } else {
            _mm_storeu_si128((__m128i *)(dst_x + i), hx);
            _mm_storeu_si128((__m128i *)(dst_y + i), hy);
            _mm_storeu_si128((__m128i *)(dst_z + i), hz);
            _mm_storeu_si128((__m128i *)(dst_w + i), hw);
        }
    }
    for (; i < n_vecs; i++) {
        const float *p = src_xyzw + i * 4u;
        float t[4] = { p[0], p[1], p[2], p[3] };
        if (do_affine) for (int k = 0; k < 4; k++) t[k] = t[k] * scale + bias;
        __m128i h = _mm_cvtps_ph(_mm_loadu_ps(t), _MM_FROUND_TO_NEAREST_INT);
        dst_x[i] = (uint16_t)_mm_extract_epi16(h, 0);
        dst_y[i] = (uint16_t)_mm_extract_epi16(h, 1);
        dst_z[i] = (uint16_t)_mm_extract_epi16(h, 2);
        dst_w[i] = (uint16_t)_mm_extract_epi16(h, 3);
    }
    if (use_nt) _mm_sfence();
}

void f16s_unpack_soa4_f16_to_aos4_avx2(float *dst_xyzw,
                                       const uint16_t *src_x, const uint16_t *src_y,
                                       const uint16_t *src_z, const uint16_t *src_w,
                                       size_t n_vecs, float scale, float bias, int non_temporal)
{
    const int do_affine = (scale != 1.0f) || (bias != 0.0f);
    const int use_nt = non_temporal && (((uintptr_t)dst_xyzw & 31u) == 0u);
    const __m256 vscale = _mm256_set1_ps(scale);
    const __m256 vbias  = _mm256_set1_ps(bias);

    size_t i = 0;
    for (; i + 8u <= n_vecs; i += 8u) {
        __m256 vx = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_x + i)));
        __m256 vy = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_y + i)));
        __m256 vz = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_z + i)));
        __m256 vw = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_w + i)));
        if (do_affine) {
            vx = _mm256_fmadd_ps(vx, vscale, vbias);
            vy = _mm256_fmadd_ps(vy, vscale, vbias);
            vz = _mm256_fmadd_ps(vz, vscale, vbias);
            vw = _mm256_fmadd_ps(vw, vscale, vbias);
        }
        __m256 xy_lo = _mm256_unpacklo_ps(vx, vy); /* [x0 y0 x1 y1 | x4 y4 x5 y5] */
        __m256 xy_hi = _mm256_unpackhi_ps(vx, vy); /* [x2 y2 x3 y3 | x6 y6 x7 y7] */
        __m256 zw_lo = _mm256_unpacklo_ps(vz, vw); /* [z0 w0 z1 w1 | z4 w4 z5 w5] */
        __m256 zw_hi = _mm256_unpackhi_ps(vz, vw); /* [z2 w2 z3 w3 | z6 w6 z7 w7] */

        __m256 g0 = _mm256_shuffle_ps(xy_lo, zw_lo, 0x44); /* [v0 | v4] */
        __m256 g1 = _mm256_shuffle_ps(xy_lo, zw_lo, 0xEE); /* [v1 | v5] */
        __m256 g2 = _mm256_shuffle_ps(xy_hi, zw_hi, 0x44); /* [v2 | v6] */
        __m256 g3 = _mm256_shuffle_ps(xy_hi, zw_hi, 0xEE); /* [v3 | v7] */

        __m256 o0 = _mm256_permute2f128_ps(g0, g1, 0x20); /* [v0 | v1] */
        __m256 o1 = _mm256_permute2f128_ps(g2, g3, 0x20); /* [v2 | v3] */
        __m256 o2 = _mm256_permute2f128_ps(g0, g1, 0x31); /* [v4 | v5] */
        __m256 o3 = _mm256_permute2f128_ps(g2, g3, 0x31); /* [v6 | v7] */

        float *d = dst_xyzw + i * 4u;
        if (use_nt) {
            _mm256_stream_ps(d +  0u, o0);
            _mm256_stream_ps(d +  8u, o1);
            _mm256_stream_ps(d + 16u, o2);
            _mm256_stream_ps(d + 24u, o3);
        } else {
            _mm256_storeu_ps(d +  0u, o0);
            _mm256_storeu_ps(d +  8u, o1);
            _mm256_storeu_ps(d + 16u, o2);
            _mm256_storeu_ps(d + 24u, o3);
        }
    }
    for (; i < n_vecs; i++) {
        uint16_t q[4] = { src_x[i], src_y[i], src_z[i], src_w[i] };
        __m128i h = _mm_loadl_epi64((const __m128i *)q);
        __m128 f = _mm_cvtph_ps(h);
        if (do_affine) f = _mm_fmadd_ps(f, _mm_set1_ps(scale), _mm_set1_ps(bias));
        _mm_storeu_ps(dst_xyzw + i * 4u, f);
    }
    if (use_nt) _mm_sfence();
}

/* ================================================================ 8-PHYSICAL-CORE LOCK-FREE WORKER POOL */

enum f16s_task_op {
    F16S_TASK_NONE            = 0,
    F16S_TASK_PACK            = 1,
    F16S_TASK_UNPACK          = 2,
    F16S_TASK_HDR_RGBA8       = 3,
    F16S_TASK_HDR_RGBA8_SCALE = 4,
    F16S_TASK_HDR_POST        = 5,
    F16S_TASK_RGBA_LUMA       = 6,
    F16S_TASK_FG_WARP         = 7,
    F16S_TASK_STOP            = 8
};

struct f16s_worker_slot {
    /* Cache-line isolated per-worker mailbox (64B aligned -> zero false sharing!) */
    uint64_t epoch;
    uint64_t done_epoch;
    uint32_t futex_ep;
    uint32_t sleeping;
    uint32_t op;
    int      non_temporal;
    int      tonemap;
    float    scale, bias;
    float    bloom_str, sharp_str;
    void    *dst;
    const void *src;
    const void *src2;
    const void *src3;
    const float *bloom_r;
    const float *bloom_g;
    const float *bloom_b;
    uint32_t bloom_w, bloom_h;
    size_t   count;
    uint32_t src_w, src_h, dst_w, dst_h;
    uint32_t dst_y0, dst_y1;
    int      want_sum;
    float    partial_sum;
    uint32_t cpu_id;
    pthread_t tid;
    uint8_t  pad[32];
} __attribute__((aligned(64)));

struct f16s_image_slot {
    uint32_t state; /* enum f16s_img_state (CAS-driven) */
    uint32_t pad0;
    uint64_t seq;
    uint64_t tag;
    uint64_t submit_order;
    uint8_t  pad[32];
} __attribute__((aligned(64)));

struct f16s_pool {
    uint32_t n_workers;
    uint32_t n_free_smt;
    uint32_t phys_cpus[F16S_MAX_WORKERS];
    uint32_t free_smt_cpus[F16S_MAX_WORKERS];
    uint64_t submit_counter;
    uint64_t last_completed_order;
    uint64_t stat_pack_elems;
    uint64_t stat_unpack_elems;
    uint64_t stat_images_submitted;
    uint64_t stat_images_completed;
    uint64_t stat_ooo_completions;
    float   *bloom_buf;
    size_t   bloom_cap_floats;
    float    auto_exp;
    struct f16s_image_slot  images[F16S_RING_SLOTS] __attribute__((aligned(64)));
    struct f16s_worker_slot workers[F16S_MAX_WORKERS] __attribute__((aligned(64)));
};

static uint32_t discover_physical_cores(uint32_t *phys_out, uint32_t max_phys,
                                        uint32_t *smt_out, uint32_t max_smt, uint32_t *n_smt)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 256) ncpu = 256;

    uint8_t seen_primary[256];
    memset(seen_primary, 0, sizeof(seen_primary));
    uint32_t np = 0, ns = 0;

    for (long c = 0; c < ncpu; c++) {
        char path[128], buf[64];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/topology/thread_siblings_list", c);
        FILE *f = fopen(path, "r");
        int primary = (int)c;
        if (f) {
            if (fgets(buf, sizeof(buf), f)) {
                int p0 = -1;
                if (sscanf(buf, "%d", &p0) == 1 && p0 >= 0 && p0 < 256) primary = p0;
            }
            fclose(f);
        }
        if ((int)c == primary) {
            if (!seen_primary[primary]) {
                seen_primary[primary] = 1;
                if (np < max_phys) phys_out[np++] = (uint32_t)c;
            }
        } else {
            if (ns < max_smt) smt_out[ns++] = (uint32_t)c;
        }
    }
    if (np == 0) { phys_out[0] = 0; np = 1; }
    *n_smt = ns;
    return np;
}

static inline __m256 aces_tonemap8(__m256 x)
{
    /* Fast ACES filmic fit in AVX2 + FMA3: (x*(2.51*x+0.03)) / (x*(2.43*x+0.59)+0.14) */
    const __m256 c251 = _mm256_set1_ps(2.51f);
    const __m256 c003 = _mm256_set1_ps(0.03f);
    const __m256 c243 = _mm256_set1_ps(2.43f);
    const __m256 c059 = _mm256_set1_ps(0.59f);
    const __m256 c014 = _mm256_set1_ps(0.14f);
    const __m256 c2   = _mm256_set1_ps(2.0f);
    __m256 num = _mm256_mul_ps(x, _mm256_fmadd_ps(x, c251, c003));
    __m256 den = _mm256_fmadd_ps(x, _mm256_fmadd_ps(x, c243, c059), c014);
    __m256 rcp = _mm256_rcp_ps(den);
    /* 1 Newton-Raphson step: rcp = rcp * (2 - den * rcp) */
    rcp = _mm256_mul_ps(rcp, _mm256_fnmadd_ps(den, rcp, c2));
    return _mm256_mul_ps(num, rcp);
}

void f16s_hdr_f16_to_rgba8_avx2(uint32_t *dst_rgba, const uint16_t *src_r, const uint16_t *src_g,
                                const uint16_t *src_b, size_t n_pixels, float exposure, int tonemap, int non_temporal)
{
    const int use_nt = non_temporal && (((uintptr_t)dst_rgba & 31u) == 0u);
    const __m256 vexp  = _mm256_set1_ps(exposure);
    const __m256 vz0   = _mm256_setzero_ps();
    const __m256 v1    = _mm256_set1_ps(1.0f);
    const __m256 v255  = _mm256_set1_ps(255.0f);
    const __m256i valp = _mm256_set1_epi32((int)0xFF000000u);

    size_t i = 0;
    for (; i + 8u <= n_pixels; i += 8u) {
        __m256 r = _mm256_mul_ps(_mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + i))), vexp);
        __m256 g = _mm256_mul_ps(_mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + i))), vexp);
        __m256 b = _mm256_mul_ps(_mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + i))), vexp);
        if (tonemap) {
            r = aces_tonemap8(_mm256_max_ps(r, vz0));
            g = aces_tonemap8(_mm256_max_ps(g, vz0));
            b = aces_tonemap8(_mm256_max_ps(b, vz0));
        }
        r = _mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(r, vz0), v1), v255);
        g = _mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(g, vz0), v1), v255);
        b = _mm256_mul_ps(_mm256_min_ps(_mm256_max_ps(b, vz0), v1), v255);

        __m256i ir = _mm256_cvttps_epi32(r);
        __m256i ig = _mm256_slli_epi32(_mm256_cvttps_epi32(g), 8);
        __m256i ib = _mm256_slli_epi32(_mm256_cvttps_epi32(b), 16);
        __m256i px = _mm256_or_si256(_mm256_or_si256(ir, ig), _mm256_or_si256(ib, valp));
        if (use_nt) _mm256_stream_si256((__m256i *)(dst_rgba + i), px);
        else        _mm256_storeu_si256((__m256i *)(dst_rgba + i), px);
    }
    for (; i < n_pixels; i++) {
        float cr = _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128((int)src_r[i]))) * exposure;
        float cg = _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128((int)src_g[i]))) * exposure;
        float cb = _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128((int)src_b[i]))) * exposure;
        if (cr < 0.0f) cr = 0.0f;
        if (cr > 1.0f) cr = 1.0f;
        if (cg < 0.0f) cg = 0.0f;
        if (cg > 1.0f) cg = 1.0f;
        if (cb < 0.0f) cb = 0.0f;
        if (cb > 1.0f) cb = 1.0f;
        dst_rgba[i] = 0xFF000000u | ((uint32_t)(cb * 255.0f) << 16) | ((uint32_t)(cg * 255.0f) << 8) | (uint32_t)(cr * 255.0f);
    }
    if (use_nt) _mm_sfence();
}

static void f16s_hdr_f16_to_rgba8_scale_rows(uint32_t *dst_rgba,
                                             const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                             uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                             uint32_t y0, uint32_t y1, float exposure, int tonemap, int non_temporal)
{
    uint32_t row_buf[4096];
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u || src_w > 4096u) return;
    const uint32_t exact_2x = (dst_w == src_w * 2u) ? 1u : 0u;
    const uint32_t exact_1x = (dst_w == src_w) ? 1u : 0u;
    const uint64_t x_step = ((uint64_t)src_w << 16) / (uint64_t)dst_w;
    uint32_t last_sy = UINT32_MAX;
    uint32_t *last_dst_row = NULL;

    for (uint32_t dy = y0; dy < y1; dy++) {
        uint32_t sy = (uint32_t)(((uint64_t)dy * (uint64_t)src_h) / (uint64_t)dst_h);
        if (sy >= src_h) sy = src_h - 1u;
        uint32_t *drow = dst_rgba + (size_t)dy * (size_t)dst_w;

        if (sy == last_sy && last_dst_row != NULL) {
            memcpy(drow, last_dst_row, (size_t)dst_w * 4u);
            continue;
        }
        const size_t soff = (size_t)sy * (size_t)src_w;
        if (exact_1x) {
            f16s_hdr_f16_to_rgba8_avx2(drow, src_r + soff, src_g + soff, src_b + soff,
                                       src_w, exposure, tonemap, non_temporal);
        } else {
            f16s_hdr_f16_to_rgba8_avx2(row_buf, src_r + soff, src_g + soff, src_b + soff,
                                       src_w, exposure, tonemap, 0);
            if (exact_2x) {
                uint32_t sx = 0;
                for (; sx + 8u <= src_w; sx += 8u) {
                    __m256i v = _mm256_loadu_si256((const __m256i *)(row_buf + sx));
                    __m256i lo = _mm256_unpacklo_epi32(v, v); /* [p0 p0 p1 p1 | p4 p4 p5 p5] */
                    __m256i hi = _mm256_unpackhi_epi32(v, v); /* [p2 p2 p3 p3 | p6 p6 p7 p7] */
                    __m256i o0 = _mm256_permute2x128_si256(lo, hi, 0x20); /* p0 p0 p1 p1 p2 p2 p3 p3 */
                    __m256i o1 = _mm256_permute2x128_si256(lo, hi, 0x31); /* p4 p4 p5 p5 p6 p6 p7 p7 */
                    _mm256_storeu_si256((__m256i *)(drow + sx * 2u + 0u), o0);
                    _mm256_storeu_si256((__m256i *)(drow + sx * 2u + 8u), o1);
                }
                for (; sx < src_w; sx++) {
                    uint32_t px = row_buf[sx];
                    drow[sx * 2u + 0u] = px;
                    drow[sx * 2u + 1u] = px;
                }
            } else {
                uint64_t xf = 0;
                for (uint32_t dx = 0; dx < dst_w; dx++) {
                    uint32_t sx = (uint32_t)(xf >> 16);
                    if (sx >= src_w) sx = src_w - 1u;
                    drow[dx] = row_buf[sx];
                    xf += x_step;
                }
            }
        }
        last_sy = sy;
        last_dst_row = drow;
    }
}

/* ==================== PURE-VEX AVX2+FMA3 EXACT LUX v1.2 POST-PROCESS KERNELS (legacy_sse = 0) */
static inline __m256 vex_log2_8(__m256 x)
{
    const __m256 vmin = _mm256_set1_ps(1.17549435e-38f);
    const __m256 v1   = _mm256_set1_ps(1.0f);
    x = _mm256_max_ps(x, vmin);
    __m256i ix = _mm256_castps_si256(x);
    __m256i ei = _mm256_sub_epi32(_mm256_srli_epi32(ix, 23), _mm256_set1_epi32(127));
    __m256  m  = _mm256_castsi256_ps(_mm256_or_si256(_mm256_and_si256(ix, _mm256_set1_epi32(0x007FFFFF)),
                                                     _mm256_set1_epi32(0x3F800000)));
    /* Mobius mantissa transform t = (m - 1) / (m + 1), odd minimax (< 2e-5 max err) */
    __m256 t  = _mm256_div_ps(_mm256_sub_ps(m, v1), _mm256_add_ps(m, v1));
    __m256 t2 = _mm256_mul_ps(t, t);
    __m256 p  = _mm256_fmadd_ps(t2, _mm256_set1_ps(0.41219858f), _mm256_set1_ps(0.57707802f));
    p = _mm256_fmadd_ps(t2, p, _mm256_set1_ps(0.96179669f));
    p = _mm256_fmadd_ps(t2, p, _mm256_set1_ps(2.88539008f));
    return _mm256_fmadd_ps(t, p, _mm256_cvtepi32_ps(ei));
}

static inline __m256 vex_exp2_8(__m256 x)
{
    x = _mm256_max_ps(_mm256_set1_ps(-120.0f), _mm256_min_ps(_mm256_set1_ps(120.0f), x));
    __m256 fl = _mm256_floor_ps(x);
    __m256 f  = _mm256_sub_ps(x, fl);
    __m256i ei = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvttps_epi32(fl), _mm256_set1_epi32(127)), 23);
    __m256 scale = _mm256_castsi256_ps(ei);
    /* Minimax 2^f on [0, 1) (< 2e-5 max err) */
    __m256 p = _mm256_fmadd_ps(f, _mm256_set1_ps(0.0135557f), _mm256_set1_ps(0.0520323f));
    p = _mm256_fmadd_ps(f, p, _mm256_set1_ps(0.2413793f));
    p = _mm256_fmadd_ps(f, p, _mm256_set1_ps(0.6930321f));
    p = _mm256_fmadd_ps(f, p, _mm256_set1_ps(1.0f));
    return _mm256_mul_ps(scale, p);
}

static inline __m256 vex_pow_8(__m256 x, __m256 p)
{
    const __m256 veps = _mm256_set1_ps(1e-6f);
    return vex_exp2_8(_mm256_mul_ps(vex_log2_8(_mm256_max_ps(x, veps)), p));
}

/* Exact Lux OpenDRT_TonescalePrism(x, 1, 1, 1, 0) from lib/post/tonemap.glsl */
static inline __m256 lux_opendrt_prism8(__m256 x)
{
    const __m256 v1 = _mm256_set1_ps(1.0f);
    const __m256 v2 = _mm256_set1_ps(2.0f);
    const __m256 vh = _mm256_set1_ps(0.5f);
    x = _mm256_max_ps(x, _mm256_set1_ps(1e-6f));
    __m256 k = _mm256_add_ps(_mm256_div_ps(x, _mm256_add_ps(v1, x)), v1);
    __m256 t = vex_pow_8(x, _mm256_div_ps(v2, k));
    return vex_pow_8(_mm256_div_ps(t, _mm256_add_ps(t, v1)), _mm256_mul_ps(k, vh));
}

/* Exact Lux TonemapPrism2024 + CorrectiveSaturation (composite5.glsl TONEMAP == 2) in pure AVX2+FMA3! */
static inline void lux_tonemap_prism2024_8(__m256 *pr, __m256 *pg, __m256 *pb)
{
    const __m256 vz0  = _mm256_setzero_ps();
    const __m256 v1   = _mm256_set1_ps(1.0f);
    const __m256 veps = _mm256_set1_ps(1e-6f);

    /* color *= 2.6; color = pow(color, 1.15) * 1.3; */
    const __m256 v26  = _mm256_set1_ps(2.6f);
    const __m256 v115 = _mm256_set1_ps(1.15f);
    const __m256 v13  = _mm256_set1_ps(1.3f);
    __m256 r = _mm256_mul_ps(vex_pow_8(_mm256_mul_ps(_mm256_max_ps(*pr, vz0), v26), v115), v13);
    __m256 g = _mm256_mul_ps(vex_pow_8(_mm256_mul_ps(_mm256_max_ps(*pg, vz0), v26), v115), v13);
    __m256 b = _mm256_mul_ps(vex_pow_8(_mm256_mul_ps(_mm256_max_ps(*pb, vz0), v26), v115), v13);

    /* ACESInputMat (row-vector multiply color * ACESInputMat matches GLSL mat3 column-major!) */
    __m256 ar = _mm256_fmadd_ps(r, _mm256_set1_ps(0.59719f), _mm256_fmadd_ps(g, _mm256_set1_ps(0.35458f), _mm256_mul_ps(b, _mm256_set1_ps(0.04823f))));
    __m256 ag = _mm256_fmadd_ps(r, _mm256_set1_ps(0.07600f), _mm256_fmadd_ps(g, _mm256_set1_ps(0.90834f), _mm256_mul_ps(b, _mm256_set1_ps(0.01566f))));
    __m256 ab = _mm256_fmadd_ps(r, _mm256_set1_ps(0.02840f), _mm256_fmadd_ps(g, _mm256_set1_ps(0.13383f), _mm256_mul_ps(b, _mm256_set1_ps(0.83777f))));
    ar = lux_opendrt_prism8(ar);
    ag = lux_opendrt_prism8(ag);
    ab = lux_opendrt_prism8(ab);

    /* ACESOutputMat -> tsCol */
    __m256 tsr = _mm256_fmadd_ps(ar, _mm256_set1_ps( 1.60475f), _mm256_fmadd_ps(ag, _mm256_set1_ps(-0.53108f), _mm256_mul_ps(ab, _mm256_set1_ps(-0.07367f))));
    __m256 tsg = _mm256_fmadd_ps(ar, _mm256_set1_ps(-0.10208f), _mm256_fmadd_ps(ag, _mm256_set1_ps( 1.10813f), _mm256_mul_ps(ab, _mm256_set1_ps(-0.00605f))));
    __m256 tsb = _mm256_fmadd_ps(ar, _mm256_set1_ps(-0.00327f), _mm256_fmadd_ps(ag, _mm256_set1_ps(-0.07276f), _mm256_mul_ps(ab, _mm256_set1_ps( 1.07602f))));

    /* Raw tonescale of input color */
    __m256 tr = lux_opendrt_prism8(r);
    __m256 tg = lux_opendrt_prism8(g);
    __m256 tb = lux_opendrt_prism8(b);

    /* Target saturation S = CalcSat(color) * CalcSat(tsCol) / maxEPS(CalcSat(rawTS)) */
    __m256 mx_c  = _mm256_max_ps(r, _mm256_max_ps(g, b));
    __m256 mn_c  = _mm256_min_ps(r, _mm256_min_ps(g, b));
    __m256 sat_c = _mm256_div_ps(_mm256_sub_ps(mx_c, mn_c), _mm256_max_ps(mx_c, veps));

    __m256 mx_ts  = _mm256_max_ps(tsr, _mm256_max_ps(tsg, tsb));
    __m256 mn_ts  = _mm256_min_ps(tsr, _mm256_min_ps(tsg, tsb));
    __m256 md_ts  = _mm256_sub_ps(_mm256_add_ps(_mm256_add_ps(tsr, tsg), tsb), _mm256_add_ps(mx_ts, mn_ts));
    __m256 sat_ts = _mm256_div_ps(_mm256_sub_ps(mx_ts, mn_ts), _mm256_max_ps(mx_ts, veps));

    __m256 mx_tr  = _mm256_max_ps(tr, _mm256_max_ps(tg, tb));
    __m256 mn_tr  = _mm256_min_ps(tr, _mm256_min_ps(tg, tb));
    __m256 sat_tr = _mm256_div_ps(_mm256_sub_ps(mx_tr, mn_tr), _mm256_max_ps(mx_tr, veps));

    __m256 S = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_mul_ps(sat_c, _mm256_div_ps(sat_ts, _mm256_max_ps(sat_tr, veps)))));
    __m256 k = _mm256_div_ps(_mm256_max_ps(_mm256_sub_ps(md_ts, mn_ts), veps),
                             _mm256_max_ps(_mm256_sub_ps(mx_ts, mn_ts), veps));

    /* Branchless channel reconstruction using tsCol max/min/mid ordering! */
    const __m256 vlr = _mm256_set1_ps(0.2125f), vlg = _mm256_set1_ps(0.7154f), vlb = _mm256_set1_ps(0.0721f);
    __m256 lum_prev = _mm256_fmadd_ps(tr, vlr, _mm256_fmadd_ps(tg, vlg, _mm256_mul_ps(tb, vlb)));

    __m256 is_max_r = _mm256_cmp_ps(tsr, mx_ts, _CMP_GE_OQ);
    __m256 is_max_g = _mm256_andnot_ps(is_max_r, _mm256_cmp_ps(tsg, mx_ts, _CMP_GE_OQ));
    __m256 is_max_b = _mm256_andnot_ps(_mm256_or_ps(is_max_r, is_max_g), _mm256_cmp_ps(v1, v1, _CMP_EQ_OQ));

    __m256 is_min_r = _mm256_andnot_ps(is_max_r, _mm256_cmp_ps(tsr, mn_ts, _CMP_LE_OQ));
    __m256 is_min_g = _mm256_andnot_ps(_mm256_or_ps(is_max_g, is_min_r), _mm256_cmp_ps(tsg, mn_ts, _CMP_LE_OQ));
    __m256 is_min_b = _mm256_andnot_ps(_mm256_or_ps(is_min_r, is_min_g), _mm256_andnot_ps(is_max_b, _mm256_cmp_ps(v1, v1, _CMP_EQ_OQ)));

    __m256 c_max = _mm256_blendv_ps(_mm256_blendv_ps(tb, tg, is_max_g), tr, is_max_r);
    __m256 c_min = _mm256_mul_ps(_mm256_sub_ps(v1, S), c_max);
    __m256 c_mid = _mm256_mul_ps(c_max, _mm256_sub_ps(v1, _mm256_mul_ps(S, _mm256_sub_ps(v1, k))));

    r = _mm256_blendv_ps(_mm256_blendv_ps(c_mid, c_min, is_min_r), c_max, is_max_r);
    g = _mm256_blendv_ps(_mm256_blendv_ps(c_mid, c_min, is_min_g), c_max, is_max_g);
    b = _mm256_blendv_ps(_mm256_blendv_ps(c_mid, c_min, is_min_b), c_max, is_max_b);

    /* Luminance preservation + smooth desaturate-to-gamut */
    __m256 lum_post = _mm256_fmadd_ps(r, vlr, _mm256_fmadd_ps(g, vlg, _mm256_mul_ps(b, vlb)));
    __m256 lum_rat  = _mm256_min_ps(v1, _mm256_div_ps(lum_post, _mm256_max_ps(lum_prev, veps)));
    __m256 inv_rat  = _mm256_div_ps(v1, _mm256_max_ps(lum_rat, veps));
    r = _mm256_mul_ps(r, inv_rat);
    g = _mm256_mul_ps(g, inv_rat);
    b = _mm256_mul_ps(b, inv_rat);
    lum_post = _mm256_mul_ps(lum_post, inv_rat);
    __m256 mx_out = _mm256_max_ps(r, _mm256_max_ps(g, b));
    /* SmoothMax(mx_out, 1.0, 0.1) clamped safely */
    __m256 over = _mm256_max_ps(mx_out, v1);
    __m256 k_desat = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_div_ps(_mm256_sub_ps(v1, lum_post),
                                                                        _mm256_max_ps(_mm256_sub_ps(over, lum_post), veps))));
    r = _mm256_fmadd_ps(_mm256_sub_ps(r, lum_post), k_desat, lum_post);
    g = _mm256_fmadd_ps(_mm256_sub_ps(g, lum_post), k_desat, lum_post);
    b = _mm256_fmadd_ps(_mm256_sub_ps(b, lum_post), k_desat, lum_post);

    /* Exact Lux CorrectiveSaturation (+10% midtone saturation clamped to gamut) */
    r = _mm256_min_ps(v1, _mm256_max_ps(vz0, r));
    g = _mm256_min_ps(v1, _mm256_max_ps(vz0, g));
    b = _mm256_min_ps(v1, _mm256_max_ps(vz0, b));
    __m256 L = _mm256_fmadd_ps(r, vlr, _mm256_fmadd_ps(g, vlg, _mm256_mul_ps(b, vlb)));
    __m256 M = _mm256_max_ps(r, _mm256_max_ps(g, b));
    __m256 max_boost = _mm256_div_ps(_mm256_sub_ps(v1, L), _mm256_max_ps(_mm256_sub_ps(M, L), veps));
    __m256 boost = _mm256_min_ps(_mm256_fmadd_ps(_mm256_sub_ps(v1, _mm256_mul_ps(M, M)), _mm256_set1_ps(0.10f), v1), max_boost);
    *pr = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_fmadd_ps(_mm256_sub_ps(r, L), boost, L)));
    *pg = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_fmadd_ps(_mm256_sub_ps(g, L), boost, L)));
    *pb = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_fmadd_ps(_mm256_sub_ps(b, L), boost, L)));
}

/* Exact IEC 61966-2-1 LinearTosRGB (lib/util/common.glsl) in pure VEX */
static inline __m256 lux_linear_to_srgb8(__m256 c)
{
    const __m256 vz0  = _mm256_setzero_ps();
    const __m256 v1   = _mm256_set1_ps(1.0f);
    c = _mm256_min_ps(v1, _mm256_max_ps(vz0, c));
    __m256 lo = _mm256_mul_ps(c, _mm256_set1_ps(12.92f));
    __m256 hi = _mm256_fmsub_ps(_mm256_set1_ps(1.055f), vex_pow_8(c, _mm256_set1_ps(1.0f / 2.4f)), _mm256_set1_ps(0.055f));
    __m256 m  = _mm256_cmp_ps(c, _mm256_set1_ps(0.0031308f), _CMP_LE_OQ);
    return _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_blendv_ps(hi, lo, m)));
}

static inline __m256 lux_resp8(__m256 x, float c, float r, float a, float f)
{
    const __m256 vz0 = _mm256_setzero_ps(), v1 = _mm256_set1_ps(1.0f);
    const __m256 abs_m = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    __m256 d = _mm256_and_ps(_mm256_sub_ps(x, _mm256_set1_ps(c)), abs_m);
    __m256 t = _mm256_sub_ps(v1, _mm256_min_ps(v1, _mm256_mul_ps(_mm256_max_ps(vz0, _mm256_sub_ps(d, _mm256_set1_ps(r))),
                                                                 _mm256_set1_ps(1.0f / f))));
    __m256 s = _mm256_mul_ps(_mm256_mul_ps(t, t), _mm256_fnmadd_ps(_mm256_set1_ps(2.0f), t, _mm256_set1_ps(3.0f)));
    return _mm256_mul_ps(_mm256_set1_ps(a), s);
}

/* Exact Lux ColorGrade (lib/color/colorgrading/colorGrade.glsl) in pure VEX AVX2+FMA3 */
static inline void lux_color_grade8(__m256 *pr, __m256 *pg, __m256 *pb)
{
    const __m256 vz0 = _mm256_setzero_ps(), v1 = _mm256_set1_ps(1.0f);
    const __m256 veps = _mm256_set1_ps(1e-6f);
    const __m256 abs_m = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    __m256 r = *pr, g = *pg, b = *pb;

    /* Branchless RGB -> HSV (exact transforms.glsl) */
    __m256 gb_lt = _mm256_cmp_ps(g, b, _CMP_LT_OQ);
    __m256 px = _mm256_blendv_ps(g, b, gb_lt);
    __m256 py = _mm256_blendv_ps(b, g, gb_lt);
    __m256 pz = _mm256_blendv_ps(_mm256_set1_ps(0.0f), _mm256_set1_ps(-1.0f), gb_lt);
    __m256 pw = _mm256_blendv_ps(_mm256_set1_ps(-1.0f / 3.0f), _mm256_set1_ps(2.0f / 3.0f), gb_lt);

    __m256 rp_lt = _mm256_cmp_ps(r, px, _CMP_LT_OQ);
    __m256 qx = _mm256_blendv_ps(r, px, rp_lt);
    __m256 qy = py;
    __m256 qz = _mm256_blendv_ps(pz, pw, rp_lt);
    __m256 qw = _mm256_blendv_ps(px, r, rp_lt);

    __m256 d = _mm256_sub_ps(qx, _mm256_min_ps(qw, qy));
    __m256 H = _mm256_mul_ps(_mm256_and_ps(_mm256_add_ps(qz, _mm256_div_ps(_mm256_sub_ps(qw, qy),
               _mm256_fmadd_ps(_mm256_set1_ps(6.0f), d, veps))), abs_m), _mm256_set1_ps(360.0f));
    __m256 S = _mm256_div_ps(d, _mm256_add_ps(qx, veps));
    __m256 V = qx;

    __m256 gate = _mm256_and_ps(_mm256_cmp_ps(S, _mm256_set1_ps(0.02f), _CMP_GE_OQ),
                                _mm256_cmp_ps(V, _mm256_set1_ps(0.005f), _CMP_GE_OQ));
    /* Greens & Cyan exact Lux transforms */
    __m256 S1 = _mm256_mul_ps(S, _mm256_add_ps(v1, lux_resp8(H, 90.0f, 20.0f, 0.04f, 12.0f)));
    __m256 H1 = _mm256_add_ps(H, lux_resp8(H, 110.0f, 20.0f, 4.0f, 22.0f));
    S1 = _mm256_mul_ps(S1, _mm256_add_ps(v1, lux_resp8(H1, 106.0f, 20.0f, 0.10f, 22.0f)));
    S1 = _mm256_mul_ps(S1, _mm256_add_ps(v1, lux_resp8(H1, 170.0f, 8.0f, 0.15f, 22.0f)));
    H = _mm256_blendv_ps(H, H1, gate);
    S = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_blendv_ps(S, S1, gate)));
    V = _mm256_min_ps(v1, _mm256_max_ps(vz0, V));

    /* Branchless HSV -> RGB */
    __m256 h360 = _mm256_mul_ps(H, _mm256_set1_ps(1.0f / 360.0f));
    __m256 fr = _mm256_sub_ps(_mm256_add_ps(h360, v1), _mm256_floor_ps(_mm256_add_ps(h360, v1)));
    __m256 fg = _mm256_sub_ps(_mm256_add_ps(h360, _mm256_set1_ps(2.0f / 3.0f)), _mm256_floor_ps(_mm256_add_ps(h360, _mm256_set1_ps(2.0f / 3.0f))));
    __m256 fb = _mm256_sub_ps(_mm256_add_ps(h360, _mm256_set1_ps(1.0f / 3.0f)), _mm256_floor_ps(_mm256_add_ps(h360, _mm256_set1_ps(1.0f / 3.0f))));
    const __m256 v6 = _mm256_set1_ps(6.0f), v3 = _mm256_set1_ps(3.0f);
    __m256 kr = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_sub_ps(_mm256_and_ps(_mm256_fmsub_ps(fr, v6, v3), abs_m), v1)));
    __m256 kg = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_sub_ps(_mm256_and_ps(_mm256_fmsub_ps(fg, v6, v3), abs_m), v1)));
    __m256 kb = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_sub_ps(_mm256_and_ps(_mm256_fmsub_ps(fb, v6, v3), abs_m), v1)));
    r = _mm256_mul_ps(V, _mm256_fmadd_ps(_mm256_sub_ps(kr, v1), S, v1));
    g = _mm256_mul_ps(V, _mm256_fmadd_ps(_mm256_sub_ps(kg, v1), S, v1));
    b = _mm256_mul_ps(V, _mm256_fmadd_ps(_mm256_sub_ps(kb, v1), S, v1));

    /* mix(rgb, Smooth3(rgb), 0.1) */
    const __m256 v2 = _mm256_set1_ps(2.0f), v01 = _mm256_set1_ps(0.1f);
    __m256 sr = _mm256_mul_ps(_mm256_mul_ps(r, r), _mm256_fnmadd_ps(v2, r, v3));
    __m256 sg = _mm256_mul_ps(_mm256_mul_ps(g, g), _mm256_fnmadd_ps(v2, g, v3));
    __m256 sb = _mm256_mul_ps(_mm256_mul_ps(b, b), _mm256_fnmadd_ps(v2, b, v3));
    *pr = _mm256_fmadd_ps(_mm256_sub_ps(sr, r), v01, r);
    *pg = _mm256_fmadd_ps(_mm256_sub_ps(sg, g), v01, g);
    *pb = _mm256_fmadd_ps(_mm256_sub_ps(sb, b), v01, b);
}

/* Stage 6 Pure-VEX AVX2+FMA3+F16C Post-Processing Row Kernel:
 * Supports exact Lux_v1.2 (tonemap == 2: Multi-scale Bloom + Auto-Exposure + TonemapPrism2024
 * + CorrectiveSaturation + Luminance-Adaptive Vignette + IEC LinearTosRGB + Lux ColorGrade
 * + Film Grain + SHARPEN=2) and legacy ACES (tonemap == 1) + 2x AVX2 upscale! */
static void f16s_hdr_f16_post_rows(uint32_t *dst_rgba,
                                   const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                   const float *blm_r, const float *blm_g, const float *blm_b,
                                   uint32_t blm_w, uint32_t blm_h,
                                   uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                   uint32_t y0, uint32_t y1,
                                   float exposure, float bloom_str, float sharp_str, int tonemap, int non_temporal)
{
    uint32_t row_buf[4096];
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u || src_w > 4096u) return;
    const uint32_t exact_2x = (dst_w == src_w * 2u) ? 1u : 0u;
    const uint32_t exact_1x = (dst_w == src_w) ? 1u : 0u;
    const uint64_t x_step = ((uint64_t)src_w << 16) / (uint64_t)dst_w;
    const int do_bloom = (blm_r && blm_w > 0u && blm_h > 0u && bloom_str > 0.0005f);
    const int do_cas   = (sharp_str > 0.001f && src_w >= 16u && src_h >= 4u);
    const int is_lux   = (tonemap == 2);

    const __m256 vexp   = _mm256_set1_ps(exposure);
    const __m256 vblm   = _mm256_set1_ps(bloom_str);
    const __m256 vshp   = _mm256_set1_ps(sharp_str);
    const __m256 vq     = _mm256_set1_ps(0.25f);
    const __m256 vz0    = _mm256_setzero_ps();
    const __m256 v1     = _mm256_set1_ps(1.0f);
    const __m256 v255   = _mm256_set1_ps(255.0f);
    const __m256i valp  = _mm256_set1_epi32((int)0xFF000000u);
    const __m256 vinvw  = _mm256_set1_ps(1.0f / (float)src_w);
    const __m256 viota8 = _mm256_setr_ps(0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f, 6.5f, 7.5f);

    uint32_t last_sy = UINT32_MAX;
    uint32_t *last_dst_row = NULL;
    (void)non_temporal;

    for (uint32_t dy = y0; dy < y1; dy++) {
        uint32_t sy = (uint32_t)(((uint64_t)dy * (uint64_t)src_h) / (uint64_t)dst_h);
        if (sy >= src_h) sy = src_h - 1u;
        uint32_t *drow = dst_rgba + (size_t)dy * (size_t)dst_w;

        if (sy == last_sy && last_dst_row != NULL) {
            memcpy(drow, last_dst_row, (size_t)dst_w * 4u);
            continue;
        }

        const size_t soff = (size_t)sy * (size_t)src_w;
        const size_t sm1  = (size_t)(sy > 0u ? sy - 1u : 0u) * (size_t)src_w;
        const size_t sp1  = (size_t)(sy + 1u < src_h ? sy + 1u : src_h - 1u) * (size_t)src_w;
        const uint32_t by = do_bloom ? ((sy >> 2) < blm_h ? (sy >> 2) : (blm_h - 1u)) : 0u;
        const size_t boff = (size_t)by * (size_t)blm_w;
        uint32_t *out_row = exact_1x ? drow : row_buf;

        /* Precompute Bhaskara sin(v * PI) once per row for exact Lux Vignette */
        const float vy_n = ((float)sy + 0.5f) / (float)src_h;
        const float py_b = vy_n * (1.0f - vy_n);
        const __m256 vsin_y = _mm256_set1_ps((16.0f * py_b) / (5.0f - 4.0f * py_b));

        uint32_t sx = 0;
        for (; sx + 8u <= src_w; sx += 8u) {
            __m256 r = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + soff + sx)));
            __m256 g = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + soff + sx)));
            __m256 b = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + soff + sx)));

            if (do_cas && sx >= 1u && sx + 9u <= src_w) {
                /* 5-tap clamped Contrast Adaptive Sharpening (matches Lux SHARPEN=2 without ringing!) */
                __m256 rn = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + sm1 + sx)));
                __m256 rs = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + sp1 + sx)));
                __m256 rw = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + soff + sx - 1u)));
                __m256 re = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + soff + sx + 1u)));
                __m256 ravg = _mm256_mul_ps(_mm256_add_ps(_mm256_add_ps(rn, rs), _mm256_add_ps(rw, re)), vq);
                __m256 rmin = _mm256_min_ps(r, _mm256_min_ps(_mm256_min_ps(rn, rs), _mm256_min_ps(rw, re)));
                __m256 rmax = _mm256_max_ps(r, _mm256_max_ps(_mm256_max_ps(rn, rs), _mm256_max_ps(rw, re)));
                r = _mm256_min_ps(rmax, _mm256_max_ps(rmin, _mm256_fmadd_ps(_mm256_sub_ps(r, ravg), vshp, r)));

                __m256 gn = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + sm1 + sx)));
                __m256 gs = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + sp1 + sx)));
                __m256 gw = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + soff + sx - 1u)));
                __m256 ge = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + soff + sx + 1u)));
                __m256 gavg = _mm256_mul_ps(_mm256_add_ps(_mm256_add_ps(gn, gs), _mm256_add_ps(gw, ge)), vq);
                __m256 gmin = _mm256_min_ps(g, _mm256_min_ps(_mm256_min_ps(gn, gs), _mm256_min_ps(gw, ge)));
                __m256 gmax = _mm256_max_ps(g, _mm256_max_ps(_mm256_max_ps(gn, gs), _mm256_max_ps(gw, ge)));
                g = _mm256_min_ps(gmax, _mm256_max_ps(gmin, _mm256_fmadd_ps(_mm256_sub_ps(g, gavg), vshp, g)));

                __m256 bn = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + sm1 + sx)));
                __m256 bs = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + sp1 + sx)));
                __m256 bw = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + soff + sx - 1u)));
                __m256 be = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + soff + sx + 1u)));
                __m256 bavg = _mm256_mul_ps(_mm256_add_ps(_mm256_add_ps(bn, bs), _mm256_add_ps(bw, be)), vq);
                __m256 bmin = _mm256_min_ps(b, _mm256_min_ps(_mm256_min_ps(bn, bs), _mm256_min_ps(bw, be)));
                __m256 bmax = _mm256_max_ps(b, _mm256_max_ps(_mm256_max_ps(bn, bs), _mm256_max_ps(bw, be)));
                b = _mm256_min_ps(bmax, _mm256_max_ps(bmin, _mm256_fmadd_ps(_mm256_sub_ps(b, bavg), vshp, b)));
            }

            if (do_bloom) {
                const uint32_t bx0 = (sx >> 2) < blm_w ? (sx >> 2) : (blm_w - 1u);
                const uint32_t bx1 = (bx0 + 1u) < blm_w ? (bx0 + 1u) : (blm_w - 1u);
                __m256 br = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_broadcast_ss(blm_r + boff + bx0)),
                                                 _mm_broadcast_ss(blm_r + boff + bx1), 1);
                __m256 bg = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_broadcast_ss(blm_g + boff + bx0)),
                                                 _mm_broadcast_ss(blm_g + boff + bx1), 1);
                __m256 bb = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_broadcast_ss(blm_b + boff + bx0)),
                                                 _mm_broadcast_ss(blm_b + boff + bx1), 1);
                r = _mm256_fmadd_ps(br, vblm, r);
                g = _mm256_fmadd_ps(bg, vblm, g);
                b = _mm256_fmadd_ps(bb, vblm, b);
            }

            r = _mm256_mul_ps(_mm256_max_ps(r, vz0), vexp);
            g = _mm256_mul_ps(_mm256_max_ps(g, vz0), vexp);
            b = _mm256_mul_ps(_mm256_max_ps(b, vz0), vexp);

            if (is_lux) {
                /* Exact Lux composite5 + composite6: TonemapPrism2024 + Vignette + LinearTosRGB + ColorGrade + Grain! */
                lux_tonemap_prism2024_8(&r, &g, &b);

                /* Luminance-adaptive Vignette (composite5.glsl) */
                __m256 ux = _mm256_mul_ps(_mm256_add_ps(_mm256_set1_ps((float)sx), viota8), vinvw);
                __m256 px_b = _mm256_mul_ps(ux, _mm256_sub_ps(v1, ux));
                __m256 sin_x = _mm256_div_ps(_mm256_mul_ps(_mm256_set1_ps(16.0f), px_b),
                                             _mm256_fnmadd_ps(_mm256_set1_ps(4.0f), px_b, _mm256_set1_ps(5.0f)));
                __m256 v_raw = _mm256_max_ps(_mm256_set1_ps(1e-4f), _mm256_mul_ps(sin_x, vsin_y));
                __m256 luma = _mm256_fmadd_ps(r, _mm256_set1_ps(0.2125f),
                              _mm256_fmadd_ps(g, _mm256_set1_ps(0.7154f), _mm256_mul_ps(b, _mm256_set1_ps(0.0721f))));
                __m256 vig = vex_pow_8(v_raw, _mm256_div_ps(v1, _mm256_fmadd_ps(_mm256_set1_ps(8.0f), luma, v1)));
                vig = _mm256_fmadd_ps(vig, _mm256_set1_ps(0.76f), _mm256_set1_ps(0.24f));
                r = _mm256_mul_ps(r, vig);
                g = _mm256_mul_ps(g, vig);
                b = _mm256_mul_ps(b, vig);

                /* Exact IEC LinearTosRGB + Lux ColorGrade (Greens/Cyan HSV + Smooth3 contrast) */
                r = lux_linear_to_srgb8(r);
                g = lux_linear_to_srgb8(g);
                b = lux_linear_to_srgb8(b);
                lux_color_grade8(&r, &g, &b);

                /* Subtle film grain dither (+/- 1/256) preventing 8-bit sky banding */
                __m256i gh = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_add_epi32(_mm256_set1_epi32((int)sx),
                                              _mm256_setr_epi32(0,1,2,3,4,5,6,7)), _mm256_set1_epi32(374761393)),
                                              _mm256_set1_epi32((int)sy * 668265263));
                gh = _mm256_and_si256(_mm256_xor_si256(gh, _mm256_srli_epi32(gh, 13)), _mm256_set1_epi32(255));
                __m256 grn = _mm256_mul_ps(_mm256_sub_ps(_mm256_mul_ps(_mm256_cvtepi32_ps(gh), _mm256_set1_ps(1.0f / 255.0f)),
                                                         _mm256_set1_ps(0.5f)), _mm256_set1_ps(1.0f / 128.0f));
                r = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_add_ps(r, grn)));
                g = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_add_ps(g, grn)));
                b = _mm256_min_ps(v1, _mm256_max_ps(vz0, _mm256_add_ps(b, grn)));
            } else {
                if (tonemap) {
                    r = aces_tonemap8(r);
                    g = aces_tonemap8(g);
                    b = aces_tonemap8(b);
                }
                r = _mm256_sqrt_ps(_mm256_min_ps(_mm256_max_ps(r, vz0), v1));
                g = _mm256_sqrt_ps(_mm256_min_ps(_mm256_max_ps(g, vz0), v1));
                b = _mm256_sqrt_ps(_mm256_min_ps(_mm256_max_ps(b, vz0), v1));
            }

            __m256i ir = _mm256_cvttps_epi32(_mm256_mul_ps(r, v255));
            __m256i ig = _mm256_slli_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(g, v255)), 8);
            __m256i ib = _mm256_slli_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(b, v255)), 16);
            __m256i px = _mm256_or_si256(_mm256_or_si256(ir, ig), _mm256_or_si256(ib, valp));
            _mm256_storeu_si256((__m256i *)(out_row + sx), px);
        }

        if (!exact_1x) {
            if (exact_2x) {
                for (uint32_t x = 0; x + 8u <= src_w; x += 8u) {
                    __m256i v  = _mm256_loadu_si256((const __m256i *)(row_buf + x));
                    __m256i lo = _mm256_unpacklo_epi32(v, v);
                    __m256i hi = _mm256_unpackhi_epi32(v, v);
                    _mm256_storeu_si256((__m256i *)(drow + x * 2u + 0u), _mm256_permute2x128_si256(lo, hi, 0x20));
                    _mm256_storeu_si256((__m256i *)(drow + x * 2u + 8u), _mm256_permute2x128_si256(lo, hi, 0x31));
                }
            } else {
                uint64_t xf = 0;
                for (uint32_t dx = 0; dx < dst_w; dx++) {
                    uint32_t x = (uint32_t)(xf >> 16);
                    if (x >= src_w) x = src_w - 1u;
                    drow[dx] = row_buf[x];
                    xf += x_step;
                }
            }
        }
        last_sy = sy;
        last_dst_row = drow;
    }
}

/* ================================================================ 8-CORE PURE-VEX OPTICAL-FLOW LUMA & BIDIRECTIONAL WARP */

static inline __m256i f16s_luma16_u16_avx2(const uint32_t *p, __m256i w_rgb)
{
    /* 16 RGBA8 pixels -> 16 BT.601 luma values in [0..32640] (38*R + 75*G + 15*B), exact sequential order. */
    __m256i p0 = _mm256_loadu_si256((const __m256i *)(p + 0u));
    __m256i p1 = _mm256_loadu_si256((const __m256i *)(p + 8u));
    __m256i q0 = _mm256_maddubs_epi16(p0, w_rgb);
    __m256i q1 = _mm256_maddubs_epi16(p1, w_rgb);
    return _mm256_permute4x64_epi64(_mm256_hadd_epi16(q0, q1), 0xD8);
}

static void f16s_rgba_to_luma_rows(uint8_t *dst_luma, const uint32_t *src_rgba,
                                   uint32_t src_w, uint32_t src_h,
                                   uint32_t dst_w, uint32_t dst_h,
                                   uint32_t y0, uint32_t y1, int non_temporal)
{
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;
    /* Signed byte weights [38, 75, 15, 0] sum to 128 -> BT.601 (0.2969, 0.5859, 0.1172). */
    const __m256i w_rgb = _mm256_set1_epi32(0x000F4B26);
    const __m256i v64   = _mm256_set1_epi16(64);
    const __m256i v128  = _mm256_set1_epi16(128);
    const int exact_1x = (dst_w == src_w && dst_h == src_h);
    const int exact_2x = (dst_w * 2u == src_w && dst_h * 2u == src_h);
    const int use_nt = non_temporal && (((uintptr_t)dst_luma & 31u) == 0u) && ((dst_w & 31u) == 0u);

    if (exact_1x) {
        for (uint32_t y = y0; y < y1; y++) {
            const uint32_t *srow = src_rgba + (size_t)y * (size_t)src_w;
            uint8_t *drow = dst_luma + (size_t)y * (size_t)dst_w;
            uint32_t x = 0;
            for (; x + 32u <= dst_w; x += 32u) {
                __m256i l0 = _mm256_srli_epi16(_mm256_add_epi16(f16s_luma16_u16_avx2(srow + x, w_rgb), v64), 7);
                __m256i l1 = _mm256_srli_epi16(_mm256_add_epi16(f16s_luma16_u16_avx2(srow + x + 16u, w_rgb), v64), 7);
                __m256i pk = _mm256_permute4x64_epi64(_mm256_packus_epi16(l0, l1), 0xD8);
                if (use_nt) _mm256_stream_si256((__m256i *)(drow + x), pk);
                else        _mm256_storeu_si256((__m256i *)(drow + x), pk);
            }
            for (; x < dst_w; x++) {
                uint32_t px = srow[x];
                uint32_t r = px & 0xFFu, g = (px >> 8) & 0xFFu, b = (px >> 16) & 0xFFu;
                drow[x] = (uint8_t)((38u * r + 75u * g + 15u * b + 64u) >> 7);
            }
        }
    } else if (exact_2x) {
        for (uint32_t y = y0; y < y1; y++) {
            const uint32_t *r0 = src_rgba + (size_t)(y * 2u) * (size_t)src_w;
            const uint32_t *r1 = r0 + (size_t)src_w;
            uint8_t *drow = dst_luma + (size_t)y * (size_t)dst_w;
            uint32_t x = 0;
            for (; x + 32u <= dst_w; x += 32u) {
                const uint32_t sx = x * 2u;
                __m256i va0 = _mm256_avg_epu16(f16s_luma16_u16_avx2(r0 + sx +  0u, w_rgb),
                                               f16s_luma16_u16_avx2(r1 + sx +  0u, w_rgb));
                __m256i va1 = _mm256_avg_epu16(f16s_luma16_u16_avx2(r0 + sx + 16u, w_rgb),
                                               f16s_luma16_u16_avx2(r1 + sx + 16u, w_rgb));
                __m256i h0  = _mm256_permute4x64_epi64(_mm256_hadd_epi16(va0, va1), 0xD8);
                __m256i u0  = _mm256_srli_epi16(_mm256_add_epi16(h0, v128), 8);

                __m256i vb0 = _mm256_avg_epu16(f16s_luma16_u16_avx2(r0 + sx + 32u, w_rgb),
                                               f16s_luma16_u16_avx2(r1 + sx + 32u, w_rgb));
                __m256i vb1 = _mm256_avg_epu16(f16s_luma16_u16_avx2(r0 + sx + 48u, w_rgb),
                                               f16s_luma16_u16_avx2(r1 + sx + 48u, w_rgb));
                __m256i h1  = _mm256_permute4x64_epi64(_mm256_hadd_epi16(vb0, vb1), 0xD8);
                __m256i u1  = _mm256_srli_epi16(_mm256_add_epi16(h1, v128), 8);

                __m256i pk  = _mm256_permute4x64_epi64(_mm256_packus_epi16(u0, u1), 0xD8);
                if (use_nt) _mm256_stream_si256((__m256i *)(drow + x), pk);
                else        _mm256_storeu_si256((__m256i *)(drow + x), pk);
            }
            for (; x < dst_w; x++) {
                uint32_t sx = x * 2u;
                uint32_t p00 = r0[sx], p01 = r0[sx + 1u], p10 = r1[sx], p11 = r1[sx + 1u];
                uint32_t r = (p00 & 0xFFu) + (p01 & 0xFFu) + (p10 & 0xFFu) + (p11 & 0xFFu);
                uint32_t g = ((p00 >> 8) & 0xFFu) + ((p01 >> 8) & 0xFFu) + ((p10 >> 8) & 0xFFu) + ((p11 >> 8) & 0xFFu);
                uint32_t b = ((p00 >> 16) & 0xFFu) + ((p01 >> 16) & 0xFFu) + ((p10 >> 16) & 0xFFu) + ((p11 >> 16) & 0xFFu);
                drow[x] = (uint8_t)((38u * r + 75u * g + 15u * b + 256u) >> 9);
            }
        }
    } else {
        const uint64_t x_step = ((uint64_t)src_w << 16) / (uint64_t)dst_w;
        for (uint32_t y = y0; y < y1; y++) {
            uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)src_h) / (uint64_t)dst_h);
            if (sy >= src_h) sy = src_h - 1u;
            const uint32_t *srow = src_rgba + (size_t)sy * (size_t)src_w;
            uint8_t *drow = dst_luma + (size_t)y * (size_t)dst_w;
            uint64_t xf = 0;
            for (uint32_t x = 0; x < dst_w; x++) {
                uint32_t sx = (uint32_t)(xf >> 16);
                if (sx >= src_w) sx = src_w - 1u;
                uint32_t px = srow[sx];
                uint32_t r = px & 0xFFu, g = (px >> 8) & 0xFFu, b = (px >> 16) & 0xFFu;
                drow[x] = (uint8_t)((38u * r + 75u * g + 15u * b + 64u) >> 7);
                xf += x_step;
            }
        }
    }
    if (use_nt) _mm_sfence();
}

static inline int32_t fg_clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void fg_split_vec(int16_t vx, int16_t vy, int32_t sx_q8, int32_t sy_q8,
                                int32_t *ax, int32_t *ay, int32_t *bx, int32_t *by)
{
    int32_t fx = ((int32_t)vx * sx_q8) / 256;
    int32_t fy = ((int32_t)vy * sy_q8) / 256;
    int32_t hx = fx / 2;
    int32_t hy = fy / 2;
    *ax = hx;
    *bx = fx - hx;
    *ay = hy;
    *by = fy - hy;
}

static inline uint32_t fg_max_rgb_diff(uint32_t pa, uint32_t pb)
{
    uint32_t ra = pa & 0xFFu, ga = (pa >> 8) & 0xFFu, ba = (pa >> 16) & 0xFFu;
    uint32_t rb = pb & 0xFFu, gb = (pb >> 8) & 0xFFu, bb = (pb >> 16) & 0xFFu;
    uint32_t dr = ra > rb ? ra - rb : rb - ra;
    uint32_t dg = ga > gb ? ga - gb : gb - ga;
    uint32_t db = ba > bb ? ba - bb : bb - ba;
    uint32_t m = dr > dg ? dr : dg;
    return m > db ? m : db;
}

static inline uint32_t fg_blend_px_scalar(uint32_t pa, uint32_t pb, uint32_t sa_at_b, uint32_t sb_at_a,
                                          uint32_t cur_a, uint32_t cur_b, int disocc, int hud_zero)
{
    uint32_t wd = fg_max_rgb_diff(pa, pb);
    if (hud_zero && wd > 16u) {
        if ((cur_a & 0x00FFFFFFu) == (cur_b & 0x00FFFFFFu)) return cur_b | 0xFF000000u;
        if (wd > 32u) {
            int a_is_hud = ((pa & 0x00FFFFFFu) == (sb_at_a & 0x00FFFFFFu));
            int b_is_hud = ((pb & 0x00FFFFFFu) == (sa_at_b & 0x00FFFFFFu));
            if (a_is_hud && !b_is_hud) return pb | 0xFF000000u;
            if (b_is_hud && !a_is_hud) return pa | 0xFF000000u;
        }
    }
    if (disocc && wd > 96u) return pb | 0xFF000000u;
    uint32_t rr = ((pa & 0xFFu) + (pb & 0xFFu) + 1u) >> 1;
    uint32_t gg = (((pa >> 8) & 0xFFu) + ((pb >> 8) & 0xFFu) + 1u) >> 1;
    uint32_t bb = (((pa >> 16) & 0xFFu) + ((pb >> 16) & 0xFFu) + 1u) >> 1;
    return 0xFF000000u | (bb << 16) | (gg << 8) | rr;
}

static void f16s_fg_warp_rgba8_tiles(uint32_t *dst_rgba, const uint32_t *frame_a, const uint32_t *frame_b,
                                     const int16_t *vecs_xy, uint32_t w, uint32_t h,
                                     uint32_t lw, uint32_t lh, uint32_t ty0, uint32_t ty1,
                                     uint32_t flags, int non_temporal)
{
    if (w == 0u || h == 0u || lw == 0u || lh == 0u) return;
    const uint32_t bw = (lw + 7u) / 8u;
    const uint32_t bh = (lh + 7u) / 8u;
    if (bw == 0u || bh == 0u) return;

    const int32_t iw = (int32_t)w, ih = (int32_t)h;
    const int32_t sx_q8 = (int32_t)(((uint64_t)w * 256ULL + (uint64_t)(lw >> 1)) / (uint64_t)lw);
    const int32_t sy_q8 = (int32_t)(((uint64_t)h * 256ULL + (uint64_t)(lh >> 1)) / (uint64_t)lh);
    const int disocc   = (flags & F16S_FG_WARP_DISOCC) != 0u;
    const int hud_zero = (flags & F16S_FG_WARP_HUD_ZERO) != 0u;
    const __m256i valp   = _mm256_set1_epi32((int)0xFF000000u);
    const __m256i vrgb   = _mm256_set1_epi32(0x00FFFFFF);
    const __m256i vthr96 = _mm256_set1_epi8(96);
    const __m256i vthr32 = _mm256_set1_epi8(32);
    const __m256i vthr16 = _mm256_set1_epi8(16);
    const __m256i vz0    = _mm256_setzero_si256();
    (void)non_temporal;

    for (uint32_t by = ty0; by < ty1; by++) {
        const uint32_t py0 = (uint32_t)(((uint64_t)by * (uint64_t)h) / (uint64_t)bh);
        const uint32_t py1 = (uint32_t)(((uint64_t)(by + 1u) * (uint64_t)h) / (uint64_t)bh);
        const uint32_t th  = py1 - py0;
        const uint32_t th_half = (th > 1u) ? (th >> 1) : 1u;

        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint32_t px0 = (uint32_t)(((uint64_t)bx * (uint64_t)w) / (uint64_t)bw);
            const uint32_t px1 = (uint32_t)(((uint64_t)(bx + 1u) * (uint64_t)w) / (uint64_t)bw);
            const uint32_t tw  = px1 - px0;
            const uint32_t tw_half = (tw > 1u) ? (tw >> 1) : 1u;

            /* Gather 3x3 surrounding motion vectors */
            int16_t nx[3][3], ny[3][3];
            int same = 1;
            int16_t ref_x = 0, ref_y = 0;
            for (int dy = 0; dy < 3; dy++) {
                int32_t syb = fg_clamp_i32((int32_t)by + dy - 1, 0, (int32_t)bh - 1);
                for (int dx = 0; dx < 3; dx++) {
                    int32_t sxb = fg_clamp_i32((int32_t)bx + dx - 1, 0, (int32_t)bw - 1);
                    size_t vi = ((size_t)syb * (size_t)bw + (size_t)sxb) * 2u;
                    nx[dy][dx] = vecs_xy[vi + 0u];
                    ny[dy][dx] = vecs_xy[vi + 1u];
                    if (dy == 0 && dx == 0) {
                        ref_x = nx[0][0];
                        ref_y = ny[0][0];
                    } else if (nx[dy][dx] != ref_x || ny[dy][dx] != ref_y) {
                        same = 0;
                    }
                }
            }

            if (same) {
                if (ref_x == 0 && ref_y == 0 && hud_zero) {
                    /* Static / HUD tile: exact frame_b passthrough (zero text/crosshair ghosting) */
                    for (uint32_t y = py0; y < py1; y++) {
                        const uint32_t *sb = frame_b + (size_t)y * (size_t)w + px0;
                        uint32_t *dst = dst_rgba + (size_t)y * (size_t)w + px0;
                        uint32_t c = 0;
                        for (; c + 8u <= tw; c += 8u) {
                            __m256i vb = _mm256_loadu_si256((const __m256i *)(sb + c));
                            _mm256_storeu_si256((__m256i *)(dst + c), _mm256_or_si256(vb, valp));
                        }
                        for (; c < tw; c++) dst[c] = sb[c] | 0xFF000000u;
                    }
                    continue;
                }
                int32_t ax, ay, bvx, bvy;
                fg_split_vec(ref_x, ref_y, sx_q8, sy_q8, &ax, &ay, &bvx, &bvy);
                const int interior_x = ((int32_t)px0 + ax >= 0) && ((int32_t)px1 + ax <= iw)
                                    && ((int32_t)px0 - bvx >= 0) && ((int32_t)px1 - bvx <= iw);
                for (uint32_t y = py0; y < py1; y++) {
                    const uint32_t ya = (uint32_t)fg_clamp_i32((int32_t)y + ay, 0, ih - 1);
                    const uint32_t yb = (uint32_t)fg_clamp_i32((int32_t)y - bvy, 0, ih - 1);
                    const uint32_t *ra  = frame_a + (size_t)ya * (size_t)w;
                    const uint32_t *rb  = frame_b + (size_t)yb * (size_t)w;
                    const uint32_t *rba = frame_b + (size_t)ya * (size_t)w;
                    const uint32_t *rab = frame_a + (size_t)yb * (size_t)w;
                    const uint32_t *ca  = frame_a + (size_t)y * (size_t)w + px0;
                    const uint32_t *cb  = frame_b + (size_t)y * (size_t)w + px0;
                    uint32_t *dst = dst_rgba + (size_t)y * (size_t)w + px0;

                    if (interior_x) {
                        const uint32_t *sa  = ra  + ((int32_t)px0 + ax);
                        const uint32_t *sb  = rb  + ((int32_t)px0 - bvx);
                        const uint32_t *sba = rba + ((int32_t)px0 + ax);
                        const uint32_t *sab = rab + ((int32_t)px0 - bvx);
                        uint32_t c = 0;
                        for (; c + 8u <= tw; c += 8u) {
                            __m256i va  = _mm256_loadu_si256((const __m256i *)(sa + c));
                            __m256i vb  = _mm256_loadu_si256((const __m256i *)(sb + c));
                            __m256i out = _mm256_avg_epu8(va, vb);
                            if (disocc || hud_zero) {
                                __m256i diff = _mm256_or_si256(_mm256_subs_epu8(va, vb), _mm256_subs_epu8(vb, va));
                                if (disocc) {
                                    __m256i o96 = _mm256_and_si256(_mm256_subs_epu8(diff, vthr96), vrgb);
                                    __m256i ok  = _mm256_cmpeq_epi32(o96, vz0);
                                    out = _mm256_blendv_epi8(vb, out, ok);
                                }
                                if (hud_zero) {
                                    /* Branchless Static-HUD Pixel Rescue + Ghost-Echo Suppression:
                                     * 1) If warped lookup hit static HUD pixel in A (va == B[x+ax]), pick clean vb.
                                     * 2) If warped lookup hit static HUD pixel in B (vb == A[x-bx]), pick clean va.
                                     * 3) If current unshifted pixel (x,y) is exact static HUD (ca == cb) and warped differs, keep cb. */
                                    __m256i o32 = _mm256_and_si256(_mm256_subs_epu8(diff, vthr32), vrgb);
                                    __m256i m32 = _mm256_andnot_si256(_mm256_cmpeq_epi32(o32, vz0), _mm256_set1_epi32(-1));
                                    if (!_mm256_testz_si256(m32, m32)) {
                                        __m256i vsba = _mm256_loadu_si256((const __m256i *)(sba + c));
                                        __m256i vsab = _mm256_loadu_si256((const __m256i *)(sab + c));
                                        __m256i ahud = _mm256_cmpeq_epi32(_mm256_and_si256(va, vrgb), _mm256_and_si256(vsba, vrgb));
                                        __m256i bhud = _mm256_cmpeq_epi32(_mm256_and_si256(vb, vrgb), _mm256_and_si256(vsab, vrgb));
                                        __m256i pick_b = _mm256_and_si256(m32, _mm256_andnot_si256(bhud, ahud));
                                        __m256i pick_a = _mm256_and_si256(m32, _mm256_andnot_si256(ahud, bhud));
                                        out = _mm256_blendv_epi8(out, vb, pick_b);
                                        out = _mm256_blendv_epi8(out, va, pick_a);
                                    }
                                    __m256i o16 = _mm256_and_si256(_mm256_subs_epu8(diff, vthr16), vrgb);
                                    __m256i m16 = _mm256_andnot_si256(_mm256_cmpeq_epi32(o16, vz0), _mm256_set1_epi32(-1));
                                    if (!_mm256_testz_si256(m16, m16)) {
                                        __m256i vca = _mm256_loadu_si256((const __m256i *)(ca + c));
                                        __m256i vcb = _mm256_loadu_si256((const __m256i *)(cb + c));
                                        __m256i cur_stat = _mm256_cmpeq_epi32(_mm256_and_si256(vca, vrgb), _mm256_and_si256(vcb, vrgb));
                                        out = _mm256_blendv_epi8(out, vcb, _mm256_and_si256(m16, cur_stat));
                                    }
                                }
                            }
                            _mm256_storeu_si256((__m256i *)(dst + c), _mm256_or_si256(out, valp));
                        }
                        for (; c < tw; c++) {
                            dst[c] = fg_blend_px_scalar(sa[c], sb[c], sab[c], sba[c], ca[c], cb[c], disocc, hud_zero);
                        }
                    } else {
                        for (uint32_t c = 0; c < tw; c++) {
                            int32_t x = (int32_t)(px0 + c);
                            int32_t xa = fg_clamp_i32(x + ax, 0, iw - 1);
                            int32_t xb = fg_clamp_i32(x - bvx, 0, iw - 1);
                            dst[c] = fg_blend_px_scalar(ra[xa], rb[xb], rab[xb], rba[xa], ca[c], cb[c], disocc, hud_zero);
                        }
                    }
                }
                continue;
            }

            /* Motion-boundary tile: seamless 4-block triangle-weighted bilinear warp (exact MVEX-OpticalFlow math) */
            int32_t ax3[3][3], ay3[3][3], bx3[3][3], by3[3][3];
            for (int dy = 0; dy < 3; dy++) {
                for (int dx = 0; dx < 3; dx++) {
                    fg_split_vec(nx[dy][dx], ny[dy][dx], sx_q8, sy_q8,
                                 &ax3[dy][dx], &ay3[dy][dx], &bx3[dy][dx], &by3[dy][dx]);
                }
            }
            for (uint32_t y = py0; y < py1; y++) {
                const uint32_t ry = y - py0;
                const int y_other = (ry < th_half) ? 0 : 2;
                const uint32_t wy_other = (ry < th_half)
                    ? (((th_half - ry) * 128u) / th_half)
                    : (((ry - th_half) * 128u) / (th - th_half > 0u ? th - th_half : 1u));
                const uint32_t wy_self = 256u - wy_other;
                const int y_idx[2] = { 1, y_other };
                const uint32_t wy[2] = { wy_self, wy_other };
                uint32_t *dst = dst_rgba + (size_t)y * (size_t)w;

                for (uint32_t x = px0; x < px1; x++) {
                    const uint32_t cur_a = frame_a[(size_t)y * (size_t)w + x];
                    const uint32_t cur_b = frame_b[(size_t)y * (size_t)w + x];
                    if (hud_zero && ((cur_a & 0x00FFFFFFu) == (cur_b & 0x00FFFFFFu))) {
                        /* Exact static HUD pixel on motion boundary -> crisp zero-ghost passthrough */
                        dst[x] = cur_b | 0xFF000000u;
                        continue;
                    }
                    const uint32_t rx = x - px0;
                    const int x_other = (rx < tw_half) ? 0 : 2;
                    const uint32_t wx_other = (rx < tw_half)
                        ? (((tw_half - rx) * 128u) / tw_half)
                        : (((rx - tw_half) * 128u) / (tw - tw_half > 0u ? tw - tw_half : 1u));
                    const uint32_t wx_self = 256u - wx_other;
                    const int x_idx[2] = { 1, x_other };
                    const uint32_t wx[2] = { wx_self, wx_other };

                    uint32_t acc_r = 0, acc_g = 0, acc_b = 0;
                    for (int ky = 0; ky < 2; ky++) {
                        int iy = y_idx[ky];
                        for (int kx = 0; kx < 2; kx++) {
                            int ix = x_idx[kx];
                            uint32_t w_q8 = (wy[ky] * wx[kx]) >> 8;
                            int32_t xa = fg_clamp_i32((int32_t)x + ax3[iy][ix], 0, iw - 1);
                            int32_t ya = fg_clamp_i32((int32_t)y + ay3[iy][ix], 0, ih - 1);
                            int32_t xb = fg_clamp_i32((int32_t)x - bx3[iy][ix], 0, iw - 1);
                            int32_t yb = fg_clamp_i32((int32_t)y - by3[iy][ix], 0, ih - 1);
                            size_t ia = (size_t)ya * (size_t)w + (size_t)xa;
                            size_t ib = (size_t)yb * (size_t)w + (size_t)xb;
                            uint32_t pa = frame_a[ia], pb = frame_b[ib];
                            uint32_t wd = fg_max_rgb_diff(pa, pb);
                            if (hud_zero && wd > 32u) {
                                int a_hud = ((pa & 0x00FFFFFFu) == (frame_b[ia] & 0x00FFFFFFu));
                                int b_hud = ((pb & 0x00FFFFFFu) == (frame_a[ib] & 0x00FFFFFFu));
                                if (a_hud && !b_hud) pa = pb;
                                else if (b_hud && !a_hud) pb = pa;
                            } else if (disocc && wd > 96u) {
                                pa = pb;
                            }
                            acc_r += w_q8 * ((pa & 0xFFu) + (pb & 0xFFu));
                            acc_g += w_q8 * (((pa >> 8) & 0xFFu) + ((pb >> 8) & 0xFFu));
                            acc_b += w_q8 * (((pa >> 16) & 0xFFu) + ((pb >> 16) & 0xFFu));
                        }
                    }
                    uint32_t rr = (acc_r + 256u) >> 9; if (rr > 255u) rr = 255u;
                    uint32_t gg = (acc_g + 256u) >> 9; if (gg > 255u) gg = 255u;
                    uint32_t bb = (acc_b + 256u) >> 9; if (bb > 255u) bb = 255u;
                    dst[x] = 0xFF000000u | (bb << 16) | (gg << 8) | rr;
                }
            }
        }
    }
}

static inline void f16s_wake_worker(struct f16s_worker_slot *w, uint64_t next_ep)
{
    __atomic_store_n(&w->epoch, next_ep, __ATOMIC_RELEASE);
    __atomic_store_n(&w->futex_ep, (uint32_t)next_ep, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&w->sleeping, __ATOMIC_ACQUIRE) != 0u) {
        f16s_futex_wake(&w->futex_ep);
    }
}

static inline void f16s_wait_worker_done(struct f16s_worker_slot *w, uint64_t target)
{
    unsigned spins = 0;
    while (__atomic_load_n(&w->done_epoch, __ATOMIC_ACQUIRE) < target) {
        if (spins < 256u) {
            _mm_pause();
        } else {
            sched_yield();
        }
        spins++;
    }
}

static void *f16s_worker_main(void *arg)
{
    struct f16s_worker_slot *w = (struct f16s_worker_slot *)arg;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET((int)w->cpu_id, &set);
    (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);

    uint64_t seen = 0;
    for (;;) {
        uint64_t ep = __atomic_load_n(&w->epoch, __ATOMIC_ACQUIRE);
        if (ep == seen) {
            /* Brief 32-pause window (~0.5 us) for back-to-back bursts, then true 0% CPU futex sleep */
            for (int sp = 0; sp < 32; sp++) {
                _mm_pause();
                ep = __atomic_load_n(&w->epoch, __ATOMIC_ACQUIRE);
                if (ep != seen) break;
            }
            if (ep == seen) {
                __atomic_store_n(&w->sleeping, 1u, __ATOMIC_SEQ_CST);
                ep = __atomic_load_n(&w->epoch, __ATOMIC_ACQUIRE);
                if (ep == seen) {
                    f16s_futex_wait(&w->futex_ep, (uint32_t)seen);
                }
                __atomic_store_n(&w->sleeping, 0u, __ATOMIC_RELAXED);
                continue;
            }
        }
        seen = ep;
        const uint32_t op = w->op;
        if (op == F16S_TASK_STOP) {
            __atomic_store_n(&w->done_epoch, seen, __ATOMIC_RELEASE);
            return NULL;
        }
        float psum = 0.0f;
        if (op == F16S_TASK_PACK) {
            f16s_pack_f32_to_f16_avx2((uint16_t *)w->dst, (const float *)w->src, w->count,
                                      w->scale, w->bias, w->non_temporal,
                                      w->want_sum ? &psum : NULL);
        } else if (op == F16S_TASK_UNPACK) {
            f16s_unpack_f16_to_f32_avx2((float *)w->dst, (const uint16_t *)w->src, w->count,
                                        w->scale, w->bias, w->non_temporal,
                                        w->want_sum ? &psum : NULL);
        } else if (op == F16S_TASK_HDR_RGBA8) {
            f16s_hdr_f16_to_rgba8_avx2((uint32_t *)w->dst, (const uint16_t *)w->src,
                                       (const uint16_t *)w->src2, (const uint16_t *)w->src3,
                                       w->count, w->scale, w->tonemap, w->non_temporal);
        } else if (op == F16S_TASK_HDR_RGBA8_SCALE) {
            f16s_hdr_f16_to_rgba8_scale_rows((uint32_t *)w->dst, (const uint16_t *)w->src,
                                             (const uint16_t *)w->src2, (const uint16_t *)w->src3,
                                             w->src_w, w->src_h, w->dst_w, w->dst_h,
                                             w->dst_y0, w->dst_y1, w->scale, w->tonemap, w->non_temporal);
        } else if (op == F16S_TASK_HDR_POST) {
            f16s_hdr_f16_post_rows((uint32_t *)w->dst, (const uint16_t *)w->src,
                                   (const uint16_t *)w->src2, (const uint16_t *)w->src3,
                                   w->bloom_r, w->bloom_g, w->bloom_b, w->bloom_w, w->bloom_h,
                                   w->src_w, w->src_h, w->dst_w, w->dst_h,
                                   w->dst_y0, w->dst_y1, w->scale, w->bloom_str, w->sharp_str,
                                   w->tonemap, w->non_temporal);
        } else if (op == F16S_TASK_RGBA_LUMA) {
            f16s_rgba_to_luma_rows((uint8_t *)w->dst, (const uint32_t *)w->src,
                                   w->src_w, w->src_h, w->dst_w, w->dst_h,
                                   w->dst_y0, w->dst_y1, w->non_temporal);
        } else if (op == F16S_TASK_FG_WARP) {
            f16s_fg_warp_rgba8_tiles((uint32_t *)w->dst, (const uint32_t *)w->src,
                                     (const uint32_t *)w->src2, (const int16_t *)w->src3,
                                     w->src_w, w->src_h, w->dst_w, w->dst_h,
                                     w->dst_y0, w->dst_y1, (uint32_t)w->tonemap, w->non_temporal);
        }
        w->partial_sum = psum;
        __atomic_store_n(&w->done_epoch, seen, __ATOMIC_RELEASE);
    }
}

struct f16s_pool *f16s_pool_create(uint32_t max_workers)
{
    struct f16s_pool *p = NULL;
    if (posix_memalign((void **)&p, 64, sizeof(*p)) != 0 || !p) return NULL;
    memset(p, 0, sizeof(*p));

    uint32_t want = (max_workers == 0 || max_workers > F16S_MAX_WORKERS) ? F16S_MAX_WORKERS : max_workers;
    uint32_t n_smt = 0;
    uint32_t n_phys = discover_physical_cores(p->phys_cpus, want, p->free_smt_cpus, F16S_MAX_WORKERS, &n_smt);
    p->n_workers = n_phys;
    p->n_free_smt = n_smt;

    /* Worker 0..n_workers-1 each pin 1:1 to a distinct physical core (cpu0..cpu7 on Ryzen 7 5800X). */
    for (uint32_t i = 0; i < p->n_workers; i++) {
        p->workers[i].cpu_id = p->phys_cpus[i];
        p->workers[i].epoch = 0;
        p->workers[i].done_epoch = 0;
        if (pthread_create(&p->workers[i].tid, NULL, f16s_worker_main, &p->workers[i]) != 0) {
            p->n_workers = i;
            break;
        }
    }
    return p;
}

void f16s_pool_destroy(struct f16s_pool *pool)
{
    if (!pool) return;
    for (uint32_t i = 0; i < pool->n_workers; i++) {
        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = F16S_TASK_STOP;
        f16s_wake_worker(w, w->epoch + 1u);
    }
    for (uint32_t i = 0; i < pool->n_workers; i++) {
        pthread_join(pool->workers[i].tid, NULL);
    }
    free(pool->bloom_buf);
    free(pool);
}

void f16s_pool_get_stats(const struct f16s_pool *pool, struct f16s_pool_stats *out)
{
    if (!pool || !out) return;
    memset(out, 0, sizeof(*out));
    out->n_workers = pool->n_workers;
    out->n_free_smt = pool->n_free_smt;
    memcpy(out->phys_cpus, pool->phys_cpus, sizeof(out->phys_cpus));
    memcpy(out->free_smt_cpus, pool->free_smt_cpus, sizeof(out->free_smt_cpus));
    out->f32_to_f16_elems = __atomic_load_n(&pool->stat_pack_elems, __ATOMIC_RELAXED);
    out->f16_to_f32_elems = __atomic_load_n(&pool->stat_unpack_elems, __ATOMIC_RELAXED);
    out->pcie_bytes_saved = (out->f32_to_f16_elems + out->f16_to_f32_elems) * 2ULL;
    out->images_submitted = __atomic_load_n(&pool->stat_images_submitted, __ATOMIC_RELAXED);
    out->images_completed = __atomic_load_n(&pool->stat_images_completed, __ATOMIC_RELAXED);
    out->ooo_completions  = __atomic_load_n(&pool->stat_ooo_completions, __ATOMIC_RELAXED);
}

static void f16s_dispatch_striped(struct f16s_pool *pool, uint32_t op, void *dst, const void *src,
                                  size_t n, float scale, float bias, int non_temporal, float *out_sum)
{
    if (n == 0) { if (out_sum) *out_sum = 0.0f; return; }
    /* Small bursts (< 4096 elems = 8 KiB F16) run inline to avoid cross-core wakeup overhead. */
    if (!pool || pool->n_workers <= 1u || n < 4096u) {
        if (op == F16S_TASK_PACK) {
            f16s_pack_f32_to_f16_avx2((uint16_t *)dst, (const float *)src, n, scale, bias, non_temporal, out_sum);
        } else {
            f16s_unpack_f16_to_f32_avx2((float *)dst, (const uint16_t *)src, n, scale, bias, non_temporal, out_sum);
        }
        return;
    }

    const uint32_t nw = pool->n_workers;
    /* Align every stripe boundary to 32 elements (64 B F16 / 128 B F32) -> 0 cache-line sharing! */
    const size_t chunk = (((n + nw - 1u) / nw) + 31u) & ~(size_t)31u;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];

    for (uint32_t i = 0; i < nw; i++) {
        size_t lo = (size_t)i * chunk;
        if (lo >= n) break;
        size_t hi = lo + chunk;
        if (hi > n) hi = n;
        size_t cnt = hi - lo;

        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = op;
        w->non_temporal = non_temporal;
        w->scale = scale;
        w->bias = bias;
        w->dst = (op == F16S_TASK_PACK) ? (void *)((uint16_t *)dst + lo) : (void *)((float *)dst + lo);
        w->src = (op == F16S_TASK_PACK) ? (const void *)((const float *)src + lo) : (const void *)((const uint16_t *)src + lo);
        w->count = cnt;
        w->want_sum = (out_sum != NULL);
        uint64_t next_ep = w->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(w, next_ep);
        launched++;
    }

    float total_sum = 0.0f;
    for (uint32_t i = 0; i < launched; i++) {
        struct f16s_worker_slot *w = &pool->workers[i];
        f16s_wait_worker_done(w, targets[i]);
        if (out_sum) total_sum += w->partial_sum;
    }
    if (out_sum) *out_sum = total_sum;
}

void f16s_pack_parallel(struct f16s_pool *pool, uint16_t *dst_f16, const float *src_f32,
                        size_t n, float scale, float bias, int non_temporal, float *out_sum)
{
    f16s_dispatch_striped(pool, F16S_TASK_PACK, dst_f16, src_f32, n, scale, bias, non_temporal, out_sum);
    if (pool) __atomic_add_fetch(&pool->stat_pack_elems, (uint64_t)n, __ATOMIC_RELAXED);
}

void f16s_unpack_parallel(struct f16s_pool *pool, float *dst_f32, const uint16_t *src_f16,
                          size_t n, float scale, float bias, int non_temporal, float *out_sum)
{
    f16s_dispatch_striped(pool, F16S_TASK_UNPACK, dst_f32, src_f16, n, scale, bias, non_temporal, out_sum);
    if (pool) __atomic_add_fetch(&pool->stat_unpack_elems, (uint64_t)n, __ATOMIC_RELAXED);
}

void f16s_hdr_f16_to_rgba8_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                    const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                    size_t n_pixels, float exposure, int tonemap, int non_temporal)
{
    if (n_pixels == 0) return;
    if (!pool || pool->n_workers <= 1u || n_pixels < 4096u) {
        f16s_hdr_f16_to_rgba8_avx2(dst_rgba, src_r, src_g, src_b, n_pixels, exposure, tonemap, non_temporal);
        return;
    }
    const uint32_t nw = pool->n_workers;
    const size_t chunk = (((n_pixels + nw - 1u) / nw) + 31u) & ~(size_t)31u;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];
    for (uint32_t i = 0; i < nw; i++) {
        size_t lo = (size_t)i * chunk;
        if (lo >= n_pixels) break;
        size_t hi = lo + chunk;
        if (hi > n_pixels) hi = n_pixels;
        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = F16S_TASK_HDR_RGBA8;
        w->non_temporal = non_temporal;
        w->tonemap = tonemap;
        w->scale = exposure;
        w->dst = dst_rgba + lo;
        w->src = src_r + lo;
        w->src2 = src_g + lo;
        w->src3 = src_b + lo;
        w->count = hi - lo;
        w->want_sum = 0;
        uint64_t next_ep = w->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(w, next_ep);
        launched++;
    }
    for (uint32_t i = 0; i < launched; i++) {
        f16s_wait_worker_done(&pool->workers[i], targets[i]);
    }
    __atomic_add_fetch(&pool->stat_unpack_elems, (uint64_t)n_pixels * 3ULL, __ATOMIC_RELAXED);
}

void f16s_hdr_f16_to_rgba8_scale_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                          const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                          uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                          float exposure, int tonemap, int non_temporal)
{
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;
    if (src_w == dst_w && src_h == dst_h) {
        f16s_hdr_f16_to_rgba8_parallel(pool, dst_rgba, src_r, src_g, src_b,
                                       (size_t)dst_w * (size_t)dst_h, exposure, tonemap, non_temporal);
        return;
    }
    if (!pool || pool->n_workers <= 1u || dst_h < 16u) {
        f16s_hdr_f16_to_rgba8_scale_rows(dst_rgba, src_r, src_g, src_b,
                                         src_w, src_h, dst_w, dst_h, 0u, dst_h,
                                         exposure, tonemap, non_temporal);
        return;
    }
    const uint32_t nw = pool->n_workers;
    const uint32_t rows_per = (dst_h + nw - 1u) / nw;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t y0 = i * rows_per;
        if (y0 >= dst_h) break;
        uint32_t y1 = y0 + rows_per;
        if (y1 > dst_h) y1 = dst_h;
        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = F16S_TASK_HDR_RGBA8_SCALE;
        w->non_temporal = non_temporal;
        w->tonemap = tonemap;
        w->scale = exposure;
        w->dst = dst_rgba;
        w->src = src_r;
        w->src2 = src_g;
        w->src3 = src_b;
        w->src_w = src_w;
        w->src_h = src_h;
        w->dst_w = dst_w;
        w->dst_h = dst_h;
        w->dst_y0 = y0;
        w->dst_y1 = y1;
        w->want_sum = 0;
        uint64_t next_ep = w->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(w, next_ep);
        launched++;
    }
    for (uint32_t i = 0; i < launched; i++) {
        f16s_wait_worker_done(&pool->workers[i], targets[i]);
    }
    __atomic_add_fetch(&pool->stat_unpack_elems, (uint64_t)src_w * (uint64_t)src_h * 3ULL, __ATOMIC_RELAXED);
}

void f16s_hdr_f16_post_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                float exposure, float bloom_strength, float sharpen_strength,
                                int tonemap, int non_temporal)
{
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;

    const uint32_t bw = (src_w >= 8u) ? (src_w >> 2) : 1u;
    const uint32_t bh = (src_h >= 8u) ? (src_h >> 2) : 1u;
    const size_t bpx = (size_t)bw * (size_t)bh;
    const int want_bloom = (bloom_strength > 0.0005f && bw >= 4u && bh >= 4u);

    /* Ensure quarter-res FP32 bloom scratch (6 planes: R,G,B + tmp R,G,B) */
    float *blm_r = NULL, *blm_g = NULL, *blm_b = NULL;
    if (pool && want_bloom) {
        const size_t need = bpx * 6u;
        if (pool->bloom_cap_floats < need) {
            free(pool->bloom_buf);
            pool->bloom_buf = NULL;
            pool->bloom_cap_floats = 0;
            if (posix_memalign((void **)&pool->bloom_buf, 64, need * sizeof(float)) == 0) {
                pool->bloom_cap_floats = need;
            }
        }
        if (pool->bloom_buf) {
            blm_r = pool->bloom_buf;
            blm_g = blm_r + bpx;
            blm_b = blm_g + bpx;
            float *tmp_r = blm_b + bpx;
            float *tmp_g = tmp_r + bpx;
            float *tmp_b = tmp_g + bpx;

            /* 1. Quarter-res bright-pass extract + average scene luminance for auto-exposure */
            float lum_sum = 0.0f;
            const __m256 vthr = _mm256_set1_ps(0.95f);
            const __m256 vz0  = _mm256_setzero_ps();
            const __m256 vlr  = _mm256_set1_ps(0.2126f);
            const __m256 vlg  = _mm256_set1_ps(0.7152f);
            const __m256 vlb  = _mm256_set1_ps(0.0722f);
            for (uint32_t by = 0; by < bh; by++) {
                const size_t srow = (size_t)(by << 2) * (size_t)src_w;
                const size_t brow = (size_t)by * (size_t)bw;
                for (uint32_t bx = 0; bx < bw; bx++) {
                    const size_t si = srow + (size_t)(bx << 2);
                    __m256 rv = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_r + si)));
                    __m256 gv = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_g + si)));
                    __m256 bv = _mm256_cvtph_ps(_mm_lddqu_si128((const __m128i *)(src_b + si)));
                    /* Use first 4 lanes = 4 pixels in this 4x1 strip */
                    __m128 r4 = _mm256_castps256_ps128(rv);
                    __m128 g4 = _mm256_castps256_ps128(gv);
                    __m128 b4 = _mm256_castps256_ps128(bv);
                    r4 = _mm_hadd_ps(r4, r4); r4 = _mm_hadd_ps(r4, r4);
                    g4 = _mm_hadd_ps(g4, g4); g4 = _mm_hadd_ps(g4, g4);
                    b4 = _mm_hadd_ps(b4, b4); b4 = _mm_hadd_ps(b4, b4);
                    float cr = _mm_cvtss_f32(r4) * 0.25f;
                    float cg = _mm_cvtss_f32(g4) * 0.25f;
                    float cb = _mm_cvtss_f32(b4) * 0.25f;
                    float lum = cr * 0.2126f + cg * 0.7152f + cb * 0.0722f;
                    lum_sum += (lum > 4.0f ? 4.0f : (lum < 0.0f ? 0.0f : lum));
                    float ex = lum - 0.95f;
                    if (ex > 0.0f) {
                        float s = ex / (lum + 1e-4f);
                        tmp_r[brow + bx] = cr * s;
                        tmp_g[brow + bx] = cg * s;
                        tmp_b[brow + bx] = cb * s;
                    } else {
                        tmp_r[brow + bx] = 0.0f;
                        tmp_g[brow + bx] = 0.0f;
                        tmp_b[brow + bx] = 0.0f;
                    }
                }
            }
            (void)vthr; (void)vz0; (void)vlr; (void)vlg; (void)vlb;

            if (exposure <= 0.0f) {
                float avg_l = lum_sum / (float)(bpx > 0u ? bpx : 1u);
                if (tonemap == 2) {
                    /* Exact Lux AutoExposure calibration (composite5.glsl): color /= 2.2*clamp(sqrt(avg), 0.2, 10) + 0.125 */
                    float sq = (avg_l > 0.0001f) ? __builtin_sqrtf(avg_l) : 0.01f;
                    if (sq < 0.20f) sq = 0.20f;
                    if (sq > 10.0f) sq = 10.0f;
                    float target_e = 1.0f / (2.2f * sq + 0.125f);
                    if (pool->auto_exp <= 0.01f) pool->auto_exp = target_e;
                    else pool->auto_exp = pool->auto_exp * 0.90f + target_e * 0.10f;
                    exposure = pool->auto_exp;
                } else {
                    if (avg_l < 0.06f) avg_l = 0.06f;
                    float target_e = 0.42f / avg_l;
                    if (target_e < 0.65f) target_e = 0.65f;
                    if (target_e > 1.85f) target_e = 1.85f;
                    if (pool->auto_exp <= 0.01f) pool->auto_exp = target_e;
                    else pool->auto_exp = pool->auto_exp * 0.90f + target_e * 0.10f;
                    exposure = pool->auto_exp;
                }
            }

            /* 2. Separable 5-tap Gaussian blur [1, 4, 6, 4, 1]/16: H-pass (tmp -> blm), then V-pass (blm -> tmp -> blm) */
            const float w0 = 6.0f / 16.0f, w1 = 4.0f / 16.0f, w2 = 1.0f / 16.0f;
            for (uint32_t by = 0; by < bh; by++) {
                const size_t row = (size_t)by * (size_t)bw;
                for (uint32_t bx = 0; bx < bw; bx++) {
                    const uint32_t xm2 = (bx >= 2u) ? bx - 2u : 0u;
                    const uint32_t xm1 = (bx >= 1u) ? bx - 1u : 0u;
                    const uint32_t xp1 = (bx + 1u < bw) ? bx + 1u : bw - 1u;
                    const uint32_t xp2 = (bx + 2u < bw) ? bx + 2u : bw - 1u;
                    blm_r[row + bx] = tmp_r[row + bx] * w0 + (tmp_r[row + xm1] + tmp_r[row + xp1]) * w1 + (tmp_r[row + xm2] + tmp_r[row + xp2]) * w2;
                    blm_g[row + bx] = tmp_g[row + bx] * w0 + (tmp_g[row + xm1] + tmp_g[row + xp1]) * w1 + (tmp_g[row + xm2] + tmp_g[row + xp2]) * w2;
                    blm_b[row + bx] = tmp_b[row + bx] * w0 + (tmp_b[row + xm1] + tmp_b[row + xp1]) * w1 + (tmp_b[row + xm2] + tmp_b[row + xp2]) * w2;
                }
            }
            for (uint32_t by = 0; by < bh; by++) {
                const size_t ym2 = (size_t)(by >= 2u ? by - 2u : 0u) * (size_t)bw;
                const size_t ym1 = (size_t)(by >= 1u ? by - 1u : 0u) * (size_t)bw;
                const size_t y0r = (size_t)by * (size_t)bw;
                const size_t yp1 = (size_t)(by + 1u < bh ? by + 1u : bh - 1u) * (size_t)bw;
                const size_t yp2 = (size_t)(by + 2u < bh ? by + 2u : bh - 1u) * (size_t)bw;
                for (uint32_t bx = 0; bx < bw; bx++) {
                    tmp_r[y0r + bx] = blm_r[y0r + bx] * w0 + (blm_r[ym1 + bx] + blm_r[yp1 + bx]) * w1 + (blm_r[ym2 + bx] + blm_r[yp2 + bx]) * w2;
                    tmp_g[y0r + bx] = blm_g[y0r + bx] * w0 + (blm_g[ym1 + bx] + blm_g[yp1 + bx]) * w1 + (blm_g[ym2 + bx] + blm_g[yp2 + bx]) * w2;
                    tmp_b[y0r + bx] = blm_b[y0r + bx] * w0 + (blm_b[ym1 + bx] + blm_b[yp1 + bx]) * w1 + (blm_b[ym2 + bx] + blm_b[yp2 + bx]) * w2;
                }
            }
            blm_r = tmp_r; blm_g = tmp_g; blm_b = tmp_b;
        }
    }
    if (exposure <= 0.0f) exposure = 1.15f;

    if (!pool || pool->n_workers <= 1u || dst_h < 16u) {
        f16s_hdr_f16_post_rows(dst_rgba, src_r, src_g, src_b, blm_r, blm_g, blm_b, bw, bh,
                               src_w, src_h, dst_w, dst_h, 0u, dst_h,
                               exposure, bloom_strength, sharpen_strength, tonemap, non_temporal);
        return;
    }

    const uint32_t nw = pool->n_workers;
    const uint32_t rows_per = (dst_h + nw - 1u) / nw;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t y0 = i * rows_per;
        if (y0 >= dst_h) break;
        uint32_t y1 = y0 + rows_per;
        if (y1 > dst_h) y1 = dst_h;
        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = F16S_TASK_HDR_POST;
        w->non_temporal = non_temporal;
        w->tonemap = tonemap;
        w->scale = exposure;
        w->bloom_str = bloom_strength;
        w->sharp_str = sharpen_strength;
        w->dst = dst_rgba;
        w->src = src_r;
        w->src2 = src_g;
        w->src3 = src_b;
        w->bloom_r = blm_r;
        w->bloom_g = blm_g;
        w->bloom_b = blm_b;
        w->bloom_w = bw;
        w->bloom_h = bh;
        w->src_w = src_w;
        w->src_h = src_h;
        w->dst_w = dst_w;
        w->dst_h = dst_h;
        w->dst_y0 = y0;
        w->dst_y1 = y1;
        w->want_sum = 0;
        uint64_t next_ep = w->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(w, next_ep);
        launched++;
    }
    for (uint32_t i = 0; i < launched; i++) {
        f16s_wait_worker_done(&pool->workers[i], targets[i]);
    }
    __atomic_add_fetch(&pool->stat_unpack_elems, (uint64_t)src_w * (uint64_t)src_h * 3ULL, __ATOMIC_RELAXED);
}

void f16s_rgba_to_luma_parallel(struct f16s_pool *pool, uint8_t *dst_luma,
                                const uint32_t *src_rgba,
                                uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h,
                                int non_temporal)
{
    if (!dst_luma || !src_rgba || src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;
    if (!pool || pool->n_workers <= 1u || dst_h < 16u) {
        f16s_rgba_to_luma_rows(dst_luma, src_rgba, src_w, src_h, dst_w, dst_h, 0u, dst_h, non_temporal);
        return;
    }
    const uint32_t nw = pool->n_workers;
    const uint32_t rows_per = (dst_h + nw - 1u) / nw;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t y0 = i * rows_per;
        if (y0 >= dst_h) break;
        uint32_t y1 = y0 + rows_per;
        if (y1 > dst_h) y1 = dst_h;
        struct f16s_worker_slot *w = &pool->workers[i];
        w->op = F16S_TASK_RGBA_LUMA;
        w->non_temporal = non_temporal;
        w->dst = dst_luma;
        w->src = src_rgba;
        w->src_w = src_w;
        w->src_h = src_h;
        w->dst_w = dst_w;
        w->dst_h = dst_h;
        w->dst_y0 = y0;
        w->dst_y1 = y1;
        w->want_sum = 0;
        uint64_t next_ep = w->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(w, next_ep);
        launched++;
    }
    for (uint32_t i = 0; i < launched; i++) {
        f16s_wait_worker_done(&pool->workers[i], targets[i]);
    }
}

void f16s_fg_warp_rgba8_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                 const uint32_t *frame_a, const uint32_t *frame_b,
                                 const int16_t *vecs_xy,
                                 uint32_t w, uint32_t h,
                                 uint32_t lw, uint32_t lh,
                                 uint32_t flags, int non_temporal)
{
    if (!dst_rgba || !frame_a || !frame_b || !vecs_xy || w == 0u || h == 0u || lw == 0u || lh == 0u) return;
    const uint32_t bh = (lh + 7u) / 8u;
    if (bh == 0u) return;
    if (!pool || pool->n_workers <= 1u || bh < 8u) {
        f16s_fg_warp_rgba8_tiles(dst_rgba, frame_a, frame_b, vecs_xy, w, h, lw, lh, 0u, bh, flags, non_temporal);
        return;
    }
    const uint32_t nw = pool->n_workers;
    const uint32_t rows_per = (bh + nw - 1u) / nw;
    uint32_t launched = 0;
    uint64_t targets[F16S_MAX_WORKERS];
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t ty0 = i * rows_per;
        if (ty0 >= bh) break;
        uint32_t ty1 = ty0 + rows_per;
        if (ty1 > bh) ty1 = bh;
        struct f16s_worker_slot *wk = &pool->workers[i];
        wk->op = F16S_TASK_FG_WARP;
        wk->non_temporal = non_temporal;
        wk->tonemap = (int)flags;
        wk->dst = dst_rgba;
        wk->src = frame_a;
        wk->src2 = frame_b;
        wk->src3 = vecs_xy;
        wk->src_w = w;
        wk->src_h = h;
        wk->dst_w = lw;
        wk->dst_h = lh;
        wk->dst_y0 = ty0;
        wk->dst_y1 = ty1;
        wk->want_sum = 0;
        uint64_t next_ep = wk->epoch + 1u;
        targets[i] = next_ep;
        f16s_wake_worker(wk, next_ep);
        launched++;
    }
    for (uint32_t i = 0; i < launched; i++) {
        f16s_wait_worker_done(&pool->workers[i], targets[i]);
    }
}

/* ================================================================ LOCK-FREE 4-IMAGE OUT-OF-ORDER RING */

uint64_t f16s_image_base(uint32_t slot)
{
    return F16S_RING_BASE + (uint64_t)(slot & 3u) * F16S_RING_STRIDE;
}

int f16s_image_acquire(struct f16s_pool *pool, uint64_t tag)
{
    if (!pool) return -1;
    for (uint32_t s = 0; s < F16S_RING_SLOTS; s++) {
        uint32_t expect = F16S_IMG_FREE;
        if (__atomic_compare_exchange_n(&pool->images[s].state, &expect, F16S_IMG_PACKING,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            pool->images[s].tag = tag;
            return (int)s;
        }
    }
    return -1;
}

uint64_t f16s_image_submit_raw(struct f16s_pool *pool, struct pvc *card, uint32_t slot,
                               struct vpu_request req)
{
    if (!pool || !card || slot >= F16S_RING_SLOTS) return 0;
    struct f16s_image_slot *img = &pool->images[slot];
    img->submit_order = __atomic_add_fetch(&pool->submit_counter, 1u, __ATOMIC_RELAXED);
    uint64_t seq = pvc_ring_submit(card, slot, req);
    img->seq = seq;
    __atomic_store_n(&img->state, F16S_IMG_INFLIGHT, __ATOMIC_RELEASE);
    __atomic_add_fetch(&pool->stat_images_submitted, 1u, __ATOMIC_RELAXED);
    return seq;
}

int f16s_image_poll_any(struct f16s_pool *pool, struct pvc *card,
                        struct vpu_reply *out_rep, uint64_t *out_tag)
{
    if (!pool || !card) return -1;
    for (uint32_t s = 0; s < F16S_RING_SLOTS; s++) {
        struct f16s_image_slot *img = &pool->images[s];
        if (__atomic_load_n(&img->state, __ATOMIC_ACQUIRE) != F16S_IMG_INFLIGHT) continue;
        struct vpu_reply rep;
        if (pvc_ring_poll(card, s, img->seq, &rep) == 1) {
            uint32_t expect = F16S_IMG_INFLIGHT;
            if (__atomic_compare_exchange_n(&img->state, &expect, F16S_IMG_UNPACKING,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                if (out_rep) *out_rep = rep;
                if (out_tag) *out_tag = img->tag;
                uint64_t prev = __atomic_exchange_n(&pool->last_completed_order, img->submit_order, __ATOMIC_RELAXED);
                if (prev > 0 && img->submit_order < prev) {
                    __atomic_add_fetch(&pool->stat_ooo_completions, 1u, __ATOMIC_RELAXED);
                }
                __atomic_add_fetch(&pool->stat_images_completed, 1u, __ATOMIC_RELAXED);
                return (int)s;
            }
        }
    }
    return -1;
}

int f16s_image_wait_slot(struct f16s_pool *pool, struct pvc *card, uint32_t slot,
                         struct vpu_reply *out_rep, double timeout_s)
{
    if (!pool || !card || slot >= F16S_RING_SLOTS) return -1;
    struct f16s_image_slot *img = &pool->images[slot];
    if (__atomic_load_n(&img->state, __ATOMIC_ACQUIRE) != F16S_IMG_INFLIGHT) return -1;
    int rc = pvc_ring_wait(card, slot, img->seq, out_rep, timeout_s, NULL);
    if (rc == 0) {
        __atomic_store_n(&img->state, F16S_IMG_UNPACKING, __ATOMIC_RELEASE);
        __atomic_add_fetch(&pool->stat_images_completed, 1u, __ATOMIC_RELAXED);
    }
    return rc;
}

void f16s_image_release(struct f16s_pool *pool, uint32_t slot)
{
    if (!pool || slot >= F16S_RING_SLOTS) return;
    __atomic_store_n(&pool->images[slot].state, F16S_IMG_FREE, __ATOMIC_RELEASE);
}
