/* replay_noise: the noise kernels (src/card/dp/noise.c) over the game's own answers (cases.bin from DumpNoise.java).
 *   replay_noise CASES.BIN
 * Float-free: bits only (replay.h). Kernel numbers: 1 sampler, 2 shiftb, 3 shifted_xz, 4 shifted_xyz (volume kernels),
 * 5 points, 6 stack_points, 7 sampler_points, 8 shiftb_points, 9 shifted_points (point kernels). Case args: arg0 layer,
 * arg1 point count n, arg2 mode (shifted_points: 0 Xz, 1 Xyz). Every compare is on the raw bits of the game's float. */
#include "noise.h"
#include "../replay.h"

static const struct rp_kernel KERNELS[] = {
    { "-", "-" }, { "sampler (volume)", "lanes" }, { "shiftb (volume)", "lanes" }, { "shifted_xz (volume)", "lanes" }, { "shifted_xyz (volume)", "lanes" },
    { "points (one layer)", "lanes" }, { "stack_points", "lanes" }, { "sampler_points", "lanes" }, { "shiftb_points", "lanes" }, { "shifted_points", "lanes" },
};
static dp_kernel *const VOLK[] = { 0, dp_noise_sampler, dp_noise_shiftb, dp_noise_shifted_xz, dp_noise_shifted_xyz };

static int check(uint32_t k, const void *params, uint64_t len) { (void)k; return dp_noise_check(params, len); }

static int exec(const struct rp_run *r)
{
    const struct rp_chead *h = r->c->h;
    uint32_t k = h->kernel, n = h->arg[1];
    if (k <= 4) {
        const void *ins[4] = { r->in[0], r->in[1], r->in[2], NULL };
        VOLK[k]((const struct dp_vol *)r->vol, r->params, (const void *)ins, r->out[0]);
        return 0;
    }
    switch (k) {
    case 5: dp_noise_points(r->params, h->arg[0], n, r->in[0], r->in[1], r->in[2], r->out[0]); break;
    case 6: dp_noise_stack_points(r->params, n, r->in[0], r->in[1], r->in[2], r->out[0]); break;
    case 7: dp_noise_sampler_points(r->params, n, r->in[0], r->in[1], r->in[2], r->out[0]); break;
    case 8: dp_noise_shiftb_points(r->params, n, r->in[0], r->in[1], r->out[0]); break;
    default: dp_noise_shifted_points(r->params, h->arg[2], n, r->in[0], r->in[1], r->in[2], r->in[3], r->in[4], r->in[5], r->out[0]); break;
    }
    return 0;
}

static const struct rp_family FAMILY = { "noise", 2, 9, KERNELS, check, exec, NULL, NULL };

int main(int argc, char **argv) { return rp_main(argc, argv, &FAMILY); }
