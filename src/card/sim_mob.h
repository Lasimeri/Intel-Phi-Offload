/* sim_mob.h: Phase 4 16-Mob MVEX AI Logic, 16-Ray 3D DDA Line-of-Sight, Spawn/Despawn Matrix,
 * and Minecraft 26.3 CombatRules Armor/Toughness/EPF + Knockback + Status-Timer Engine.
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_MOB_H
#define SIM_MOB_H
#include <stdint.h>
#include "dp/kncv32.h"
#include "sim_entity.h"

#define SIM_MOB_MAGIC   0x31424F4Du /* "MOB1" */
#define SIM_MOB_VERSION 1u
#define SIM_MOB_MAX     65536u
#define SIM_MAX_PLAYERS 128u

/* Mob AI output action flags (uint32_t action[n_mobs]) */
#define MOB_ACT_HAS_TARGET      (1u << 0)
#define MOB_ACT_HAS_LOS         (1u << 1)
#define MOB_ACT_DESPAWN_INSTANT (1u << 2) /* > 128 blocks from nearest player */
#define MOB_ACT_DESPAWN_RANDOM  (1u << 3) /* > 32 blocks + idle > 600 + random roll */
#define MOB_ACT_IN_MELEE        (1u << 4) /* within attack reach */

struct sim_player_pos { /* 16 bytes -> 4 players per cache line */
    float x, y, z;
    float stealth_mul; /* 1.0f normal, 0.8f sneaking, 0.07f invisible */
};

struct sim_mob_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t n_mobs, npad_f16, npad_i32;
    uint32_t n_players, players_off; /* sim_player_pos[n_players] */
    uint32_t off_mx, off_my, off_mz; /* f16_t[npad_f16]: mob eye positions */
    uint32_t off_range;              /* f16_t[npad_f16]: follow range (e.g. 16..40) */
    uint32_t off_no_despawn;         /* uint32_t[npad_i32]: 1 if persistent/named/noActionTime<600 */
    uint32_t off_combat;             /* 0 or offset of sim_combat_soa (optional) */
    uint32_t dda_max_steps;          /* max 3D DDA voxel steps for LOS (e.g. 32..64) */
    uint32_t rng_seed_lo;            /* tick seed for despawn random roll */
};
_Static_assert(sizeof(struct sim_mob_req) == 64, "sim_mob_req is 1 cache line");

/* Optional 16-mob combat & status SoA block (all offsets relative to state_buf, 64B-aligned) */
struct sim_combat_soa { /* 64 bytes */
    uint32_t off_raw_dmg;    /* f16_t[npad_f16]: incoming raw damage (0 = no hit this tick) */
    uint32_t off_armor;      /* f16_t[npad_f16]: armor points (0..30) */
    uint32_t off_tough;      /* f16_t[npad_f16]: armor toughness (0..20) */
    uint32_t off_epf;        /* f16_t[npad_f16]: enchantment protection factor (0..20) */
    uint32_t off_res_lvl;    /* int32_t[npad_i32]: Resistance potion level (0..5) */
    uint32_t off_hp;         /* f16_t[npad_f16]: mob HP (updated in place!) */
    uint32_t off_status_t;   /* int32_t[npad_i32]: active status effect timer (decremented >= 0) */
    uint32_t off_out_dmg;    /* f16_t[npad_f16]: final absorbed damage */
    uint32_t pad[8];
};
_Static_assert(sizeof(struct sim_combat_soa) == 64, "sim_combat_soa is 1 cache line");

struct sim_mob_out_hdr { /* 64 bytes */
    uint32_t n_mobs;
    uint32_t n_targeted;
    uint32_t n_los_hits;
    uint32_t n_despawned;
    uint32_t n_killed;
    uint32_t pad[11];
};
_Static_assert(sizeof(struct sim_mob_out_hdr) == 64, "sim_mob_out_hdr is 1 cache line");

int sim_mob_check(const struct sim_mob_req *req, uint64_t state_bytes);
/* Evaluates 16-mob target scoring, 16-ray 3D DDA voxel LOS, despawn matrix, and optional
 * CombatRules damage/HP/status tick. Writes target_idx[npad_i32] (-1 if none) and action[npad_i32]. */
int sim_mob_tick(const struct sim_mob_req *req, uint8_t *state_buf,
                 const struct sim_voxel_grid *opaque_grid, const uint8_t *grid_base,
                 struct sim_mob_out_hdr *hdr, int32_t *out_target_idx, uint32_t *out_action);
#endif
