/* mcdensity.h: the contract between the kernels of the density program (one front each) and the
 * interpreter that runs a whole program over a volume (front "flatten"). Everything a kernel and
 * its caller must agree on is here; a kernel's own parameters are its front's business.
 *
 * THE VOLUME. Minecraft 26.3 evaluates a density function over a DensityVolume: sx * sy * sz lattice
 * points, point (x, y, z) at block (x0 + x * stepx, y0 + y * stepy, z0 + z * stepz), stored at index
 * y + (x + z * sx) * sy (DensityVolume.indexUnchecked). Values are float32 (DensityBuffer).
 *
 * BUFFERS. A register is an array of float32, 64-byte aligned, npad = n rounded up to a multiple of
 * 16 long, n = sx * sy * sz. Lanes n..npad-1 are padding: a kernel may read them (they hold defined
 * floats, not necessarily meaningful) and must write them (any value), and must never let them
 * change a lane below n or fault. A kernel never reads or writes outside [0, npad).
 *
 * A KERNEL is one function of this type. It computes one operation of the program for one volume
 * on one thread:
 *     in[0..nin)  the operation's input registers (already computed), nin fixed by the operation
 *     out         the output register; it may be the same array as an input unless the kernel's
 *                 header says otherwise
 *     params      the operation's own constants: a plain struct the front defines, little-endian,
 *                 no pointers, every table referenced by a byte offset from the start of params
 * It is reentrant, writes no global, calls nothing outside its own file except the helpers of
 * kncv.h, and uses no libc (the worker is freestanding).
 *
 * THE CHECK. Each front also gives a function of type dp_check that proves, before any kernel
 * runs, that every offset and count inside a params block stays inside len bytes (the worker's
 * rule: a request is checked before any thread follows it; see src/card/mcworker.c: mc_check).
 *
 * NAMES. Kernels dp_<front>_<operation>, checks dp_<front>_<operation>_check, params structs
 * struct dp_<front>_<operation>, all declared in src/card/dp/<front>.h. Source: src/card/dp/<front>.c,
 * one source for both builds (kncv.h). The host build defines nothing; the card build defines
 * KNCV_CARD.
 *
 * BIT EXACTNESS. A kernel's output must equal, bit for bit, what the game's own sampler class for
 * that operation leaves in a DensityBuffer for the same inputs and volume. Each front's gate
 * proves it on the host against the game (out/harness/boot/Boot.java). */
#ifndef MCDENSITY_H
#define MCDENSITY_H
#include <stdint.h>

struct dp_vol {
    int32_t sx, sy, sz;          /* lattice points an axis */
    int32_t x0, y0, z0;          /* block position of point (0, 0, 0) */
    int32_t stepx, stepy, stepz; /* blocks between neighbouring points */
    uint32_t n;                  /* sx * sy * sz */
    uint32_t npad;               /* n rounded up to a multiple of 16 */
    uint32_t pad[5];
};
_Static_assert(sizeof(struct dp_vol) == 64, "a volume is one line");

typedef void dp_kernel(const struct dp_vol *v, const void *params, const float *const *in, float *out);
typedef int dp_check(const void *params, uint64_t len); /* 0 when the block is safe to follow, else -1 */

static inline uint32_t dp_index(const struct dp_vol *v, int32_t x, int32_t y, int32_t z)
{
    return (uint32_t)(y + (x + z * v->sx) * v->sy);
}
#endif
