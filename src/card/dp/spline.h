/* spline.h: the cubic spline of Minecraft 26.3 (op.SplineFunction$Sampler over CubicSpline$Multipoint
 * and CubicSpline$Constant) as a flat table, and its kernel. The arithmetic is decoded in
 * docs/fronts/spline.md; the table is written by dp/spline/SplineFlattener.java and read by
 * dp_spline_eval in spline.c (one source for the host, clang, and the card).
 *
 * THE PROGRAM. A spline tree is evaluated bottom up, no recursion: a list of ops in evaluation
 * order, each writing one 16-lane register of a slot file (DP_SPLINE_MAXSLOTS registers on the
 * stack). A multipoint node whose values are all constants (the common leaf) reads them straight
 * from a float table; a node with a nested spline reads its children's registers from consecutive
 * slots (child k in slot base + k). The node's result goes to slot base, which the children no
 * longer need. The root's result is in slot root_val (root_kind 1) or is the constant root_val
 * (root_kind 0, a spline that is one Constant: no ops).
 *
 * THE BLOCK (the params of dp_spline_eval; little-endian, no pointers, every offset in bytes from
 * the start of the block; the block starts on a 64-byte boundary and its length is a multiple of 64):
 *   struct dp_spline_head                                  at byte 0, 64 bytes
 *   struct dp_spline_op [nops]                             at ops_off (a multiple of 64), 64 bytes each
 *   float tables (locations, derivatives, constants)       in [tab_off, tab_off + tab_len)
 *
 * TABLE RULES, proved by dp_spline_eval_check from the bits alone (no float arithmetic): every
 * location is finite and the locations of a node are strictly ascending (what CubicSpline$Builder
 * enforces), and every location is zero or has a magnitude in [2^-37, 2^60]. The rule keeps every
 * gap between neighbouring locations in [2^-60, 2^61], the range in which the kernel's division
 * (the Hermite parameter t = (x - x0) / (x1 - x0), no divide instruction on the card) is exactly
 * the correctly rounded quotient Java computes. Values and derivatives are any float32 at all. A
 * spline the rule refuses is not offloaded: the flattener throws, the check returns -1. */
#ifndef DP_SPLINE_H
#define DP_SPLINE_H
#include <stdint.h>
#include "mcdensity.h"

#define DP_SPLINE_MAGIC 0x314C5053u /* "SPL1" */
#define DP_SPLINE_VERSION 1u
#define DP_SPLINE_MAXSLOTS 128u     /* 16 lanes * 4 bytes * 128 = 8 KiB of stack for the slot file */
#define DP_SPLINE_MAXCOORD 256u
#define DP_SPLINE_MAXN 4096u        /* points of one node */
#define DP_SPLINE_MAXOPS 65536u

enum { DP_SPLINE_SETCONST = 0, DP_SPLINE_MP_CONST = 1, DP_SPLINE_MP_MIXED = 2 };

struct dp_spline_head {
    uint32_t magic;     /* DP_SPLINE_MAGIC */
    uint32_t version;   /* DP_SPLINE_VERSION */
    uint32_t len;       /* length of the whole block, equal to the len the check is given */
    uint32_t ncoord;    /* input registers: in[0 .. ncoord) of the kernel, one per distinct coordinate */
    uint32_t nops;
    uint32_t nslots;    /* slots the program touches, at most DP_SPLINE_MAXSLOTS */
    uint32_t root_kind; /* 0: root_val is the float bits of a constant, 1: root_val is the result slot */
    uint32_t root_val;
    uint32_t ops_off;
    uint32_t tab_off;
    uint32_t tab_len;
    uint32_t pad[5];
};
_Static_assert(sizeof(struct dp_spline_head) == 64, "the head is one line");

struct dp_spline_op {
    int32_t kind;       /* DP_SPLINE_SETCONST, DP_SPLINE_MP_CONST, DP_SPLINE_MP_MIXED */
    int32_t out;        /* result slot */
    int32_t coord;      /* multipoint: index of the input register holding its coordinate */
    int32_t n;          /* multipoint: points, 1 .. DP_SPLINE_MAXN */
    int32_t iters;      /* multipoint: binary search rounds, exactly floor(log2(n)) + 1 */
    uint32_t loc_off;   /* multipoint: byte offset of n float32 locations */
    uint32_t der_off;   /* multipoint: byte offset of n float32 derivatives */
    uint32_t val_off;   /* MP_CONST: byte offset of n float32 values; MP_MIXED: first child slot */
    uint32_t constbits; /* SETCONST: the float32 bits of the constant */
    uint32_t pad[7];
};
_Static_assert(sizeof(struct dp_spline_op) == 64, "an op is one line");

/* The kernel. in[c] is the register of coordinate c (c < ncoord), out the result; out may be one of
 * the inputs. Registers are as mcdensity.h says (npad lanes, 64-byte aligned). Reads and writes
 * npad lanes; a lane holds one point and no lane depends on another. */
void dp_spline_eval(const struct dp_vol *v, const void *params, const float *const *in, float *out);
/* 0 when every offset, index and table rule above holds for the block of len bytes, else -1. */
int dp_spline_eval_check(const void *params, uint64_t len);

#endif
