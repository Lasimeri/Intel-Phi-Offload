/* interp.h: the geometry kernels of the density program (front "interp"): the cell interpolation of
 * terrain, the slices, the gradients, the distance to a point and the search for a top surface.
 * Decode notes: docs/fronts/interp.md. Contract: mcdensity.h. Layers: kncv.h.
 *
 * Every params struct is plain little-endian data, no pointers; a float field holds the float the
 * game's compiled sampler holds (the plan code on the host computes it with the game's own
 * expression, for example 1.0f / (float)cell). Every kernel has a check (dp_check) that proves the
 * params block is safe to follow, and the volume-dependent plan helpers below say which registers
 * the kernel reads and over which volume.
 *
 * The plan helpers are plain integer code, the same on the host and the card; the flatten front calls
 * them to learn the volume of an input register before it evaluates the input. */
#ifndef DP_INTERP_H
#define DP_INTERP_H
#include <stdint.h>
#include "mcdensity.h"

/* ------------------------------------------------------------------------------------------------
 * InterpolatedFunction$Sampler: sampleVolume (all three paths), nin = 1.
 *   in[0] is the input function over the volume *corner* (below); out is over v.
 *   When the plan says "passthrough" the game hands the volume to the input unchanged, so in[0] is
 *   over v itself and the kernel copies it.
 *   out must not be the array of in[0] unless passthrough. */
struct dp_interp_cell {
    int32_t cell_xz, cell_y; /* 1 .. 4096 */
    float inv_xz, inv_y;     /* 1.0f / (float)cell_xz, 1.0f / (float)cell_y: the sampler's own floats */
    struct dp_vol corner;    /* as dp_interp_cell_plan(v, ...) gives it: the kernel verifies it */
};
_Static_assert(sizeof(struct dp_interp_cell) == 16 + 64, "params layout");
/* Returns 1 (passthrough: *corner = *v), 0 (corner volume written), -1 (invalid volume or cell sizes). */
int dp_interp_cell_plan(const struct dp_vol *v, int32_t cell_xz, int32_t cell_y, struct dp_vol *corner);
dp_kernel dp_interp_cell;
dp_check dp_interp_cell_check;

/* InterpolatedFunction$Sampler.sampleValue (the point form) over the lattice of v, nin = 8.
 * in[k] holds the input at the eight corners of each point's cell: corner k = (kx, ky, kz) bits 0, 1, 2
 * (x lowest), the corner block position = point block position - floorMod(position, cell) + k * cell,
 * per axis; each register is over v's lattice shape. Where a point lies on a cell corner on all three
 * axes the game returns the input at the point itself and the kernel returns in[0]. */
struct dp_interp_value {
    int32_t cell_xz, cell_y; /* 1 .. 4096 */
    int32_t off_frac_xz;     /* byte offset (from the start of params) of cell_xz floats: (float)m / (float)cell_xz */
    int32_t off_frac_y;      /* byte offset of cell_y floats: (float)m / (float)cell_y */
};
dp_kernel dp_interp_value;
dp_check dp_interp_value_check;

/* ------------------------------------------------------------------------------------------------
 * SliceFunction$XSampler, YSampler, ZSampler, XzSampler: nin = 1, in[0] over the slice volume. */
enum { DP_SLICE_X = 0, DP_SLICE_Y = 1, DP_SLICE_Z = 2, DP_SLICE_XZ = 3 };
struct dp_interp_slice {
    int32_t mode; /* DP_SLICE_* */
    int32_t pad[3];
};
/* The volume the game gives the input: v with the sliced axes at size 1 and minimum = the slice's coordinate(s).
 * coord_a is x (X, XZ), y (Y) or z (Z); coord_b is z (XZ only). */
void dp_interp_slice_vol(const struct dp_vol *v, int32_t mode, int32_t coord_a, int32_t coord_b, struct dp_vol *slice);
dp_kernel dp_interp_slice;
dp_check dp_interp_slice_check;

/* ------------------------------------------------------------------------------------------------
 * GradientFunction$ClampedSampler, RepeatSampler, MirroredRepeatSampler: nin = 0. */
enum { DP_GRAD_CLAMPED = 0, DP_GRAD_REPEAT = 1, DP_GRAD_MIRRORED = 2 };
struct dp_interp_gradient {
    int32_t mode;       /* DP_GRAD_* */
    int32_t axis;       /* 0 x, 1 y, 2 z */
    int32_t from;       /* fromCoordinate */
    int32_t a;          /* clamped: minCoordinate; repeat, mirrored: coordinateRange (not 0) */
    int32_t b;          /* clamped: maxCoordinate; else unused */
    float from_value;   /* fromValue */
    float factor;       /* coordinateFactor = (toValue - fromValue) / (float)(to - from) */
    int32_t pad;
};
dp_kernel dp_interp_gradient;
dp_check dp_interp_gradient_check;

/* ------------------------------------------------------------------------------------------------
 * DistanceToPointFunction$Sampler: nin = 0. */
enum { DP_DIST_EUCLIDEAN = 0, DP_DIST_EUCLIDEAN_SQUARED = 1, DP_DIST_MANHATTAN = 2, DP_DIST_CHEBYSHEV = 3 };
struct dp_interp_distance {
    int32_t x, y, z;
    int32_t metric; /* DP_DIST_* (DistanceMetric ordinal) */
};
dp_kernel dp_interp_distance;
dp_check dp_interp_distance_check;

/* ------------------------------------------------------------------------------------------------
 * FindTopSurfaceFunction$Sampler.sampleVolume (the sampler is wrapped in YSampler(.., 0) by the compiler,
 * so it is asked over a volume with sizeY = 1). nin = 2:
 *   in[0]  upperBound over v (sizeY = 1)
 *   in[1]  density over the level volume (dp_interp_top_plan): sx, nlevels, sz points, level k at block
 *          y = first_level_y + k * cell_height, the x and z lattice of v. Index y + (x + z * sx) * nlevels.
 * The kernel replaces the game's calls density.sampleValue(x, y, z) by reads of the register: bit exact
 * where the density's sampleVolume and sampleValue agree (NOT for a tree that holds an interpolation:
 * docs/fronts/interp.md). A column that needs a level the register does not hold gets NaN, never a guess. */
struct dp_interp_top {
    int32_t lower_bound;
    int32_t cell_height;      /* 1 .. 4096 */
    int32_t first_level_y;    /* a multiple of cell_height, the lowest level of the register */
    int32_t nlevels;          /* >= 1 */
};
/* levels volume for the lowest level at or above lower_bound up to the one at or below y_top. -1 when invalid. */
int dp_interp_top_plan(const struct dp_vol *v, int32_t lower_bound, int32_t cell_height, int32_t y_top, struct dp_interp_top *p, struct dp_vol *levels);
dp_kernel dp_interp_top;
dp_check dp_interp_top_check;

/* ------------------------------------------------------------------------------------------------
 * Float32 square root, correctly rounded, on the vector unit without a sqrt instruction: an integer
 * digit recurrence on the mantissa. Equals Java's (float)Math.sqrt((double)x) for every x (NaN payloads
 * aside). Defined in interp.c under the name dp_interp_sqrt_test for the host gate: out[i] = sqrt(in[i]),
 * n a multiple of 16, both 64-byte aligned. */
void dp_interp_sqrt_test(const float *in, float *out, uint32_t n);

#endif
