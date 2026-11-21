/* dp_api.c: the flat face of the density program for a caller that cannot share C structs by
 * header (the mod's Java side, through the Foreign Function and Memory API). Built into libdp.so
 * beside the kernels (src/card/dp/{flatten,link,arith,interp,noise,spline}.c, src/host/mcperlin_scalar.c,
 * src/card/dpworker.c), so what Java checks and runs is the very code the worker runs.
 *
 * Exported by the sources it is built with, called by Java as they are:
 *   dp_density_arena_bytes(program, len, vol)   int64: arena bytes of a run over vol, or a negative DP_E_* code
 *   dpw_check(base, len, out_bytes, scratch_bytes, nslices)   0, or -1: the worker's own check of a request block
 *   dp_density(program, len, vol, host_regs, arena, arena_len, out)   0, or a DP_E_* code
 * Added here: the volume built from plain ints (so Java restates no struct layout), a program
 * check, and the layout numbers Java asserts at load, the way card/Pvc.java asserts the reply's.
 * Integer arguments only; every pointer is the caller's.
 */
#include "dpworker.h"
#include "link.h"
#include <stddef.h>
#include <string.h>

/* The layout a caller must agree with: [0] sizeof dp_vol, [1] sizeof dpw_head, [2] sizeof dpw_job, [3] DPW_MAGIC, [4] DPW_VERSION,
 * [5] DPW_MAX_JOBS, [6] DPW_J_DENSITY, then the offsets: head (njobs, jobs_off, total_bytes, out_bytes, slice_scratch), job (kind, prog_off,
 * prog_len, vol_off, nhost, out_off, out_len), volume (n, npad). 22 numbers in all. */
int dp_api_layout(uint32_t *out, int room)
{
    const uint32_t v[22] = {
        (uint32_t)sizeof(struct dp_vol), (uint32_t)sizeof(struct dpw_head), (uint32_t)sizeof(struct dpw_job), DPW_MAGIC, DPW_VERSION, DPW_MAX_JOBS, DPW_J_DENSITY,
        (uint32_t)offsetof(struct dpw_head, njobs), (uint32_t)offsetof(struct dpw_head, jobs_off), (uint32_t)offsetof(struct dpw_head, total_bytes),
        (uint32_t)offsetof(struct dpw_head, out_bytes), (uint32_t)offsetof(struct dpw_head, slice_scratch),
        (uint32_t)offsetof(struct dpw_job, kind), (uint32_t)offsetof(struct dpw_job, prog_off), (uint32_t)offsetof(struct dpw_job, prog_len),
        (uint32_t)offsetof(struct dpw_job, vol_off), (uint32_t)offsetof(struct dpw_job, nhost), (uint32_t)offsetof(struct dpw_job, out_off),
        (uint32_t)offsetof(struct dpw_job, out_len), (uint32_t)offsetof(struct dp_vol, n), (uint32_t)offsetof(struct dp_vol, npad),
        (uint32_t)offsetof(struct dp_vol, sx) };
    if (room < 22) return -1;
    memcpy(out, v, sizeof v);
    return 22;
}

/* Writes the 64-byte request volume (struct dp_vol) from its nine numbers, with n and npad; 0, or -1 for a size outside 1..4096. */
int dp_api_vol(void *vol, int32_t sx, int32_t sy, int32_t sz, int32_t x0, int32_t y0, int32_t z0, int32_t stepx, int32_t stepy, int32_t stepz)
{
    if (sx < 1 || sy < 1 || sz < 1 || sx > 4096 || sy > 4096 || sz > 4096) return -1;
    struct dp_vol v;
    memset(&v, 0, sizeof v);
    v.sx = sx; v.sy = sy; v.sz = sz; v.x0 = x0; v.y0 = y0; v.z0 = z0; v.stepx = stepx; v.stepy = stepy; v.stepz = stepz;
    v.n = (uint32_t)sx * (uint32_t)sy * (uint32_t)sz;
    v.npad = (v.n + 15u) & ~15u;
    memcpy(vol, &v, sizeof v);
    return 0;
}

/* 0 when the program block passes the structural check and the check of every kernel's params (the first of what dpw_check proves); else -1. */
int dp_api_program_ok(const void *program, uint64_t len)
{
    return dp_program_check_kernels(program, len, dp_link_checks) == 0 ? 0 : -1;
}

/* dp_density over a volume given as nine ints, no host registers: a gate runs a program on the host with it. 0, or a DP_E_* code. */
int dp_api_density(const void *program, uint64_t len, int32_t sx, int32_t sy, int32_t sz, int32_t x0, int32_t y0, int32_t z0, int32_t stepx,
    int32_t stepy, int32_t stepz, void *arena, uint64_t arena_len, float *out)
{
    struct dp_vol v;
    if (dp_api_vol(&v, sx, sy, sz, x0, y0, z0, stepx, stepy, stepz)) return DP_E_VOL;
    return dp_density(program, len, &v, NULL, arena, arena_len, out);
}
