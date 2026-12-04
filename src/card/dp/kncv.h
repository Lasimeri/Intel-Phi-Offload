/* kncv.h: pure 16-lane FP32/INT32 MVEX vector layer backed by kncv32.h (0 FP64, 0 x87).
 * One source for card (phiclang -DKNCV_CARD) and host (clang). */
#ifndef KNCV_H
#define KNCV_H
#include "kncv32.h"

#define KV_INLINE KV32_INLINE
#ifdef KNCV_CARD
#define KV_UF KV32_UF
#define KV_UI KV32_UI
#endif

#ifdef KNCV_ALLOW_LEGACY_FP64
typedef double v8d __attribute__((vector_size(64), aligned(64)));
typedef long long v8q __attribute__((vector_size(64), aligned(64)));
#endif

KV_INLINE v16f gather_f(const float *table, v16i idx) { return (v16f)gather_i((const int32_t *)table, idx); }

#endif
