/* arith_checks.c: the dp_check functions of arith.c accept a well-formed params block and refuse every
 * malformed one (short block, null, round type out of range, interval-select table outside the block,
 * misaligned, too many thresholds). Counts accepted-when-it-must and refused-when-it-must. */
#include <stdio.h>
#include <string.h>
#include "arith.h"

static int ok, bad;
static void want(const char *what, int got, int expect)
{
    if (got == expect) ok++;
    else { bad++; printf("  WRONG %s: got %d want %d\n", what, got, expect); }
}

int main(void)
{
    unsigned char blk[256] __attribute__((aligned(64)));
    memset(blk, 0, sizeof blk);
    want("add ok", dp_arith_add_check(blk, 4), 0);
    want("add short", dp_arith_add_check(blk, 3), -1);
    want("add null", dp_arith_add_check(0, 64), -1);
    want("clamp ok", dp_arith_clamp_check(blk, 8), 0);
    want("clamp short", dp_arith_clamp_check(blk, 7), -1);
    want("rangechoice_const ok", dp_arith_rangechoice_const_check(blk, 16), 0);
    want("rangechoice_const short", dp_arith_rangechoice_const_check(blk, 15), -1);
    struct dp_arith_round *r = (struct dp_arith_round *)blk;
    for (int t = -2; t <= 5; t++) { r->type = t; want("round type", dp_arith_round_check(blk, 4), t >= 0 && t <= 3 ? 0 : -1); want("intmult type", dp_arith_intmult_check(blk, 4), t >= 0 && t <= 3 ? 0 : -1); }
    struct dp_arith_intervalselect *q = (struct dp_arith_intervalselect *)blk;
    q->nthr = 3; q->nsamp = 4; q->thr_off = 16;
    want("interval ok", dp_arith_intervalselect_check(blk, 16 + 12), 0);
    want("interval table past the block", dp_arith_intervalselect_check(blk, 16 + 11), -1);
    want("interval short header", dp_arith_intervalselect_check(blk, 15), -1);
    q->nthr = 4;
    want("interval more thresholds than samplers - 1", dp_arith_intervalselect_check(blk, 256), -1);
    q->nthr = 3; q->thr_off = 18;
    want("interval misaligned", dp_arith_intervalselect_check(blk, 256), -1);
    q->thr_off = 8;
    want("interval table inside the header", dp_arith_intervalselect_check(blk, 256), -1);
    q->thr_off = 0xFFFFFFF0u;
    want("interval offset overflow", dp_arith_intervalselect_check(blk, 256), -1);
    q->thr_off = 16; q->nsamp = 0;
    want("interval no samplers", dp_arith_intervalselect_check(blk, 256), -1);
    q->nsamp = 5000; q->nthr = 2;
    want("interval too many samplers", dp_arith_intervalselect_check(blk, 256), -1);
    q->nsamp = 4; q->nthr = 0;
    want("interval zero thresholds", dp_arith_intervalselect_check(blk, 16), 0);
    printf("arith_checks: right %d, wrong %d\n", ok, bad);
    puts(bad ? "RESULT FAIL" : "RESULT PASS");
    return bad != 0;
}
