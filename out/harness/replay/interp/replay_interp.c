/* replay_interp: the interp kernels (src/card/dp/interp.c) over the game's own answers (cases.bin from DumpInterp.java).
 *   replay_interp CASES.BIN
 * Float-free: bits only (replay.h). Kernel numbers: 1 cell, 2 value, 3 slice, 4 gradient, 5 distance, 6 top, 7 sqrt (dp_interp_sqrt_test),
 * 8 cell_plan, 9 slice_vol, 10 top_plan (its answer is the host build's, not the game's). Case args: kernels 8 to 10 carry their integer
 * arguments in arg0..arg2 (cell_plan: cell_xz, cell_y; slice_vol: mode, coord_a, coord_b; top_plan: lower, cell_height, y_top), kernel 7 the lane
 * count in arg0. A plan returns 1 (passthrough) or 0 (a corner volume): both are the game's answer when the corner volume equals the volume
 * (the gate accepts either), so the status is folded to 0 and the corner volume the plan wrote is what is compared. */
#include "interp.h"
#include "../replay.h"

static const struct rp_kernel KERNELS[] = {
    { "-", "-" }, { "cell", "lanes" }, { "value", "lanes" }, { "slice", "lanes" }, { "gradient", "lanes" }, { "distance", "lanes" }, { "top surface", "lanes" },
    { "sqrt (Mth.sqrt)", "lanes" }, { "cell plan", "words" }, { "slice volume", "words" }, { "top plan (host golden)", "words" },
};

static int check(uint32_t k, const void *params, uint64_t len)
{
    switch (k) {
    case 1: return dp_interp_cell_check(params, len);
    case 2: return dp_interp_value_check(params, len);
    case 3: return dp_interp_slice_check(params, len);
    case 4: return dp_interp_gradient_check(params, len);
    case 5: return dp_interp_distance_check(params, len);
    case 6: return dp_interp_top_check(params, len);
    default: return 0;
    }
}

static int exec(const struct rp_run *r)
{
    const struct rp_chead *h = r->c->h;
    const struct dp_vol *v = (const struct dp_vol *)r->vol;
    const void *ins[9] = { r->in[0], r->in[1], r->in[2], r->in[3], r->in[4], r->in[5], r->in[6], r->in[7], NULL };
    int rc;
    switch (h->kernel) {
    case 1: dp_interp_cell(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 2: dp_interp_value(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 3: dp_interp_slice(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 4: dp_interp_gradient(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 5: dp_interp_distance(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 6: dp_interp_top(v, r->params, (const void *)ins, r->out[0]); return 0;
    case 7: dp_interp_sqrt_test(r->in[0], r->out[0], h->arg[0]); return 0;
    case 8:
        rc = dp_interp_cell_plan(v, (int32_t)h->arg[0], (int32_t)h->arg[1], (struct dp_vol *)r->out[0]);
        return rc == 1 ? 0 : rc;
    case 9: dp_interp_slice_vol(v, (int32_t)h->arg[0], (int32_t)h->arg[1], (int32_t)h->arg[2], (struct dp_vol *)r->out[0]); return 0;
    default: return dp_interp_top_plan(v, (int32_t)h->arg[0], (int32_t)h->arg[1], (int32_t)h->arg[2], (struct dp_interp_top *)r->out[1], (struct dp_vol *)r->out[0]);
    }
}

static const struct rp_family FAMILY = { "interp", 3, 10, KERNELS, check, exec, NULL, NULL };

int main(int argc, char **argv) { return rp_main(argc, argv, &FAMILY); }
