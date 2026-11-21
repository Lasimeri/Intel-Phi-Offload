/* gateshim.c: the host-only test hooks of the noise gate, linked into libnoisegate.so beside noise.c and mcperlin_scalar.c. */
#include "noise_knc.h"

/* The division of the smeared noise, t / fudge, by the sequence noise.c uses (div_fudge) on the host twin of its helpers,
 * against the machine's own IEEE division, over n pairs (n a multiple of 8). Returns the number of pairs whose bits differ. */
long gate_div(const double *t, const double *b, const double *rb, int n, double *out)
{
    long bad = 0;
    for (int i = 0; i + 8 <= n; i += 8) {
        const v8d tv = *(const v8d *)(t + i), bv = *(const v8d *)(b + i), yv = *(const v8d *)(rb + i);
        const v8d q0 = tv * yv;
        const v8d r = nd_fma(-bv, q0, tv);
        const v8d q = nd_fma(r, yv, q0);
        *(v8d *)(out + i) = q;
        for (int l = 0; l < 8; l++) {
            const double want = t[i + l] / b[i + l];
            const double got = q[l];
            if (__builtin_memcmp(&want, &got, 8) != 0) bad++;
        }
    }
    return bad;
}
