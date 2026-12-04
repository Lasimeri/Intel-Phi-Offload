/* sim_f16stream.c: KNC Hardware CV_F16 ({float16} upcast -> ZMM FP32 -> {float16} downcast)
 * Thin-Buffer Bidirectional PCIe Streaming Kernel (GP_OP_F16_STREAM = 8).
 *
 * Unrolled 2x (32 FP16 lanes = 64 bytes = 1 full KNC cache line per iteration):
 *   - Hardware CV_F16 load:  ld_f16(ptr)          -> vmovaps zmm, [mem]{float16}
 *   - Hardware FP32 compute: fmadd_hw_f / rsqrt23_f / vmin_f / vmax_f in 512-bit ZMM
 *   - Hardware CV_F16 store: st_f16_nrngo(ptr, v) -> vmovnrngoaps [mem]{float16}, zmm
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_f16stream.h"

static inline int aligned64(uint64_t v) { return (v & 63u) == 0u; }

int sim_f16s_check(const struct sim_f16s_req *req, uint64_t req_bytes, uint64_t out_bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_F16S_MAGIC || req->version != SIM_F16S_VER) return -1;
    if (req->n_elems == 0u || req->n_elems > (1u << 24)) return -1;
    if (req->npad32 != KV32_PAD_F16(req->n_elems)) return -1;
    const uint64_t arr_b = (uint64_t)req->npad32 * 2u; /* 2 bytes per FP16, multiple of 64 */
    if (!aligned64(req->off_in_a) || (uint64_t)req->off_in_a + arr_b > req_bytes) return -1;
    if (req->op == SIM_F16S_AXPY_CLAMP || req->op == SIM_F16S_INV_LEN2D) {
        if (!aligned64(req->off_in_b) || (uint64_t)req->off_in_b + arr_b > req_bytes) return -1;
    } else if (req->op != SIM_F16S_AFFINE_CLAMP) {
        return -1;
    }
    if (out_bytes < 64u + arr_b) return -1;
    return 0;
}

int sim_f16s_run(const struct sim_f16s_req *req, const uint8_t *in_payload,
                 struct sim_f16s_out_hdr *oh, uint16_t *out_f16)
{
    const uint32_t np = req->npad32;
    const uint16_t *pa = (const uint16_t *)(in_payload + req->off_in_a);
    const uint16_t *pb = (const uint16_t *)(in_payload + req->off_in_b);

    /* Broadcast IEEE-754 float32 parameters straight from integer bit words (0 x87!). */
    const v16f va   = (v16f)bc_i((const int32_t *)&req->alpha_bits);
    const v16f vb   = (v16f)bc_i((const int32_t *)&req->beta_bits);
    const v16f vg   = (v16f)bc_i((const int32_t *)&req->gamma_bits);
    const v16f vmin = (v16f)bc_i((const int32_t *)&req->min_bits);
    const v16f vmax = (v16f)bc_i((const int32_t *)&req->max_bits);

    if (req->op == SIM_F16S_AFFINE_CLAMP) {
        for (uint32_t i = 0; i < np; i += 32u) {
            __builtin_prefetch(pa + i + 64u, 0, 3);
            v16f x0 = ld_f16(pa + i +  0u);
            v16f x1 = ld_f16(pa + i + 16u);
            v16f y0 = maxnum_f(vmin, minnum_f(vmax, fmadd_hw_f(x0, va, vb)));
            v16f y1 = maxnum_f(vmin, minnum_f(vmax, fmadd_hw_f(x1, va, vb)));
            st_f16_nrngo(out_f16 + i +  0u, y0);
            st_f16_nrngo(out_f16 + i + 16u, y1);
        }
    } else if (req->op == SIM_F16S_AXPY_CLAMP) {
        for (uint32_t i = 0; i < np; i += 32u) {
            __builtin_prefetch(pa + i + 64u, 0, 3);
            __builtin_prefetch(pb + i + 64u, 0, 3);
            v16f a0 = ld_f16(pa + i +  0u);
            v16f a1 = ld_f16(pa + i + 16u);
            v16f b0 = ld_f16(pb + i +  0u);
            v16f b1 = ld_f16(pb + i + 16u);
            v16f y0 = fmadd_hw_f(a0, va, fmadd_hw_f(b0, vb, vg));
            v16f y1 = fmadd_hw_f(a1, va, fmadd_hw_f(b1, vb, vg));
            y0 = maxnum_f(vmin, minnum_f(vmax, y0));
            y1 = maxnum_f(vmin, minnum_f(vmax, y1));
            st_f16_nrngo(out_f16 + i +  0u, y0);
            st_f16_nrngo(out_f16 + i + 16u, y1);
        }
    } else {
        /* SIM_F16S_INV_LEN2D: alpha * rsqrt23(a^2 + b^2 + gamma) */
        for (uint32_t i = 0; i < np; i += 32u) {
            __builtin_prefetch(pa + i + 64u, 0, 3);
            __builtin_prefetch(pb + i + 64u, 0, 3);
            v16f a0 = ld_f16(pa + i +  0u);
            v16f a1 = ld_f16(pa + i + 16u);
            v16f b0 = ld_f16(pb + i +  0u);
            v16f b1 = ld_f16(pb + i + 16u);
            v16f s0 = fmadd_hw_f(a0, a0, fmadd_hw_f(b0, b0, vg));
            v16f s1 = fmadd_hw_f(a1, a1, fmadd_hw_f(b1, b1, vg));
            v16f y0 = va * rsqrt23_f(s0);
            v16f y1 = va * rsqrt23_f(s1);
            st_f16_nrngo(out_f16 + i +  0u, y0);
            st_f16_nrngo(out_f16 + i + 16u, y1);
        }
    }
    kv32_fence();

    uint32_t *ohw = (uint32_t *)oh;
    for (uint32_t k = 0; k < 16u; k++) ohw[k] = 0u;
    oh->n_elems = req->n_elems;
    oh->npad32 = np;
    oh->op = req->op;
    oh->pcie_bytes_saved = np * 2u; /* 2 bytes saved per element per direction vs FP32 */
    return 0;
}
