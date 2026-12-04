/* noise_knc.h: Phase 2 pure 16-lane FP32 MVEX helpers for noise.c (0 FP64, 0 x87).
 * Replaces all 8-lane v8d helpers with 16-lane Dekker FP32-pair (v16f2) helpers from kncv32.h. */
#ifndef NOISE_KNC_H
#define NOISE_KNC_H
#include "kncv.h"

KV_INLINE v16f nd_pick(const float *table, v16i h) { return pick16_f(table, h); }

/* Load 16 raw doubles from memory into a 16-lane Dekker FP32-pair (hi, lo) with 0 FP64 / 0 x87 */
KV_INLINE v16f2 nd_load_d64_16(const double *p)
{
    uint32_t hb[16] KV32_AL64;
    uint32_t lb[16] KV32_AL64;
    const kv32_u64a *u = (const kv32_u64a *)p;
    for (int i = 0; i < 16; i++) {
        kv32_d64_to_f32_pair(u[i], &hb[i], &lb[i]);
    }
    return (v16f2){ *(const v16f *)hb, *(const v16f *)lb };
}

#endif
