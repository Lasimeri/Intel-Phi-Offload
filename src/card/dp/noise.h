/* noise.h: the noise samplers of Minecraft 26.3 as density-program kernels (front `noise`). Little-endian
 * params blocks, every offset in bytes from the start of the block and a multiple of 64, no pointers.
 * Decode notes and what each kernel reproduces: docs/fronts/noise.md.
 *
 *   params (64 B) | layers (128 B each) | perm tables (1024 B each: 256 x int32, perms[i] & 255)
 *
 * One params block describes one NoiseStack (all the layers of a NormalNoise.create, of a BlendedNoise
 * fbm, of a legacy stack) and the sampler wrapped around it (xzScale, yScale). The same block serves the
 * volume kernels and the point kernels.
 *
 * Kernels (volume ones are dp_kernel of mcdensity.h):
 *   dp_noise_sampler     NoiseFunction$Sampler.sampleVolume       in: none
 *   dp_noise_shiftb      ShiftNoiseFunction$ShiftB$1.sampleVolume in: none (flags: amp_bits is 4.0f, scales 0.25)
 *   dp_noise_shifted_xz  NoiseFunction$ShiftedXzSampler.sampleVolume   in[0] shiftX, in[1] shiftZ
 *   dp_noise_shifted_xyz NoiseFunction$ShiftedXyzSampler.sampleVolume  in[0] shiftX, in[1] shiftY, in[2] shiftZ
 * Point kernels (arrays 64-byte aligned, padded to a multiple of 16 entries; n entries are computed,
 * the padding lanes are read and written):
 *   dp_noise_points         PerlinNoise.get / SmearedPerlinNoise.get of ONE layer, coordinates given as doubles
 *   dp_noise_stack_points   NoiseStack.get(x, y, z)
 *   dp_noise_sampler_points NoiseFunction$Sampler.sampleValue (int block coordinates)
 *   dp_noise_shiftb_points  ShiftB$1.sampleValue
 *   dp_noise_shifted_points ShiftedXz / ShiftedXyz .sampleValue, the shift values given as floats
 */
#ifndef NOISE_H
#define NOISE_H
#include <stdint.h>
#include "mcdensity.h"

#define DP_NOISE_MAGIC 0x53504E44u /* "DNPS" */
#define DP_NOISE_VERSION 1u
#define DP_NOISE_MAX_LAYERS 256u

struct dp_noise_layer {      /* 128 bytes: one Layer of a NoiseStack with its Perlin noise */
    uint32_t perm_off;       /* 256 x int32: GradientNoise.perms[i] & 255 */
    uint32_t smeared;        /* 0 PerlinNoise, 1 SmearedPerlinNoise */
    float amp;               /* Layer.amplitude */
    uint32_t ampv_bits;      /* float bits of (params.amp * amp), a float product the host makes: the amplitude of this layer in addToVolume */
    double freq;             /* Layer.frequency */
    double ox, oy, oz;       /* GradientNoise.offsetX, offsetY, offsetZ */
    double fudge;            /* SmearedPerlinNoise.fudgeYScale, else 0 */
    double rfudge;           /* 1.0 / fudge, rounded by the host (the card has no divide) */
    double nfudge;           /* -fudge */
    uint32_t pad1[14];
};

struct dp_noise_params {     /* 64 bytes */
    uint32_t magic, version;
    uint32_t nlayers;
    uint32_t layers_off;
    double xz_scale, y_scale;   /* NoiseFunction$Sampler.xzScale, yScale */
    float amp;                  /* the amplitude argument of addToVolume (1.0f for Sampler), 4.0f for ShiftB */
    uint32_t flags;             /* reserved, 0 */
    uint32_t pad[6];
};

_Static_assert(sizeof(struct dp_noise_layer) == 128, "a layer is two lines");
_Static_assert(sizeof(struct dp_noise_params) == 64, "params head is one line");

int dp_noise_check(const void *params, uint64_t len);

dp_kernel dp_noise_sampler, dp_noise_shiftb, dp_noise_shifted_xz, dp_noise_shifted_xyz;

void dp_noise_points(const void *params, uint32_t layer, uint32_t n, const double *x, const double *y, const double *z, float *out);
void dp_noise_stack_points(const void *params, uint32_t n, const double *x, const double *y, const double *z, float *out);
void dp_noise_sampler_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz, float *out);
void dp_noise_shiftb_points(const void *params, uint32_t n, const int32_t *ix, const int32_t *iz, float *out);
/* mode 0: ShiftedXz (sy ignored, may be NULL), mode 1: ShiftedXyz */
void dp_noise_shifted_points(const void *params, uint32_t mode, uint32_t n, const int32_t *ix, const int32_t *iy, const int32_t *iz,
    const float *sx, const float *sy, const float *sz, float *out);

/* scratch the volume kernels use on the caller's stack, bytes (for the worker's stack budget) */
#define DP_NOISE_STACK_BYTES 12288
#endif
