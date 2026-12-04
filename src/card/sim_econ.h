/* sim_econ.h: Phase 4 16-Slot MVEX Inventory Arithmetic & 16-Offer MVEX Villager Trading Math.
 *
 * Inventory Arithmetic (sim_inv_*):
 *   - 16-slot parallel ItemStack merge & distribution via 4-step VPERMD Hillis-Steele MVEX prefix sum
 *     (finds all matching (item_id, nbt_hash) slots + empty slots, distributes incoming stack in O(log 16)
 *     vector ops with zero branches!).
 *   - 16-slot Redstone Comparator signal: exact MC AbstractContainerMenu.getRedstoneSignalFromContainer
 *     (sum(count[i] / max_stack[i]) -> floor(1 + avg * 14), 0 when empty).
 *   - 16-ingredient batch max-craftable count & exact ingredient deduction.
 *
 * Villager Trading Math (sim_villager_*):
 *   - 16-offer parallel MerchantOffer.getCostA() pricing:
 *       demand_adj    = max(0, floor(base * demand * price_mult))
 *       rep_adj       = -floor(gossip_rep * price_mult)
 *       hero_discount = hero_level > 0 ? max(1, floor(base * (0.3 + 0.0625 * (hero_level - 1)))) : 0
 *       final_cost    = clamp(base + demand_adj + rep_adj - hero_discount, 1, max_stack)
 *   - 16-offer batch restock demand update (demand = max(0, demand + 2*uses - max_uses)) + trade-lock bitmask.
 *
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 64-byte aligned, freestanding. */
#ifndef SIM_ECON_H
#define SIM_ECON_H
#include <stdint.h>
#include "dp/kncv32.h"

#define SIM_INV_MAGIC  0x31564E49u /* "INV1" */
#define SIM_VIL_MAGIC  0x314C4956u /* "VIL1" */
#define SIM_ECON_VER   1u

/* ---- Inventory Arithmetic ---- */
struct sim_inv_slot_batch { /* 64-byte aligned SoA block of npad16 slots (multiple of 16) */
    uint32_t magic, version, size;
    uint32_t n_slots, npad16;
    uint32_t op;          /* 1=MERGE_ADD, 2=COMPARATOR_SIGNAL, 3=CRAFT_BATCH */
    int32_t  in_item_id;  /* MERGE_ADD: incoming item id */
    int32_t  in_nbt_hash; /* MERGE_ADD: incoming NBT tag hash */
    int32_t  in_count;    /* MERGE_ADD: incoming stack count */
    int32_t  in_max_stack;/* MERGE_ADD: incoming item max stack (1, 16, or 64) */
    uint32_t off_item_id; /* int32_t[npad16] (0 = empty) */
    uint32_t off_nbt;     /* int32_t[npad16] */
    uint32_t off_count;   /* int32_t[npad16] (updated in place on MERGE_ADD / CRAFT_BATCH) */
    uint32_t off_max;     /* int32_t[npad16] (max stack per slot) */
    uint32_t off_need;    /* CRAFT_BATCH: int32_t[npad16] required count per ingredient slot */
    uint32_t max_crafts;  /* CRAFT_BATCH: upper cap on crafts (e.g. 64) */
};
_Static_assert(sizeof(struct sim_inv_slot_batch) == 64, "sim_inv_slot_batch is 1 cache line");

struct sim_inv_out { /* 64 bytes */
    int32_t  remaining;       /* MERGE_ADD: leftover items that did not fit */
    int32_t  inserted;        /* MERGE_ADD: total items inserted */
    int32_t  comparator_sig;  /* COMPARATOR_SIGNAL: 0..15 */
    int32_t  crafts_done;     /* CRAFT_BATCH: exact number of recipes crafted */
    uint32_t pad[12];
};
_Static_assert(sizeof(struct sim_inv_out) == 64, "sim_inv_out is 1 cache line");

/* ---- Villager Trading Math ---- */
struct sim_villager_req { /* 64 bytes */
    uint32_t magic, version, size;
    uint32_t n_offers, npad16;
    uint32_t op;              /* 1=PRICE_OFFERS, 2=RESTOCK_DEMAND */
    int32_t  gossip_rep;      /* player gossip reputation with villager (e.g. -200..+100) */
    int32_t  hero_level;      /* Hero of the Village effect level (0 = none, 1..5) */
    uint32_t off_base_cost;   /* int32_t[npad16] */
    uint32_t off_max_stack;   /* int32_t[npad16] (usually 64) */
    uint32_t off_demand;      /* int32_t[npad16] (updated in place on RESTOCK_DEMAND) */
    uint32_t off_uses;        /* int32_t[npad16] (reset to 0 on RESTOCK_DEMAND) */
    uint32_t off_max_uses;    /* int32_t[npad16] */
    uint32_t off_price_mult;  /* float[npad16] (e.g. 0.05f or 0.2f) */
    uint32_t off_final_cost;  /* int32_t[npad16] output final Emerald/item cost */
    uint32_t off_locked;      /* uint32_t[npad16] output: 1 if uses >= max_uses */
};
_Static_assert(sizeof(struct sim_villager_req) == 64, "sim_villager_req is 1 cache line");

struct sim_villager_out { /* 64 bytes */
    uint32_t n_offers;
    uint32_t n_locked;
    int32_t  total_cost_sum;
    uint32_t pad[13];
};
_Static_assert(sizeof(struct sim_villager_out) == 64, "sim_villager_out is 1 cache line");

int sim_inv_check(const struct sim_inv_slot_batch *req, uint64_t bytes);
int sim_inv_run(const struct sim_inv_slot_batch *req, uint8_t *buf, struct sim_inv_out *out);

int sim_villager_check(const struct sim_villager_req *req, uint64_t bytes);
int sim_villager_run(const struct sim_villager_req *req, uint8_t *buf, struct sim_villager_out *out);
#endif
