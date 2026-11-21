/* replay_aquifer: the aquifer kernel (src/card/dp/aquifer.c) over the game's own answers (cases.bin from DumpAquifer.java).
 *   replay_aquifer CASES.BIN
 * Kernel 1: dp_aquifer_chunk(params, density, out): params is the PREPARED block (the card never runs dp_aquifer_prepare, which is host
 * only and in aquifer_host.c: the cell arrays are already in the block), in0 the density register (float32 bits, npad), out one byte a
 * block (class in bits 0..1, 0x40 unresolved, 0x80 the game's shouldScheduleFluidUpdate). Compared as bytes. Float-free (replay.h). */
#include "aquifer.h"
#include "../replay.h"

static const struct rp_kernel KERNELS[] = { { "-", "-" }, { "aquifer chunk", "bytes" } };

static int check(uint32_t k, const void *params, uint64_t len) { (void)k; return dp_aquifer_check(params, len); }

static int exec(const struct rp_run *r)
{
    dp_aquifer_chunk((const struct dp_aquifer_params *)r->params, r->in[0], (uint8_t *)r->out[0]);
    return 0;
}

static const struct rp_family FAMILY = { "aquifer", 4, 1, KERNELS, check, exec, NULL, NULL };

int main(int argc, char **argv) { return rp_main(argc, argv, &FAMILY); }
