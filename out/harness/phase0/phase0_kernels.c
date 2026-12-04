/* phase0_kernels.c: pure 16-lane FP32/INT32 MVEX compute + 64B-padded FP16 memory kernels
 * for Phase 0 verification and hardware roofline benchmarking.
 * Compiled identically for host (clang) and card (phiclang -DKNCV_CARD).
 * Audited by mvex_audit: MUST have 0 x87, 0 FP64 (*pd), 0 host SIMD. */
#include "kncv32.h"

void p0_f16_roundtrip(const f16_t *in, f16_t *out, f16_t *out_nrngo, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16) {
        v16f v = ld_f16(in + i);
        st_f16(out + i, v);
        st_f16_nrngo(out_nrngo + i, v);
    }
    kv32_fence();
}

void p0_f16_fmadd(const f16_t *a, const f16_t *b, const float *c, float *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16) {
        v16f va = ld_f16(a + i);
        v16f vc = *(const v16f *)(c + i);
        *(v16f *)(out + i) = fmadd_f16m(va, b + i, vc);
    }
}

uint32_t p0_packstore_f16(const float *in, uint32_t mask_bits, f16_t *dst)
{
    static const int32_t BITS[16] KV32_AL64 = {
        1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768
    };
    static const int32_t ZERO = 0;
    int32_t m = (int32_t)mask_bits;
    v16i vm = bc_i(&m);
    v16i vb = *(const v16i *)BITS;
    kmask k = k_not(k_eq_i(vm & vb, bc_i(&ZERO)));
    v16f v = *(const v16f *)in;
    f16_t *end = packstore_f16(dst, k, v);
    return (uint32_t)(end - dst);
}

uint32_t p0_packstore_i32(const int32_t *in, uint32_t mask_bits, int32_t *dst)
{
    static const int32_t BITS[16] KV32_AL64 = {
        1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768
    };
    static const int32_t ZERO = 0;
    int32_t m = (int32_t)mask_bits;
    v16i vm = bc_i(&m);
    v16i vb = *(const v16i *)BITS;
    kmask k = k_not(k_eq_i(vm & vb, bc_i(&ZERO)));
    v16i v = *(const v16i *)in;
    int32_t *end = packstore_i32(dst, k, v);
    return (uint32_t)(end - dst);
}

void p0_gather_scatter_test(const f16_t *f16_tab, const uint8_t *u8_tab, const int32_t *idx,
                            float *f_out, int32_t *u_out, f16_t *f16_dst, int32_t *i32_dst, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16) {
        v16i vi = *(const v16i *)(idx + i);
        v16f vf = gather_f16(f16_tab, vi);
        v16i vu = gather_u8(u8_tab, vi);
        *(v16f *)(f_out + i) = vf;
        *(v16i *)(u_out + i) = vu;
        scatter_f16(f16_dst, vi, vf);
        scatter_i32(i32_dst, vi, vu);
    }
}

void p0_transcendentals(const float *in, float *o_fl, float *o_ce, float *o_tr,
                        float *o_exp2, float *o_log2, float *o_rcp, float *o_rsqrt, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16) {
        v16f x = *(const v16f *)(in + i);
        *(v16f *)(o_fl + i)    = floor_f(x);
        *(v16f *)(o_ce + i)    = ceil_f(x);
        *(v16f *)(o_tr + i)    = trunc_f(x);
        *(v16f *)(o_exp2 + i)  = exp2_f(x);
        *(v16f *)(o_log2 + i)  = log2_f(x);
        *(v16f *)(o_rcp + i)   = rcp23_f(x);
        *(v16f *)(o_rsqrt + i) = rsqrt23_f(x);
    }
}

void p0_xoro16_batch(const int32_t *xs, const int32_t *ys, const int32_t *zs,
                     uint64_t seed_lo, uint64_t seed_hi,
                     uint32_t *out_lo, uint32_t *out_hi, float *out_f, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 16) {
        v16i x = *(const v16i *)(xs + i);
        v16i y = *(const v16i *)(ys + i);
        v16i z = *(const v16i *)(zs + i);
        xoro16_t st = xoro16_at(x, y, z, seed_lo, seed_hi);
        v16u64 r0 = xoro16_next(&st);
        v16f rf   = xoro16_next_float(&st);
        *(v16u *)(out_lo + i) = r0.lo;
        *(v16u *)(out_hi + i) = r0.hi;
        *(v16f *)(out_f + i)  = rf;
    }
}

/* Peak FP32 FMA roofline kernel (8 independent accumulators to hide 4-cycle VPU latency!)
 * Computes 8 * 16 * 2 = 256 FLOPs per inner iteration inside zmm registers,
 * seeded from padded FP16 memory and written back as padded FP16. */
void p0_fma_roofline(const f16_t *seed_f16, f16_t *out_f16, uint32_t iters)
{
    static const float K_M = 0.99999994f;
    static const float K_A = 0.0001220703125f;
    v16f m = bc_f(&K_M);
    v16f a = bc_f(&K_A);
    v16f r0 = ld_f16(seed_f16 + 0);
    v16f r1 = ld_f16(seed_f16 + 16);
    v16f r2 = ld_f16(seed_f16 + 32);
    v16f r3 = ld_f16(seed_f16 + 48);
    v16f r4 = ld_f16(seed_f16 + 64);
    v16f r5 = ld_f16(seed_f16 + 80);
    v16f r6 = ld_f16(seed_f16 + 96);
    v16f r7 = ld_f16(seed_f16 + 112);

    for (uint32_t it = 0; it < iters; it++) {
        r0 = fmadd213_hw_f(r0, m, a);
        r1 = fmadd213_hw_f(r1, m, a);
        r2 = fmadd213_hw_f(r2, m, a);
        r3 = fmadd213_hw_f(r3, m, a);
        r4 = fmadd213_hw_f(r4, m, a);
        r5 = fmadd213_hw_f(r5, m, a);
        r6 = fmadd213_hw_f(r6, m, a);
        r7 = fmadd213_hw_f(r7, m, a);
    }
    st_f16(out_f16 + 0,   r0);
    st_f16(out_f16 + 16,  r1);
    st_f16(out_f16 + 32,  r2);
    st_f16(out_f16 + 48,  r3);
    st_f16(out_f16 + 64,  r4);
    st_f16(out_f16 + 80,  r5);
    st_f16(out_f16 + 96,  r6);
    st_f16(out_f16 + 112, r7);
}

/* Streaming Padded-FP16 Memory Bandwidth Kernel:
 * Reads 2 padded FP16 arrays via CV_F16, computes FP32 FMA, writes padded FP16 via VMOVNRNGOAPS. */
void p0_fp16_stream_triad(const f16_t *a, const f16_t *b, f16_t *out, uint32_t n)
{
    static const float K_S = 1.125f;
    v16f s = bc_f(&K_S);
    for (uint32_t i = 0; i < n; i += 32) {
        v16f x0 = ld_f16(a + i);
        v16f x1 = ld_f16(a + i + 16);
        v16f y0 = fmadd_f16m(s, b + i, x0);
        v16f y1 = fmadd_f16m(s, b + i + 16, x1);
        st_f16_nrngo(out + i, y0);
        st_f16_nrngo(out + i + 16, y1);
    }
    kv32_fence();
}
