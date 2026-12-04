/* arith.h: the elementwise operations of the density program, one kernel each (type dp_kernel of
 * mcdensity.h), bit-exact against the game's sampleVolume of the sampler class named beside it.
 * The decode behind every body is docs/fronts/arith.md. Source: arith.c with arith_knc.h, one source
 * for the host (clang) and the card (-DKNCV_CARD).
 *
 * INPUTS. in[0..nin) in the order the table gives; every register is 64-byte aligned and npad long
 * (mcdensity.h). out may be the same array as any input: a kernel reads the sixteen lanes it writes
 * before it writes them and touches no other lane.
 *
 * VOLUME FORMS ONLY. In six classes the game's sampleValue differs from its sampleVolume: Mul and Div
 * (a zero left operand short-cuts to 0 in the value form), Min, Max, ConstMin, ConstMax (the volume
 * form is the compare `r < l ? r : l`, not Math.min). The kernels here are the volume forms, which is
 * what a chunk fill runs (docs/fronts/arith.md, section 3).
 *
 * NOT HERE, STAYS ON THE HOST: UnaryFunction$LogSampler (Math.log) and PowFunction$Sampler,
 * ConstBaseSampler, ConstExponentSampler (Math.pow): JVM routines whose double results are not
 * derivable from the bytecode (docs/fronts/arith.md, section 5).
 *
 * Params: plain little-endian structs, no pointers. Every operation has one (the first word of an
 * operation with no constants is reserved, zero), and a check of type dp_check. */
#ifndef ARITH_H
#define ARITH_H
#include <stdint.h>
#include "mcdensity.h"

/* operations with no constants: params is one reserved word */
#define DP_ARITH_NOCONST(op) struct dp_arith_##op { uint32_t reserved; }
DP_ARITH_NOCONST(add);        /* BinaryFunction$AddSampler           nin 2: left, right      out = left + right */
DP_ARITH_NOCONST(sub);        /* BinaryFunction$SubSampler           nin 2: left, right      out = left + (-right) */
DP_ARITH_NOCONST(mul);        /* BinaryFunction$MulSampler           nin 2: left, right      out = left * right */
DP_ARITH_NOCONST(div);        /* BinaryFunction$DivSampler           nin 2: left, right      out = left / right */
DP_ARITH_NOCONST(min);        /* BinaryFunction$MinSampler           nin 2: left, right      out = right < left ? right : left */
DP_ARITH_NOCONST(max);        /* BinaryFunction$MaxSampler           nin 2: left, right      out = right > left ? right : left */
DP_ARITH_NOCONST(abs);        /* UnaryFunction$AbsSampler            nin 1 */
DP_ARITH_NOCONST(square);     /* UnaryFunction$SquareSampler         nin 1 */
DP_ARITH_NOCONST(cube);       /* UnaryFunction$CubeSampler           nin 1 */
DP_ARITH_NOCONST(negate);     /* UnaryFunction$NegateSampler         nin 1 */
DP_ARITH_NOCONST(reciprocal); /* UnaryFunction$ReciprocalSampler     nin 1 */
DP_ARITH_NOCONST(sign);       /* UnaryFunction$SignSampler           nin 1 */
DP_ARITH_NOCONST(sqrt);       /* UnaryFunction$SqrtSampler           nin 1 */
DP_ARITH_NOCONST(squeeze);    /* UnaryFunction$SqueezeSampler        nin 1 */
DP_ARITH_NOCONST(log);        /* UnaryFunction$LogSampler            nin 1: ln(x) via KNC vlog2ps */
DP_ARITH_NOCONST(pow);        /* PowFunction$Sampler                 nin 2: a^b via KNC vlog2ps + vexp223ps */
DP_ARITH_NOCONST(lerp);       /* LerpFunction$Sampler                nin 3: alpha, first, second */
struct dp_arith_pow_const_base { double base; }; /* PowFunction$ConstBaseSampler     nin 1: exponent */
struct dp_arith_pow_const_exp  { double exp; };  /* PowFunction$ConstExponentSampler nin 1: base */

struct dp_arith_const_add { float c; };  /* ConstAddSampler (left, c)      nin 1: left   out = left + c */
struct dp_arith_const_sub { float c; };  /* ConstSubSampler (c, right)     nin 1: right  out = c - right */
struct dp_arith_const_mul { float c; };  /* ConstMulSampler (left, c)      nin 1: left   out = left * c */
struct dp_arith_const_div { float c; };  /* ConstDivSampler (c, right)     nin 1: right  out = c / right */
struct dp_arith_const_min { float c; };  /* ConstMinSampler (left, c)      nin 1: left   out = c < left ? c : left */
struct dp_arith_const_max { float c; };  /* ConstMaxSampler (left, c)      nin 1: left   out = c > left ? c : left */
struct dp_arith_leakyrelu { float factor; };            /* LeakyReLUSampler       nin 1: out = v > 0 ? v : v * factor */
struct dp_arith_clamp { float lo, hi; };                /* ClampFunction$Sampler  nin 1: out = v < lo ? lo : Math.min(v, hi) */
struct dp_arith_lerp_cfirst { float first; };           /* LerpFunction$ConstFirstSampler   nin 2: alpha, second */
struct dp_arith_lerp_csecond { float second; };         /* LerpFunction$ConstSecondSampler  nin 2: alpha, first */
struct dp_arith_rangechoice { float lo, hi; };          /* RangeChoiceFunction$Sampler      nin 3: input, whenInRange, whenOutOfRange; in range: lo <= v < hi */
struct dp_arith_rangechoice_const { float lo, hi, in_range, out_of_range; }; /* RangeChoiceFunction$ConstSampler  nin 1: input */
struct dp_arith_singlethreshold { float threshold; };   /* IntervalSelectFunction$SingleThresholdSampler  nin 3: input, ifBelow, ifAbove */
struct dp_arith_constant { float value; };              /* ConstantFunction$Sampler   nin 0 */

/* RoundFunction$Type ordinals */
enum { DP_ARITH_FLOOR = 0, DP_ARITH_ROUND = 1, DP_ARITH_CEIL = 2, DP_ARITH_TRUNCATE = 3 };
struct dp_arith_round { int32_t type; };    /* RoundFunction$Sampler           nin 2: input, multiple */
struct dp_arith_intmult { int32_t type; };  /* RoundFunction$IntegerMultipleSampler  nin 1: input */

/* IntervalSelectFunction$Sampler: nin 1 + nsamp: input, sampler 0 .. nsamp - 1. nthr thresholds as
 * float32 at byte offset thr_off from the start of params; nthr <= nsamp - 1 (the game indexes
 * samplers by the first threshold above the input, else the last sampler). */
struct dp_arith_intervalselect { uint32_t nthr, nsamp, thr_off, reserved; };

#define DP_ARITH_DECL(op) \
    void dp_arith_##op(const struct dp_vol *v, const void *params, const float *const *in, float *out); \
    int dp_arith_##op##_check(const void *params, uint64_t len)
DP_ARITH_DECL(add); DP_ARITH_DECL(sub); DP_ARITH_DECL(mul); DP_ARITH_DECL(div); DP_ARITH_DECL(min);
DP_ARITH_DECL(max); DP_ARITH_DECL(abs); DP_ARITH_DECL(square); DP_ARITH_DECL(cube); DP_ARITH_DECL(negate);
DP_ARITH_DECL(reciprocal); DP_ARITH_DECL(sign); DP_ARITH_DECL(sqrt); DP_ARITH_DECL(squeeze); DP_ARITH_DECL(log);
DP_ARITH_DECL(pow); DP_ARITH_DECL(pow_const_base); DP_ARITH_DECL(pow_const_exp); DP_ARITH_DECL(lerp);
DP_ARITH_DECL(const_add); DP_ARITH_DECL(const_sub); DP_ARITH_DECL(const_mul); DP_ARITH_DECL(const_div);
DP_ARITH_DECL(const_min); DP_ARITH_DECL(const_max); DP_ARITH_DECL(leakyrelu); DP_ARITH_DECL(clamp);
DP_ARITH_DECL(lerp_cfirst); DP_ARITH_DECL(lerp_csecond); DP_ARITH_DECL(rangechoice);
DP_ARITH_DECL(rangechoice_const); DP_ARITH_DECL(singlethreshold); DP_ARITH_DECL(constant);
DP_ARITH_DECL(round); DP_ARITH_DECL(intmult); DP_ARITH_DECL(intervalselect);

#endif
