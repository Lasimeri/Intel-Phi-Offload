/* sim_f16stream.h: KNC Hardware CV_F16 ({float16} upcast -> ZMM FP32 -> {float16} downcast)
 * Thin-Buffer Bidirectional PCIe Streaming Kernel (GP_OP_F16_STREAM = 8 in K_MC_GAMEPLAY = 52).
 *
 * Streams 64-byte-padded FP16 arrays (KV32_PAD_F16(n) = (n+31)&~31, 2x lighter over PCIe Gen2)
 * packed by the host 8-physical-core AVX2+FMA3+VEX-SSE3+F16C engine directly into KNC 512-bit
 * ZMM FP32 registers via hardware CV_F16 (vmovaps {float16}), executes pure FP32 MVEX compute,
 * and downcasts directly back to FP16 via hardware vmovnrngoaps {float16} non-temporal stores.
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_F16STREAM_H
#define SIM_F16STREAM_H

#include <stdint.h>
#include "dp/kncv32.h"

#define SIM_F16S_MAGIC 0x31533631u /* "16S1" */
#define SIM_F16S_VER   1u

enum sim_f16s_op {
    SIM_F16S_AFFINE_CLAMP = 1u, /* out[i] = f16(clamp(alpha * f32(a[i]) + beta, min_v, max_v)) */
    SIM_F16S_AXPY_CLAMP   = 2u, /* out[i] = f16(clamp(alpha * f32(a[i]) + beta * f32(b[i]) + gamma, min_v, max_v)) */
    SIM_F16S_INV_LEN2D    = 3u  /* out[i] = f16(alpha * rsqrt23(a[i]^2 + b[i]^2 + gamma)) */
};

struct sim_f16s_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t op;          /* enum sim_f16s_op */
    uint32_t n_elems;     /* logical element count */
    uint32_t npad32;      /* KV32_PAD_F16(n_elems), multiple of 32 (64 bytes F16) */
    uint32_t off_in_a;    /* uint16_t[npad32] relative to payload base (req + 64) */
    uint32_t off_in_b;    /* uint16_t[npad32] (for AXPY / INV_LEN2D; else 0) */
    uint32_t alpha_bits;  /* float32 IEEE-754 bits (zero scalar x87 in header!) */
    uint32_t beta_bits;
    uint32_t gamma_bits;
    uint32_t min_bits;
    uint32_t max_bits;
    uint32_t flags;
    uint32_t pad[2];
};
_Static_assert(sizeof(struct sim_f16s_req) == 64, "sim_f16s_req is 1 cache line");

struct sim_f16s_out_hdr { /* 64 bytes, followed immediately at +64 by uint16_t out[npad32] */
    uint32_t n_elems;
    uint32_t npad32;
    uint32_t op;
    uint32_t pcie_bytes_saved; /* 2 * npad32 bytes saved per direction */
    uint32_t pad[12];
};
_Static_assert(sizeof(struct sim_f16s_out_hdr) == 64, "sim_f16s_out_hdr is 1 cache line");

int sim_f16s_check(const struct sim_f16s_req *req, uint64_t req_bytes, uint64_t out_bytes);
int sim_f16s_run(const struct sim_f16s_req *req, const uint8_t *in_payload,
                 struct sim_f16s_out_hdr *oh, uint16_t *out_f16);
#endif
