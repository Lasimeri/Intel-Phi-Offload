/* vops.c: thirty operations on the card's 512-bit vector unit, each a loop over whole registers.
 * Two bodies from one source. With VOPS_BUILTINS every operation names its instruction through the
 * compiler's Knights Corner builtins (the oracle: what the hardware does). Without it every
 * operation is written with the language's own vector operators and generic elementwise builtins,
 * and what reaches the vector unit is the compiler's choice (Intel-Phi-LLVM, X86InstrKNCGeneric.td).
 * The two builds must give the same bits; vops_card judges both against the host. No scalar float
 * appears in this file. Compiled for the card only. */
#include "vops.h"

typedef float v16f __attribute__((vector_size(64), aligned(64)));
typedef int v16i __attribute__((vector_size(64), aligned(64)));
typedef unsigned v16u __attribute__((vector_size(64), aligned(64)));
typedef double v8d __attribute__((vector_size(64), aligned(64)));
typedef long long v8q __attribute__((vector_size(64), aligned(64)));

#ifdef VOPS_BUILTINS
#define UF ((v16f)__builtin_ia32_undef512())
#define UI ((v16i)__builtin_ia32_undef512())
#define UD ((v8d)__builtin_ia32_undef512())
#define UQ ((v8q)__builtin_ia32_undef512())
#define I2(op, a, b) __builtin_ia32_knc_##op##_zzz(UI, 0xFFFF, a, b, 0)
#define F2(op, a, b) __builtin_ia32_knc_##op##_zzz(UF, 0xFFFF, a, b, 0)
#define D2(op, a, b) __builtin_ia32_knc_##op##_zzz(UD, 0xFF, a, b, 0)
#define Q2(op, a, b) __builtin_ia32_knc_##op##_zzz(UQ, 0xFF, a, b, 0)
static const int SIGN = (int)0x80000000u, NOSIGN = 0x7fffffff;
static inline v16i ibc(const int *p) { return __builtin_ia32_knc_vpbroadcastd_zm(UI, 0xFFFF, p, 0); }
#define E_i_add I2(vpaddd, x, y)
#define E_i_sub I2(vpsubd, x, y)
#define E_i_mul I2(vpmulld, x, y)
#define E_i_and I2(vpandd, x, y)
#define E_i_or I2(vpord, x, y)
#define E_i_xor I2(vpxord, x, y)
#define E_i_shl I2(vpsllvd, x, y)
#define E_i_srl I2(vpsrlvd, x, y)
#define E_i_sra I2(vpsravd, x, y)
#define E_i_smin I2(vpminsd, x, y)
#define E_i_smax I2(vpmaxsd, x, y)
#define E_i_umin I2(vpminud, x, y)
#define E_i_umax I2(vpmaxud, x, y)
#define E_f_add F2(vaddps, x, y)
#define E_f_sub F2(vsubps, x, y)
#define E_f_mul F2(vmulps, x, y)
#define E_f_fma __builtin_ia32_knc_vfmadd213ps_zzz(x, 0xFFFF, y, z, 0)
#define E_f_min F2(vgminps, x, y)
#define E_f_max F2(vgmaxps, x, y)
#define E_f_neg (v16f) I2(vpxord, (v16i)x, ibc(&SIGN))
#define E_f_abs (v16f) I2(vpandd, (v16i)x, ibc(&NOSIGN))
#define E_i2f __builtin_ia32_knc_vcvtfxpntdq2ps_zzi(UF, 0xFFFF, x, 0, 0)
#define E_f2i __builtin_ia32_knc_vcvtfxpntps2dq_zzi(UI, 0xFFFF, x, 3, 0)
#define E_d_add D2(vaddpd, x, y)
#define E_d_sub D2(vsubpd, x, y)
#define E_d_mul D2(vmulpd, x, y)
#define E_d_fma __builtin_ia32_knc_vfmadd213pd_zzz(x, 0xFF, y, z, 0)
#define E_q_and Q2(vpandq, x, y)
#define E_q_or Q2(vporq, x, y)
#define E_q_xor Q2(vpxorq, x, y)
#else
#define E_i_add x + y
#define E_i_sub x - y
#define E_i_mul x * y
#define E_i_and x & y
#define E_i_or x | y
#define E_i_xor x ^ y
#define E_i_shl x << y
#define E_i_srl (v16i)((v16u)x >> (v16u)y)
#define E_i_sra x >> y
#define E_i_smin __builtin_elementwise_min(x, y)
#define E_i_smax __builtin_elementwise_max(x, y)
#define E_i_umin (v16i) __builtin_elementwise_min((v16u)x, (v16u)y)
#define E_i_umax (v16i) __builtin_elementwise_max((v16u)x, (v16u)y)
#define E_f_add x + y
#define E_f_sub x - y
#define E_f_mul x * y
#define E_f_fma __builtin_elementwise_fma(x, y, z)
#define E_f_min __builtin_elementwise_minnum(x, y)
#define E_f_max __builtin_elementwise_maxnum(x, y)
#define E_f_neg -x
#define E_f_abs __builtin_elementwise_abs(x)
#define E_i2f __builtin_convertvector(x, v16f)
#define E_f2i __builtin_convertvector(x, v16i)
#define E_d_add x + y
#define E_d_sub x - y
#define E_d_mul x * y
#define E_d_fma __builtin_elementwise_fma(x, y, z)
#define E_q_and x & y
#define E_q_or x | y
#define E_q_xor x ^ y
#endif

/* One loop per operation: TI the input register type, TO the output's, L lanes a register. */
#define LOOP(name, TI, TO, L) \
    void vop_##name(const void *pa, const void *pb, const void *pc, void *po, long n) \
    { \
        const TI *a = pa, *b = pb ? pb : pa, *c = pc ? pc : pa; \
        TO *o = po; \
        for (long i = 0; i < n / L; i++) { \
            const TI x = a[i], y = b[i], z = c[i]; \
            (void)y; (void)z; \
            o[i] = E_##name; \
        } \
    }

LOOP(i_add, v16i, v16i, 16) LOOP(i_sub, v16i, v16i, 16) LOOP(i_mul, v16i, v16i, 16)
LOOP(i_and, v16i, v16i, 16) LOOP(i_or, v16i, v16i, 16) LOOP(i_xor, v16i, v16i, 16)
LOOP(i_shl, v16i, v16i, 16) LOOP(i_srl, v16i, v16i, 16) LOOP(i_sra, v16i, v16i, 16)
LOOP(i_smin, v16i, v16i, 16) LOOP(i_smax, v16i, v16i, 16) LOOP(i_umin, v16i, v16i, 16) LOOP(i_umax, v16i, v16i, 16)
LOOP(f_add, v16f, v16f, 16) LOOP(f_sub, v16f, v16f, 16) LOOP(f_mul, v16f, v16f, 16) LOOP(f_fma, v16f, v16f, 16)
LOOP(f_min, v16f, v16f, 16) LOOP(f_max, v16f, v16f, 16) LOOP(f_neg, v16f, v16f, 16) LOOP(f_abs, v16f, v16f, 16)
LOOP(i2f, v16i, v16f, 16) LOOP(f2i, v16f, v16i, 16)
LOOP(d_add, v8d, v8d, 8) LOOP(d_sub, v8d, v8d, 8) LOOP(d_mul, v8d, v8d, 8) LOOP(d_fma, v8d, v8d, 8)
LOOP(q_and, v8q, v8q, 8) LOOP(q_or, v8q, v8q, 8) LOOP(q_xor, v8q, v8q, 8)
