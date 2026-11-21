/* replay_arith: the arith kernels (src/card/dp/arith.c) over the game's own answers (cases.bin from DumpArith.java).
 *   replay_arith CASES.BIN
 * Float-free: every value is read and compared as uint32_t bits by replay.h (two NaNs of different payload count as equal,
 * as in the gate of the arith front, and are counted apart). The host build defines REPLAY_HOST to set arith_est_mode (the
 * host emulation of the estimate instructions); on the card the estimates are the instructions and the mode is ignored. */
#include "arith.h"
#include "../replay.h"

#define OPS(X) X(add) X(sub) X(mul) X(div) X(min) X(max) X(abs) X(square) X(cube) X(negate) X(reciprocal) X(sign) X(sqrt) X(squeeze) X(lerp) \
    X(const_add) X(const_sub) X(const_mul) X(const_div) X(const_min) X(const_max) X(leakyrelu) X(clamp) X(lerp_cfirst) X(lerp_csecond) \
    X(rangechoice) X(rangechoice_const) X(singlethreshold) X(constant) X(round) X(intmult) X(intervalselect)

#define NAME(op) { #op, "lanes" },
static const struct rp_kernel KERNELS[] = { { "-", "-" }, OPS(NAME) };
#undef NAME
#define FN(op) dp_arith_##op,
static dp_kernel *const KFN[] = { 0, OPS(FN) };
#undef FN
#define CK(op) dp_arith_##op##_check,
static dp_check *const KCK[] = { 0, OPS(CK) };
#undef CK
#define COUNT(op) +1
enum { NK = 0 OPS(COUNT) };
#undef COUNT

#ifdef REPLAY_HOST
extern int arith_est_mode;
static void setmode(uint32_t m) { arith_est_mode = (int)m; }
#else
static void setmode(uint32_t m) { (void)m; }
#endif

static int check(uint32_t k, const void *params, uint64_t len) { return KCK[k](params, len); }

static int exec(const struct rp_run *r)
{
    const void *ins[RP_MAXIN + 1];
    for (uint32_t i = 0; i < r->c->h->nin; i++) ins[i] = r->in[i];
    ins[r->c->h->nin] = NULL;
    KFN[r->c->h->kernel]((const struct dp_vol *)r->vol, r->params, (const void *)ins, r->out[0]);
    return 0;
}

static const struct rp_family FAMILY = { "arith", 1, NK, KERNELS, check, exec, setmode, NULL };

int main(int argc, char **argv) { return rp_main(argc, argv, &FAMILY); }
