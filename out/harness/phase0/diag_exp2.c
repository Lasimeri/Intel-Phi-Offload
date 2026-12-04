#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include "kncv32.h"
int main(void) {
    float in[4096] KV32_AL64, out[4096] KV32_AL64;
    int32_t q[4096] KV32_AL64;
    for (int i = 0; i < 4096; i++) in[i] = 0.05f + (float)i * 0.005f;
    for (int i = 0; i < 4096; i += 16) {
        v16f vx = *(const v16f *)(in + i);
        v16i vq = __builtin_ia32_knc_vcvtfxpntps2dq_zzi(KV32_UI, 0xFFFF, vx, 0x50, 0);
        v16f ve = __builtin_ia32_knc_vexp223ps_zz(KV32_UF, 0xFFFF, (v16f)vq, 0);
        *(v16i *)(q + i) = vq;
        *(v16f *)(out + i) = ve;
    }
    int shown = 0;
    double max_rel = 0;
    for (int i = 0; i < 4096; i++) {
        double w = exp2((double)in[i]);
        double rel = fabs((double)out[i] - w) / w;
        if (rel > max_rel) max_rel = rel;
        if (rel > 1e-6 && shown < 10) {
            printf("i=%4d in=%.7f q=0x%08x got=%.7f want=%.7f rel=%.2e\n",
                   i, in[i], (unsigned)q[i], out[i], w, rel);
            shown++;
        }
    }
    printf("MAX_REL=%.2e shown=%d\n", max_rel, shown);
    return 0;
}
