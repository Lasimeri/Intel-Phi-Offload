/* link.c: the kernel table, the check table and dp_density (link.h). Integer code only. Every params offset the
 * flattener relies on is asserted below against the kernel's own header, so a change of a kernel's struct breaks the
 * build here instead of the results. */
#include <stddef.h>
#include "link.h"
#include "kncv.h"
#include "arith.h"
#include "interp.h"
#include "noise.h"
#include "spline.h"

typedef uint32_t __attribute__((may_alias)) u32a;

/* ---------------------------------------------------------------------- layouts: flatten.h against the kernels */
_Static_assert(offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_const_add, c) && offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_constant, value) &&
    offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_leakyrelu, factor) && offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_singlethreshold, threshold) &&
    offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_lerp_cfirst, first) && offsetof(struct dp_p_f1, c) == offsetof(struct dp_arith_lerp_csecond, second), "f1");
_Static_assert(offsetof(struct dp_p_f2, a) == offsetof(struct dp_arith_clamp, lo) && offsetof(struct dp_p_f2, b) == offsetof(struct dp_arith_clamp, hi), "clamp");
_Static_assert(offsetof(struct dp_p_range, min_incl) == offsetof(struct dp_arith_rangechoice_const, lo) && offsetof(struct dp_p_range, max_excl) == offsetof(struct dp_arith_rangechoice_const, hi) &&
    offsetof(struct dp_p_range, when_in) == offsetof(struct dp_arith_rangechoice_const, in_range) && offsetof(struct dp_p_range, when_out) == offsetof(struct dp_arith_rangechoice_const, out_of_range) &&
    offsetof(struct dp_p_range, min_incl) == offsetof(struct dp_arith_rangechoice, lo) && offsetof(struct dp_p_range, max_excl) == offsetof(struct dp_arith_rangechoice, hi), "range choice");
_Static_assert(offsetof(struct dp_p_i1, a) == offsetof(struct dp_arith_round, type) && offsetof(struct dp_p_i1, a) == offsetof(struct dp_arith_intmult, type), "round type");
_Static_assert(offsetof(struct dp_p_interval, nthr) == offsetof(struct dp_arith_intervalselect, nthr) && offsetof(struct dp_p_interval, nsamp) == offsetof(struct dp_arith_intervalselect, nsamp) &&
    offsetof(struct dp_p_interval, thr_off) == offsetof(struct dp_arith_intervalselect, thr_off) && sizeof(struct dp_p_interval) == sizeof(struct dp_arith_intervalselect), "interval select");
_Static_assert(offsetof(struct dp_p_slice, mode) == offsetof(struct dp_interp_slice, mode) && offsetof(struct dp_p_slice, x) == offsetof(struct dp_interp_slice, pad) &&
    sizeof(struct dp_p_slice) == sizeof(struct dp_interp_slice), "slice");
_Static_assert(offsetof(struct dp_p_grad, mode) == offsetof(struct dp_interp_gradient, mode) && offsetof(struct dp_p_grad, axis) == offsetof(struct dp_interp_gradient, axis) &&
    offsetof(struct dp_p_grad, from) == offsetof(struct dp_interp_gradient, from) && offsetof(struct dp_p_grad, a) == offsetof(struct dp_interp_gradient, a) &&
    offsetof(struct dp_p_grad, b) == offsetof(struct dp_interp_gradient, b) && offsetof(struct dp_p_grad, from_value) == offsetof(struct dp_interp_gradient, from_value) &&
    offsetof(struct dp_p_grad, factor) == offsetof(struct dp_interp_gradient, factor) && sizeof(struct dp_p_grad) == sizeof(struct dp_interp_gradient), "gradient");
_Static_assert(DP_GRAD_CLAMPED == 0 && DP_GRAD_REPEAT == 1 && DP_GRAD_MIRRORED == 2 && DP_OP_GRADIENT_REPEAT == DP_OP_GRADIENT_CLAMPED + 1 && DP_OP_GRADIENT_MIRRORED == DP_OP_GRADIENT_CLAMPED + 2, "gradient modes");
_Static_assert(DP_SLICE_X == 0 && DP_SLICE_Y == 1 && DP_SLICE_Z == 2 && DP_SLICE_XZ == 3 && DP_OP_SLICE_Y == DP_OP_SLICE_X + 1 && DP_OP_SLICE_Z == DP_OP_SLICE_X + 2 &&
    DP_OP_SLICE_XZ == DP_OP_SLICE_X + 3, "slice modes");
_Static_assert(sizeof(struct dp_p_dist) == sizeof(struct dp_interp_distance) && offsetof(struct dp_p_dist, x) == offsetof(struct dp_interp_distance, x) &&
    offsetof(struct dp_p_dist, metric) == offsetof(struct dp_interp_distance, metric), "distance");
_Static_assert(offsetof(struct dp_p_interp, cell_xz) == offsetof(struct dp_interp_cell, cell_xz) && offsetof(struct dp_p_interp, cell_y) == offsetof(struct dp_interp_cell, cell_y) &&
    offsetof(struct dp_p_interp, inv_xz) == offsetof(struct dp_interp_cell, inv_xz) && offsetof(struct dp_p_interp, inv_y) == offsetof(struct dp_interp_cell, inv_y) &&
    offsetof(struct dp_interp_cell, corner) == sizeof(struct dp_p_interp), "interpolated");
_Static_assert(offsetof(struct dp_p_noise, magic) == offsetof(struct dp_noise_params, magic) && DP_NOISE_MAGIC == 0x53504E44u, "noise head");
_Static_assert(offsetof(struct dp_p_spline, magic) == offsetof(struct dp_spline_head, magic) && offsetof(struct dp_p_spline, len) == offsetof(struct dp_spline_head, len) &&
    offsetof(struct dp_p_spline, ncoord) == offsetof(struct dp_spline_head, ncoord) && DP_SPLINE_MAGIC == 0x314C5053u, "spline head");

/* ---------------------------------------------------------------------- the adapter */
/* InterpolatedFunction$Sampler: the program's params are {cell_xz, cell_y, inv_xz, inv_y}; the kernel's also hold the corner volume,
 * which is a function of the node's volume, so the adapter plans it here (the same function the kernel verifies it with). */
static void k_interpolated(const struct dp_vol *v, const void *params, const float *const *in, float *out)
{
    const u32a *q = (const u32a *)params;
    struct dp_interp_cell p;
    u32a *pw = (u32a *)&p;
    for (uint32_t i = 0; i < 4; i++) pw[i] = q[i];
    if (dp_interp_cell_plan(v, p.cell_xz, p.cell_y, &p.corner) < 0) { /* the check proved the cells and the volume: unreachable, defined output anyway */
        for (uint32_t i = 0; i < v->npad; i++) ((u32a *)out)[i] = 0x7FC00000u;
        return;
    }
    dp_interp_cell(v, &p, in, out);
}

static int k_interpolated_check(const void *params, uint64_t len)
{
    if (!params || len < sizeof(struct dp_p_interp)) return -1;
    const struct dp_p_interp *p = (const struct dp_p_interp *)params;
    return p->cell_xz >= 1 && p->cell_xz <= 4096 && p->cell_y >= 1 && p->cell_y <= 4096 ? 0 : -1;
}

/* ---------------------------------------------------------------------- the tables */
dp_kernel *const dp_link_kernels[DP_OP_COUNT] = {
    [DP_OP_CONSTANT] = dp_arith_constant,
    [DP_OP_NOISE] = dp_noise_sampler,
    [DP_OP_NOISE_SHIFTED_XZ] = dp_noise_shifted_xz,
    [DP_OP_NOISE_SHIFTED_XYZ] = dp_noise_shifted_xyz,
    [DP_OP_SHIFT_B] = dp_noise_shiftb,
    [DP_OP_DISTANCE_TO_POINT] = dp_interp_distance,
    [DP_OP_GRADIENT_CLAMPED] = dp_interp_gradient,
    [DP_OP_GRADIENT_REPEAT] = dp_interp_gradient,
    [DP_OP_GRADIENT_MIRRORED] = dp_interp_gradient,
    [DP_OP_ADD] = dp_arith_add,
    [DP_OP_SUB] = dp_arith_sub,
    [DP_OP_MUL] = dp_arith_mul,
    [DP_OP_DIV] = dp_arith_div,
    [DP_OP_MIN] = dp_arith_min,
    [DP_OP_MAX] = dp_arith_max,
    [DP_OP_CONST_ADD] = dp_arith_const_add,
    [DP_OP_CONST_SUB] = dp_arith_const_sub,
    [DP_OP_CONST_MUL] = dp_arith_const_mul,
    [DP_OP_CONST_DIV] = dp_arith_const_div,
    [DP_OP_CONST_MIN] = dp_arith_const_min,
    [DP_OP_CONST_MAX] = dp_arith_const_max,
    [DP_OP_ABS] = dp_arith_abs,
    [DP_OP_SQUARE] = dp_arith_square,
    [DP_OP_CUBE] = dp_arith_cube,
    [DP_OP_SQRT] = dp_arith_sqrt,
    [DP_OP_NEGATE] = dp_arith_negate,
    [DP_OP_RECIPROCAL] = dp_arith_reciprocal,
    [DP_OP_SQUEEZE] = dp_arith_squeeze,
    [DP_OP_LOG] = dp_arith_log,
    [DP_OP_SIGN] = dp_arith_sign,
    [DP_OP_LEAKY_RELU] = dp_arith_leakyrelu,
    [DP_OP_CLAMP] = dp_arith_clamp,
    [DP_OP_LERP] = dp_arith_lerp,
    [DP_OP_LERP_CONST_FIRST] = dp_arith_lerp_cfirst,
    [DP_OP_LERP_CONST_SECOND] = dp_arith_lerp_csecond,
    [DP_OP_POW] = dp_arith_pow,
    [DP_OP_POW_CONST_BASE] = dp_arith_pow_const_base,
    [DP_OP_POW_CONST_EXP] = dp_arith_pow_const_exp,
    [DP_OP_RANGE_CHOICE] = dp_arith_rangechoice,
    [DP_OP_RANGE_CHOICE_CONST] = dp_arith_rangechoice_const,
    [DP_OP_ROUND] = dp_arith_round,
    [DP_OP_ROUND_INT_MULTIPLE] = dp_arith_intmult,
    [DP_OP_INTERVAL_SELECT] = dp_arith_intervalselect,
    [DP_OP_INTERVAL_SINGLE] = dp_arith_singlethreshold,
    [DP_OP_SPLINE] = dp_spline_eval,
    [DP_OP_INTERPOLATED] = k_interpolated,
    [DP_OP_SLICE_X] = dp_interp_slice,
    [DP_OP_SLICE_Y] = dp_interp_slice,
    [DP_OP_SLICE_Z] = dp_interp_slice,
    [DP_OP_SLICE_XZ] = dp_interp_slice,
};

dp_check *const dp_link_checks[DP_OP_COUNT] = {
    [DP_OP_CONSTANT] = dp_arith_constant_check,
    [DP_OP_NOISE] = dp_noise_check,
    [DP_OP_NOISE_SHIFTED_XZ] = dp_noise_check,
    [DP_OP_NOISE_SHIFTED_XYZ] = dp_noise_check,
    [DP_OP_SHIFT_B] = dp_noise_check,
    [DP_OP_DISTANCE_TO_POINT] = dp_interp_distance_check,
    [DP_OP_GRADIENT_CLAMPED] = dp_interp_gradient_check,
    [DP_OP_GRADIENT_REPEAT] = dp_interp_gradient_check,
    [DP_OP_GRADIENT_MIRRORED] = dp_interp_gradient_check,
    [DP_OP_MIN] = dp_arith_min_check,
    [DP_OP_MAX] = dp_arith_max_check,
    [DP_OP_CONST_ADD] = dp_arith_const_add_check,
    [DP_OP_CONST_SUB] = dp_arith_const_sub_check,
    [DP_OP_CONST_MUL] = dp_arith_const_mul_check,
    [DP_OP_CONST_DIV] = dp_arith_const_div_check,
    [DP_OP_CONST_MIN] = dp_arith_const_min_check,
    [DP_OP_CONST_MAX] = dp_arith_const_max_check,
    [DP_OP_LEAKY_RELU] = dp_arith_leakyrelu_check,
    [DP_OP_CLAMP] = dp_arith_clamp_check,
    [DP_OP_LERP_CONST_FIRST] = dp_arith_lerp_cfirst_check,
    [DP_OP_LERP_CONST_SECOND] = dp_arith_lerp_csecond_check,
    [DP_OP_LOG] = dp_arith_log_check,
    [DP_OP_POW] = dp_arith_pow_check,
    [DP_OP_POW_CONST_BASE] = dp_arith_pow_const_base_check,
    [DP_OP_POW_CONST_EXP] = dp_arith_pow_const_exp_check,
    [DP_OP_RANGE_CHOICE] = dp_arith_rangechoice_check,
    [DP_OP_RANGE_CHOICE_CONST] = dp_arith_rangechoice_const_check,
    [DP_OP_ROUND] = dp_arith_round_check,
    [DP_OP_ROUND_INT_MULTIPLE] = dp_arith_intmult_check,
    [DP_OP_INTERVAL_SELECT] = dp_arith_intervalselect_check,
    [DP_OP_INTERVAL_SINGLE] = dp_arith_singlethreshold_check,
    [DP_OP_SPLINE] = dp_spline_eval_check,
    [DP_OP_INTERPOLATED] = k_interpolated_check,
    [DP_OP_SLICE_X] = dp_interp_slice_check,
    [DP_OP_SLICE_Y] = dp_interp_slice_check,
    [DP_OP_SLICE_Z] = dp_interp_slice_check,
    [DP_OP_SLICE_XZ] = dp_interp_slice_check,
};

/* ---------------------------------------------------------------------- the entries */
static void vol_copy(struct dp_vol *o, const struct dp_vol *p)
{
    const u32a *s = (const u32a *)p;
    u32a *d = (u32a *)o;
    for (uint32_t i = 0; i < sizeof(struct dp_vol) / 4; i++) d[i] = s[i];
}

int64_t dp_density_arena_bytes(const void *program, uint64_t program_len, const struct dp_vol *vol)
{
    if (!program || !vol) return DP_E_ARG;
    if (dp_program_check_kernels(program, program_len, dp_link_checks)) return DP_E_CHECK;
    struct dp_vol v;
    vol_copy(&v, vol);
    if (dp_vol_fill(&v)) return DP_E_VOL;
    float *root = 0;
    struct dp_run_stats st;
    const int rc = dp_run(program, program_len, &v, dp_link_kernels, 0, 0, 0, 0, 0, &root, &st);
    if (rc) return rc;
    return (int64_t)((st.arena_floats_hw * 4u + 63u) & ~(uint64_t)63u);
}

int dp_density_checked(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len, float *out)
{
    if (!program || !vol || !arena || !out || ((uintptr_t)arena & 63u)) return DP_E_ARG;
    struct dp_vol v;
    vol_copy(&v, vol);
    if (dp_vol_fill(&v)) return DP_E_VOL;
    const struct dp_head *h = (const struct dp_head *)program;
    float *root = 0;
    struct dp_run_stats st;
    const int rc = dp_run(program, program_len, &v, dp_link_kernels, (float *)arena, arena_len / 4u, (float *const *)host_regs, h->nhost, 0, &root, &st);
    if (rc) return rc;
    uint32_t i = 0;
    if ((((uintptr_t)root | (uintptr_t)out) & 63u) == 0) {
        for (; i + 16u <= v.n; i += 16u) *(v16f *)(out + i) = *(const v16f *)(root + i);
    }
    const u32a *s = (const u32a *)root;
    u32a *d = (u32a *)out;
    for (; i < v.n; i++) d[i] = s[i];
    return DP_OK;
}

int dp_density(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len, float *out)
{
    if (!program || !vol || !arena || !out || ((uintptr_t)arena & 63u)) return DP_E_ARG;
    if (dp_program_check_kernels(program, program_len, dp_link_checks)) return DP_E_CHECK;
    return dp_density_checked(program, program_len, vol, host_regs, arena, arena_len, out);
}

int dp_density_f16(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len, uint16_t *out_f16)
{
    if (!program || !vol || !arena || !out_f16 || (((uintptr_t)arena | (uintptr_t)out_f16) & 63u)) return DP_E_ARG;
    struct dp_vol v;
    vol_copy(&v, vol);
    if (dp_vol_fill(&v)) return DP_E_VOL;
    const struct dp_head *h = (const struct dp_head *)program;
    float *root = 0;
    struct dp_run_stats st;
    const int rc = dp_run(program, program_len, &v, dp_link_kernels, (float *)arena, arena_len / 4u, (float *const *)host_regs, h->nhost, 0, &root, &st);
    if (rc) return rc;
    const uint32_t npad32 = KV32_PAD_F16(v.n);
    for (uint32_t i = 0; i < npad32; i += 16u) {
        st_f16_nrngo(out_f16 + i, *(const v16f *)(root + i));
    }
    kv32_fence();
    return DP_OK;
}
