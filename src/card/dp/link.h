/* link.h: the density program on the real kernels. The kernel table (opcode to dp_kernel) and the check table
 * (opcode to dp_check) that dp_run and dp_program_check_kernels take (flatten.h), and one entry, dp_density, that
 * checks a program, runs it over a volume and copies the root register out. Front "link". Integer code only: no
 * float arithmetic in this file, no libc, no heap, no global that is written. One source for the host (clang) and
 * the card (-DKNCV_CARD); the kernels it names are arith.c, interp.c, noise.c, spline.c, linked beside it
 * (noise.c needs mc_perlin_fill: src/card/mcperlin.c on the card, src/host/mcperlin_scalar.c on the host).
 *
 * The table of opcode against kernel, and what each kernel reads of a node's params, is docs/fronts/link.md.
 * The params of a node ARE the params struct of its kernel (the kernel's header is the authority; the Flattener
 * writes exactly that). Three kernels need an adapter here because their params depend on the request volume
 * or are not a single block:
 *   DP_OP_INTERPOLATED   the kernel's params carry the corner volume (dp_interp_cell_plan of the node's volume);
 *                        the program carries the first 16 bytes (cells, inverse cells) and the adapter plans the rest
 * Ops with no card kernel are DP_OP_HOST nodes (flatten.h): Log, Pow (Math.log, Math.pow), EndIsland, FindTopSurface,
 * a ContextBound node of an unfolded program, a spline the table rules refuse. Their registers come in host_regs. */
#ifndef DP_LINK_H
#define DP_LINK_H
#include <stdint.h>
#include "flatten.h"

/* kernels[op], NULL for an opcode with no kernel (host ops, aliases, Log, Pow, EndIsland); DP_OP_COUNT entries */
extern dp_kernel *const dp_link_kernels[DP_OP_COUNT];
/* checks[op] for dp_program_check_kernels, NULL where the opcode has no params of its own to prove */
extern dp_check *const dp_link_checks[DP_OP_COUNT];

/* Arena bytes (a multiple of 64) a run of the program over the volume needs, or a negative DP_E_* code. */
int64_t dp_density_arena_bytes(const void *program, uint64_t program_len, const struct dp_vol *vol);

/* Checks the program (dp_program_check_kernels with dp_link_checks), runs it over vol with dp_link_kernels and
 * copies the root register (vol->n floats) to out.
 *   program, program_len   the block of flatten.h, 64-byte aligned
 *   vol                    the request volume (sizes, origin, steps); n and npad are recomputed
 *   host_regs              host_regs[slot] for every DP_OP_HOST node, each npad(domain) floats, 64-byte aligned
 *                          (head.nhost slots; may be NULL when the program has none)
 *   arena, arena_len       64-byte aligned scratch for the registers, arena_len bytes (dp_density_arena_bytes)
 *   out                    vol->n floats; need not be aligned; may not overlap the arena
 * Returns 0, or a DP_E_* code of flatten.h (DP_E_CHECK, DP_E_VOL, DP_E_ARENA, DP_E_KERNEL, DP_E_HOST, DP_E_ARG). */
int dp_density(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len,
    float *out);

/* Fast path for pre-validated resident/checked programs (skips redundant per-chunk dp_program_check_kernels) */
int dp_density_checked(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len,
    float *out);

/* Padded-FP16 output path: streams root register out as 64B-padded IEEE binary16 (CV_F16, vmovnrngoaps {float16}, 2x less BW) */
int dp_density_f16(const void *program, uint64_t program_len, const struct dp_vol *vol, const float *const *host_regs, void *arena, uint64_t arena_len,
    uint16_t *out_f16);

#endif
