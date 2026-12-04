/* sim_fluid.h: Phase 4 16-Voxel Contiguous MVEX Water & Lava Fluid Physics Cellular Automaton.
 *
 * Implements Minecraft 26.3 FlowingFluid.getNewLiquid() + infinite water source promotion +
 * Overworld/Nether lava dropOff + falling fluid propagation + Water+Lava Obsidian/Cobblestone/
 * Stone reaction detection over a 16x16x16 section with a 1-voxel neighbor halo.
 *
 * Deranged KNC Alignment Layout:
 *   Each X row of 18 voxels (x = 0..17, interior = 1..16) is padded to a 32-byte stride:
 *     index(x, y, z) = ((y * 18 + z) * 32) + x, total grid bytes = 18 * 18 * 32 = 10,368 bytes.
 *   This guarantees EVERY ld_u8_i(row + 0) and ld_u8_i(row + 16) is 16-byte aligned (zero
 *   unaligned memory faults!), and -X (0..15), 0 (1..16), +X (2..17) are synthesized in ZMM
 *   registers via VPERMD + VPBLENDMD!
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_FLUID_H
#define SIM_FLUID_H
#include <stdint.h>
#include "dp/kncv32.h"

#define SIM_FLUID_MAGIC      0x31444C46u /* "FLD1" */
#define SIM_FLUID_VERSION    1u
#define SIM_FLUID_ROW_STRIDE 32u
#define SIM_FLUID_GRID_BYTES (18u * 18u * 32u) /* 10,368 B (pad to 10,432 B for 64B align) */
#define SIM_FLUID_GRID_PAD   10432u

/* Fluid byte encoding in water_lvl[] and lava_lvl[]:
 *   bits [0..3]: level 0 (empty), 1..7 (flowing), 8 (source / full)
 *   bit 4 (0x10): FALLING flag */
#define FLD_LVL_MASK  0x0Fu
#define FLD_FALLING   0x10u
#define FLD_SOURCE    8u

/* Reaction codes emitted when water meets lava */
#define FLD_REACT_NONE        0u
#define FLD_REACT_OBSIDIAN    1u /* water meets lava source */
#define FLD_REACT_COBBLESTONE 2u /* water meets flowing lava */
#define FLD_REACT_STONE       3u /* water falls onto lava */

/* Section tick flags */
#define FLD_F_INFINITE_WATER (1u << 0) /* Overworld water source conversion rule */
#define FLD_F_NETHER_LAVA    (1u << 1) /* lava dropOff = 1 instead of 2 */

struct sim_fluid_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t flags;       /* FLD_F_* */
    uint32_t off_solid;   /* uint8_t[SIM_FLUID_GRID_PAD]: 1 = solid/opaque block, 0 = passable */
    uint32_t off_water;   /* uint8_t[SIM_FLUID_GRID_PAD]: current water level | FALLING */
    uint32_t off_lava;    /* uint8_t[SIM_FLUID_GRID_PAD]: current lava level | FALLING */
    uint32_t max_deltas;  /* capacity of out_pos / out_val (must have +16 slack) */
    uint32_t pad[8];
};
_Static_assert(sizeof(struct sim_fluid_req) == 64, "sim_fluid_req is 1 cache line");

struct sim_fluid_out_hdr { /* 64 bytes */
    uint32_t n_deltas;
    uint32_t n_water_changes;
    uint32_t n_lava_changes;
    uint32_t n_reactions;
    uint32_t overflow;
    uint32_t pad[11];
};
_Static_assert(sizeof(struct sim_fluid_out_hdr) == 64, "sim_fluid_out_hdr is 1 cache line");

static inline uint32_t sim_fluid_idx(uint32_t x, uint32_t y, uint32_t z)
{
    return (y * 18u + z) * SIM_FLUID_ROW_STRIDE + x;
}

int sim_fluid_check(const struct sim_fluid_req *req, uint64_t bytes);
/* Steps 1 tick of water + lava cellular automaton across all 4,096 interior voxels (1..16)^3 in
 * 16-lane MVEX, writing next_water / next_lava (may be NULL) and VPACKSTORELD-compacted deltas:
 *   out_pos[k] = lx | (lz << 4) | (ly << 8)   (0..15 per axis)
 *   out_val[k] = new_water | (new_lava << 8) | (reaction << 16) */
int sim_fluid_step(const struct sim_fluid_req *req, const uint8_t *in_buf,
                   uint8_t *next_water, uint8_t *next_lava,
                   struct sim_fluid_out_hdr *hdr, int32_t *out_pos, int32_t *out_val);
#endif
