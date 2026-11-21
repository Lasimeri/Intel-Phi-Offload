/* vops.h: the table shared by the three parts of the card gate for 512-bit vector operations:
 *   vops.c       the operations on the card's vector unit, two bodies from one source: explicit
 *                builtins (VOPS_BUILTINS) or the language's own vector operators (what the compiler
 *                selects for generic code);
 *   vops_make.c  (host) random inputs and this host's IEEE and integer answers;
 *   vops_card.c  (card) runs every operation and judges it against the host's answers.
 * File layout: 16-byte head { magic, n }, the 11 input arrays in the order of VOPS_INPUTS, then one
 * answer array per operation in the order of VOPS. n is a multiple of 16. */
#ifndef VOPS_H
#define VOPS_H
#include <stdint.h>

#define VOPS_MAGIC 0x0031532d53504f56ull /* "VOPS-S1" */

/* inputs: index, element bytes. 0 ia, 1 ib, 2 is (shift counts 0..31), 3 fx, 4 fy, 5 fz, 6 dp, 7 dq, 8 dr, 9 qu, 10 qv */
enum { VOPS_NIN = 11 };
static const int VOPS_IN_BYTES[VOPS_NIN] = { 4, 4, 4, 4, 4, 4, 8, 8, 8, 8, 8 };

/* kinds: how an answer is judged */
enum {
    K_EXACT4, /* 4-byte result, every bit must match (integers, sign operations, int to float) */
    K_EXACT8, /* 8-byte result, every bit must match */
    K_F32,    /* float32 arithmetic: NaN classes apart, denormal-involved cases apart */
    K_F64,    /* float64 arithmetic, the same classes */
    K_MM,     /* float32 minimum or maximum: plain cases exact; one NaN and two zeros of unlike sign reported apart */
    K_F2I     /* float32 to int32 by truncation: in-range cases exact; the others reported, not judged */
};

/* X(name, kind, first input, second input or -1, third input or -1) */
#define VOPS(X) \
    X(i_add, K_EXACT4, 0, 1, -1) X(i_sub, K_EXACT4, 0, 1, -1) X(i_mul, K_EXACT4, 0, 1, -1) \
    X(i_and, K_EXACT4, 0, 1, -1) X(i_or, K_EXACT4, 0, 1, -1) X(i_xor, K_EXACT4, 0, 1, -1) \
    X(i_shl, K_EXACT4, 0, 2, -1) X(i_srl, K_EXACT4, 0, 2, -1) X(i_sra, K_EXACT4, 0, 2, -1) \
    X(i_smin, K_EXACT4, 0, 1, -1) X(i_smax, K_EXACT4, 0, 1, -1) X(i_umin, K_EXACT4, 0, 1, -1) X(i_umax, K_EXACT4, 0, 1, -1) \
    X(f_add, K_F32, 3, 4, -1) X(f_sub, K_F32, 3, 4, -1) X(f_mul, K_F32, 3, 4, -1) X(f_fma, K_F32, 3, 4, 5) \
    X(f_min, K_MM, 3, 4, -1) X(f_max, K_MM, 3, 4, -1) X(f_neg, K_EXACT4, 3, -1, -1) X(f_abs, K_EXACT4, 3, -1, -1) \
    X(i2f, K_EXACT4, 0, -1, -1) X(f2i, K_F2I, 3, -1, -1) \
    X(d_add, K_F64, 6, 7, -1) X(d_sub, K_F64, 6, 7, -1) X(d_mul, K_F64, 6, 7, -1) X(d_fma, K_F64, 6, 7, 8) \
    X(q_and, K_EXACT8, 9, 10, -1) X(q_or, K_EXACT8, 9, 10, -1) X(q_xor, K_EXACT8, 9, 10, -1)

static inline int vops_out_bytes(int kind) { return kind == K_EXACT8 || kind == K_F64 ? 8 : 4; }

typedef void vop_fn(const void *a, const void *b, const void *c, void *out, long n);
#define X(name, kind, a, b, c) vop_fn vop_##name;
VOPS(X)
#undef X
#endif
