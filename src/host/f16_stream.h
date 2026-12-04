/* f16_stream.h: 8-Physical-Core-Pinned Lock-Free Multi-Image Host Streaming Engine
 * (AVX2 + FMA3 + VEX-encoded SSE3 + F16C) <-> Xeon Phi 7120A KNC Hardware CV_F16 ({float16}).
 *
 * Architecture:
 *   - Dynamically pins 1 worker thread per distinct physical CPU core via sysfs
 *     (/sys/devices/system/cpu/cpuN/topology/thread_siblings_list). On AMD Ryzen 7 5800X
 *     this pins strictly to cpu0..cpu7 (all 8 physical cores), leaving cpu8..cpu15
 *     (all 8 SMT sibling threads) completely uncontended for OS, JVM, and GPU.
 *   - Pure VEX-encoded host vector ISA: F16C (vcvtps2ph / vcvtph2ps), AVX2 (vmovntdq
 *     non-temporal streaming stores into PCIe DMA window), FMA3 (vfmadd231ps affine
 *     transform fused with F16 conversion), and VEX-encoded SSE3 (vlddqu, vhaddps,
 *     vmovsldup, vmovshdup) with zero legacy SSE/AVX state transition penalties.
 *   - Lock-free 4-image out-of-order async ring (F16S_RING_SLOTS = 4) mapped 1:1 to
 *     the card's 4 disjoint DMA ring regions (VPU_OFF_RING_REQ[0..3]). Zero global
 *     mutex, zero lock-step ordering, zero async collisions: pack / PCIe+KNC / unpack
 *     overlap continuously across disjoint 64B-aligned image buffers. */
#ifndef F16_STREAM_H
#define F16_STREAM_H

#include <stddef.h>
#include <stdint.h>
#include "pvc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define F16S_MAX_WORKERS   8u
#define F16S_RING_SLOTS    4u
#define F16S_RING_BASE     (128ULL << 20)
#define F16S_RING_STRIDE   (60ULL << 20)

enum f16s_img_state {
    F16S_IMG_FREE      = 0u,
    F16S_IMG_PACKING   = 1u,
    F16S_IMG_INFLIGHT  = 2u,
    F16S_IMG_UNPACKING = 3u,
    F16S_IMG_READY     = 4u
};

struct f16s_pool_stats {
    uint32_t n_workers;
    uint32_t phys_cpus[F16S_MAX_WORKERS];
    uint32_t free_smt_cpus[F16S_MAX_WORKERS];
    uint32_t n_free_smt;
    uint32_t pad0;
    uint64_t f32_to_f16_elems;
    uint64_t f16_to_f32_elems;
    uint64_t pcie_bytes_saved;
    uint64_t images_submitted;
    uint64_t images_completed;
    uint64_t ooo_completions;
};

struct f16s_pool;

/* Lifecycle: probes physical core topology, pins up to max_workers (<=8, 0 = all physical cores). */
struct f16s_pool *f16s_pool_create(uint32_t max_workers);
void f16s_pool_destroy(struct f16s_pool *pool);
void f16s_pool_get_stats(const struct f16s_pool *pool, struct f16s_pool_stats *out);

/* Single-thread pure VEX AVX2 + FMA3 + VEX-SSE3 + F16C building blocks.
 * If out_sum != NULL, computes inline VEX-SSE3 vhaddps checksum of converted floats. */
void f16s_pack_f32_to_f16_avx2(uint16_t *dst_f16, const float *src_f32, size_t n,
                               float scale, float bias, int non_temporal, float *out_sum);
void f16s_unpack_f16_to_f32_avx2(float *dst_f32, const uint16_t *src_f16, size_t n,
                                 float scale, float bias, int non_temporal, float *out_sum);

/* VEX-SSE3 (vmovsldup/vmovshdup) + AVX2 + FMA3 + F16C AoS4 (x,y,z,w) -> 4x SoA F16 pack.
 * Ideal for streaming GPU/entity vertex/transform streams straight to KNC CV_F16 SoA. */
void f16s_pack_aos4_to_soa4_f16_avx2(uint16_t *dst_x, uint16_t *dst_y,
                                     uint16_t *dst_z, uint16_t *dst_w,
                                     const float *src_xyzw, size_t n_vecs,
                                     float scale, float bias, int non_temporal);
void f16s_unpack_soa4_f16_to_aos4_avx2(float *dst_xyzw,
                                       const uint16_t *src_x, const uint16_t *src_y,
                                       const uint16_t *src_z, const uint16_t *src_w,
                                       size_t n_vecs, float scale, float bias, int non_temporal);

/* 8-physical-core lock-free striped parallel F16C pack / unpack (zero mutex on hot path). */
void f16s_pack_parallel(struct f16s_pool *pool, uint16_t *dst_f16, const float *src_f32,
                        size_t n, float scale, float bias, int non_temporal, float *out_sum);
void f16s_unpack_parallel(struct f16s_pool *pool, float *dst_f32, const uint16_t *src_f16,
                          size_t n, float scale, float bias, int non_temporal, float *out_sum);

/* Pure VEX AVX2 + FMA3 + VEX-SSE3 + F16C planar linear HDR FP16 (R,G,B) -> packed ABGR/RGBA8888
 * with exposure + ACES filmic tonemap + non-temporal store straight into NativeImage / PBO! */
void f16s_hdr_f16_to_rgba8_avx2(uint32_t *dst_rgba, const uint16_t *src_r, const uint16_t *src_g,
                                const uint16_t *src_b, size_t n_pixels, float exposure, int tonemap, int non_temporal);
void f16s_hdr_f16_to_rgba8_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                    const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                    size_t n_pixels, float exposure, int tonemap, int non_temporal);
void f16s_hdr_f16_to_rgba8_scale_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                          const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                          uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                          float exposure, int tonemap, int non_temporal);
/* Stage 6 Complete 8-Physical-Core Pure-VEX Post-Processor (AVX2+FMA3+VEX-SSE3+F16C, legacy_sse=0):
 * Quarter-res HDR Bloom (threshold + 2-pass separable 5-tap Gaussian) + Temporal Auto-Exposure
 * (when exposure <= 0) + 5-tap clamped Contrast Adaptive Sharpening (CAS) + ACES Filmic Tonemap
 * + sRGB gamma (_mm256_sqrt_ps) + 2x AVX2 upscale directly into NativeImage.getPointer()! */
void f16s_hdr_f16_post_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                const uint16_t *src_r, const uint16_t *src_g, const uint16_t *src_b,
                                uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                float exposure, float bloom_strength, float sharpen_strength,
                                int tonemap, int non_temporal);

/* Adaptive 2x MVEX Optical-Flow Frame Generation host kernels (8-physical-core pure-VEX AVX2+FMA3):
 *   1. f16s_rgba_to_luma_parallel: RGBA8888 -> BT.601 8-bit luma (1:1 or 2x2 box downsample) into DMA hostmem.
 *   2. f16s_fg_warp_rgba8_parallel: bidirectional triangle-weighted mid-frame synthesis from Card 0 mid vectors. */
#define F16S_FG_WARP_DISOCC   (1u << 0) /* Branchless AVX2 disocclusion guard (suppresses edge ghosting) */
#define F16S_FG_WARP_HUD_ZERO (1u << 1) /* Zero-vector tiles copy frame_b verbatim (crisp HUD/text) */

void f16s_rgba_to_luma_parallel(struct f16s_pool *pool, uint8_t *dst_luma,
                                const uint32_t *src_rgba,
                                uint32_t src_w, uint32_t src_h,
                                uint32_t dst_w, uint32_t dst_h,
                                int non_temporal);

void f16s_fg_warp_rgba8_parallel(struct f16s_pool *pool, uint32_t *dst_rgba,
                                 const uint32_t *frame_a, const uint32_t *frame_b,
                                 const int16_t *vecs_xy,
                                 uint32_t w, uint32_t h,
                                 uint32_t lw, uint32_t lh,
                                 uint32_t flags, int non_temporal);

/* Lock-free 4-slot multi-image ring coordinator over a live struct pvc (/dev/shm/phi-hostmem).
 * Allows completely out-of-order acquire -> parallel pack -> async KNC submit -> OOO poll ->
 * parallel unpack -> release with zero lock-step ordering and zero async collisions. */
int  f16s_image_acquire(struct f16s_pool *pool, uint64_t tag);
uint64_t f16s_image_base(uint32_t slot);
uint64_t f16s_image_submit_raw(struct f16s_pool *pool, struct pvc *card, uint32_t slot,
                               struct vpu_request req);
/* Non-blocking OOO poll of ANY completed in-flight image slot; returns slot 0..3 or -1 if none ready. */
int  f16s_image_poll_any(struct f16s_pool *pool, struct pvc *card,
                         struct vpu_reply *out_rep, uint64_t *out_tag);
/* Wait for a specific slot or release after host F16C unpack finishes. */
int  f16s_image_wait_slot(struct f16s_pool *pool, struct pvc *card, uint32_t slot,
                          struct vpu_reply *out_rep, double timeout_s);
void f16s_image_release(struct f16s_pool *pool, uint32_t slot);

#ifdef __cplusplus
}
#endif
#endif /* F16_STREAM_H */
