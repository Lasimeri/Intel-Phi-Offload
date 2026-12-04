/* sim_econ.c: Phase 4 16-Slot MVEX Inventory Arithmetic & 16-Offer MVEX Villager Trading Math.
 * Uses 4-step VPERMD Hillis-Steele parallel prefix sums for branchless 16-slot stack merging!
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_econ.h"

static const int32_t ECON_IOTA[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
static const int32_t HS_S1[16] KV32_AL64     = { 0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14 };
static const int32_t HS_S2[16] KV32_AL64     = { 0,0,0,1,2,3,4,5,6,7,8,9,10,11,12,13 };
static const int32_t HS_S4[16] KV32_AL64     = { 0,0,0,0,0,1,2,3,4,5,6,7,8,9,10,11 };
static const int32_t HS_S8[16] KV32_AL64     = { 0,0,0,0,0,0,0,0,0,1,2,3,4,5,6,7 };

static const float KF_ZERO_C  = 0.0f;
static const float KF_ONE_C2  = 1.0f;
static const float KF_14_C    = 14.0f;
static const float KF_HERO_B  = 0.3f;
static const float KF_HERO_S  = 0.0625f;

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

KV32_INLINE v16i vmax_i_e(v16i a, v16i b) { return sel_i(k_lt_i(a, b), b, a); }
KV32_INLINE v16i vmin_i_e(v16i a, v16i b) { return sel_i(k_lt_i(a, b), a, b); }

/* 4-Step Hillis-Steele Inclusive Prefix Sum across 16 INT32 MVEX lanes (4 VPERMD + 4 VPADDD!) */
KV32_INLINE v16i prefix_sum16_i(v16i v)
{
    static const int32_t K1 = 1, K2 = 2, K4 = 4, K8 = 8;
    const v16i iota = *(const v16i *)ECON_IOTA;
    v = sel_i(k_not(k_lt_i(iota, bc_i(&K1))), v + perm_i(*(const v16i *)HS_S1, v), v);
    v = sel_i(k_not(k_lt_i(iota, bc_i(&K2))), v + perm_i(*(const v16i *)HS_S2, v), v);
    v = sel_i(k_not(k_lt_i(iota, bc_i(&K4))), v + perm_i(*(const v16i *)HS_S4, v), v);
    v = sel_i(k_not(k_lt_i(iota, bc_i(&K8))), v + perm_i(*(const v16i *)HS_S8, v), v);
    return v;
}

/* ================================================================ INVENTORY ARITHMETIC */
int sim_inv_check(const struct sim_inv_slot_batch *req, uint64_t bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_INV_MAGIC || req->version != SIM_ECON_VER) return -1;
    if (req->n_slots == 0u || req->n_slots > 65536u || req->npad16 != KV32_PAD_F32(req->n_slots)) return -1;
    const uint64_t ib = (uint64_t)req->npad16 * 4u;
    if (!span_ok(req->off_item_id, ib, bytes) || !span_ok(req->off_nbt, ib, bytes)) return -1;
    if (!span_ok(req->off_count, ib, bytes) || !span_ok(req->off_max, ib, bytes)) return -1;
    if (req->op == 3u && !span_ok(req->off_need, ib, bytes)) return -1;
    return (req->op >= 1u && req->op <= 3u) ? 0 : -1;
}

int sim_inv_run(const struct sim_inv_slot_batch *req, uint8_t *buf, struct sim_inv_out *out)
{
    if (!req || !buf || !out || !aligned64((uintptr_t)buf)) return -3;
    int32_t *item_id = (int32_t *)(buf + req->off_item_id);
    int32_t *nbt     = (int32_t *)(buf + req->off_nbt);
    int32_t *count   = (int32_t *)(buf + req->off_count);
    int32_t *max_st  = (int32_t *)(buf + req->off_max);

    static const int32_t K0 = 0, K1 = 1;
    const v16i zero = bc_i(&K0), iota = *(const v16i *)ECON_IOTA;
    const uint32_t n = req->n_slots;
    const int32_t n_i32 = (int32_t)n;
    const v16i vn = bc_i(&n_i32);

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)out)[z] = 0u;

    if (req->op == 1u) {
        /* OP 1: 16-Slot Parallel ItemStack Merge + Empty-Slot Fill via Hillis-Steele Prefix Sum!
         * Pass A: merge into existing partial stacks matching (in_item_id, in_nbt_hash).
         * Pass B: fill empty slots (item_id == 0) with any remaining count. */
        int32_t rem = req->in_count;
        const v16i vin_id  = bc_i(&req->in_item_id);
        const v16i vin_nbt = bc_i(&req->in_nbt_hash);
        const v16i vin_max = bc_i(&req->in_max_stack);

        for (int pass = 0; pass < 2 && rem > 0; pass++) {
            for (uint32_t i = 0; i < n && rem > 0; i += 16u) {
                const int32_t i32 = (int32_t)i;
                const kmask live = k_lt_i(bc_i(&i32) + iota, vn);
                const v16i sid  = *(const v16i *)(item_id + i);
                const v16i snbt = *(const v16i *)(nbt + i);
                const v16i scnt = *(const v16i *)(count + i);
                const v16i smax = *(const v16i *)(max_st + i);

                kmask match;
                v16i space;
                if (pass == 0) {
                    match = k_and(live, k_and(k_eq_i(sid, vin_id), k_eq_i(snbt, vin_nbt)));
                    space = sel_i(match, vmax_i_e(smax - scnt, zero), zero);
                } else {
                    match = k_and(live, k_eq_i(sid, zero));
                    space = sel_i(match, vin_max, zero);
                }
                if (!k_any(k_lt_i(zero, space))) continue;

                /* 4-step MVEX prefix sum across 16 slots -> exact per-slot deposit in 1 pass! */
                const v16i pref_inc = prefix_sum16_i(space);
                const v16i pref_exc = pref_inc - space;
                const v16i vrem = bc_i(&rem);
                const v16i avail = vmax_i_e(vrem - pref_exc, zero);
                const v16i take  = vmin_i_e(space, avail);
                const kmask wrote = k_lt_i(zero, take);

                *(v16i *)(count + i) = scnt + take;
                if (pass == 1) {
                    *(v16i *)(item_id + i) = sel_i(wrote, vin_id, sid);
                    *(v16i *)(nbt + i)     = sel_i(wrote, vin_nbt, snbt);
                    *(v16i *)(max_st + i)  = sel_i(wrote, vin_max, smax);
                }
                int32_t tot_a[16] KV32_AL64;
                *(v16i *)tot_a = pref_inc;
                const int32_t batch_cap = tot_a[15];
                rem = (rem > batch_cap) ? (rem - batch_cap) : 0;
            }
        }
        out->remaining = rem;
        out->inserted  = req->in_count - rem;
        return 0;
    }

    if (req->op == 2u) {
        /* OP 2: Exact Minecraft AbstractContainerMenu.getRedstoneSignalFromContainer (0..15) */
        v16f sum_frac = bc_f(&KF_ZERO_C);
        const v16f fone = bc_f(&KF_ONE_C2);
        uint32_t nonempty = 0;

        for (uint32_t i = 0; i < n; i += 16u) {
            const int32_t i32 = (int32_t)i;
            const kmask live = k_lt_i(bc_i(&i32) + iota, vn);
            const v16i scnt = sel_i(live, *(const v16i *)(count + i), zero);
            const v16i smax = sel_i(live, vmax_i_e(*(const v16i *)(max_st + i), bc_i(&K1)), bc_i(&K1));
            const kmask has = k_and(live, k_lt_i(zero, scnt));
            nonempty += k_popcnt(has);
            const v16f fc = __builtin_convertvector(scnt, v16f);
            const v16f fm = __builtin_convertvector(smax, v16f);
            sum_frac = sum_frac + sel_f(has, fc * rcp23_f(fm), bc_f(&KF_ZERO_C));
        }

        if (nonempty == 0u) {
            out->comparator_sig = 0;
            return 0;
        }
        /* Horizontal sum of 16 FP32 lanes in MVEX (zero scalar float!) */
        float fa[16] KV32_AL64;
        *(v16f *)fa = sum_frac;
        v16f acc = bc_f(&KF_ZERO_C);
        for (int k = 0; k < 16; k++) acc = acc + bc_f(fa + k);
        const v16f fn = __builtin_convertvector(vn, v16f);
        const v16f avg = acc * rcp23_f(fn);
        const v16f sig_f = fmadd_f(avg, bc_f(&KF_14_C), fone);
        int32_t sig_a[16] KV32_AL64;
        *(v16i *)sig_a = floor_i_f(sig_f);
        out->comparator_sig = sig_a[0] > 15 ? 15 : sig_a[0];
        return 0;
    }

    /* OP 3: 16-Ingredient Batch Max-Craftable Count & Exact Deduction */
    const int32_t *need = (const int32_t *)(buf + req->off_need);
    int32_t cap = (int32_t)req->max_crafts;
    v16i vmin_c = bc_i(&cap);

    for (uint32_t i = 0; i < n; i += 16u) {
        const int32_t i32 = (int32_t)i;
        const kmask live = k_lt_i(bc_i(&i32) + iota, vn);
        const v16i have = *(const v16i *)(count + i);
        const v16i nd   = *(const v16i *)(need + i);
        const kmask reqd = k_and(live, k_lt_i(zero, nd));
        if (!k_any(reqd)) continue;
        const v16i safe_nd = sel_i(reqd, nd, bc_i(&K1));
        /* Exact integer floor(have / safe_nd) via FP32 rcp + 1 exact remainder correction */
        const v16f fh = __builtin_convertvector(vmax_i_e(have, zero), v16f);
        const v16f fn = __builtin_convertvector(safe_nd, v16f);
        v16i q = trunc_i_f(fh * rcp23_f(fn));
        /* Exact integer correction: ensure q*nd <= have < (q+1)*nd (handles any rcp23 1-ULP) */
        const v16i qn = q * safe_nd;
        q = sel_i(k_lt_i(have, qn), q - bc_i(&K1), q);
        q = sel_i(k_not(k_lt_i(have, (q + bc_i(&K1)) * safe_nd)), q + bc_i(&K1), q);
        q = vmax_i_e(q, zero);
        vmin_c = sel_i(reqd, vmin_i_e(vmin_c, q), vmin_c);
    }

    int32_t mc_a[16] KV32_AL64;
    *(v16i *)mc_a = vmin_c;
    int32_t crafts = cap;
    for (int k = 0; k < 16; k++) if (mc_a[k] < crafts) crafts = mc_a[k];
    if (crafts < 0) crafts = 0;

    if (crafts > 0) {
        const v16i vc = bc_i(&crafts);
        for (uint32_t i = 0; i < n; i += 16u) {
            const int32_t i32 = (int32_t)i;
            const kmask live = k_lt_i(bc_i(&i32) + iota, vn);
            const v16i have = *(const v16i *)(count + i);
            const v16i nd   = *(const v16i *)(need + i);
            const v16i rem  = sel_i(live, have - nd * vc, have);
            *(v16i *)(count + i) = rem;
            /* Zero item_id when slot count hits 0 */
            const kmask emp = k_and(live, k_not(k_lt_i(zero, rem)));
            *(v16i *)(item_id + i) = sel_i(emp, zero, *(const v16i *)(item_id + i));
        }
    }
    out->crafts_done = crafts;
    return 0;
}

/* ================================================================ VILLAGER TRADING MATH */
int sim_villager_check(const struct sim_villager_req *req, uint64_t bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_VIL_MAGIC || req->version != SIM_ECON_VER) return -1;
    if (req->n_offers == 0u || req->n_offers > 65536u || req->npad16 != KV32_PAD_F32(req->n_offers)) return -1;
    const uint64_t ib = (uint64_t)req->npad16 * 4u;
    if (!span_ok(req->off_base_cost, ib, bytes) || !span_ok(req->off_max_stack, ib, bytes)) return -1;
    if (!span_ok(req->off_demand, ib, bytes) || !span_ok(req->off_uses, ib, bytes)) return -1;
    if (!span_ok(req->off_max_uses, ib, bytes) || !span_ok(req->off_price_mult, ib, bytes)) return -1;
    if (!span_ok(req->off_final_cost, ib, bytes) || !span_ok(req->off_locked, ib, bytes)) return -1;
    return (req->op == 1u || req->op == 2u) ? 0 : -1;
}

int sim_villager_run(const struct sim_villager_req *req, uint8_t *buf, struct sim_villager_out *out)
{
    if (!req || !buf || !out || !aligned64((uintptr_t)buf)) return -3;
    const int32_t *base_c  = (const int32_t *)(buf + req->off_base_cost);
    const int32_t *max_st  = (const int32_t *)(buf + req->off_max_stack);
    int32_t       *demand  = (int32_t *)(buf + req->off_demand);
    int32_t       *uses    = (int32_t *)(buf + req->off_uses);
    const int32_t *max_u   = (const int32_t *)(buf + req->off_max_uses);
    const float   *pmult   = (const float *)(buf + req->off_price_mult);
    int32_t       *final_c = (int32_t *)(buf + req->off_final_cost);
    uint32_t      *locked  = (uint32_t *)(buf + req->off_locked);

    static const int32_t K0 = 0, K1 = 1;
    const v16i zero = bc_i(&K0), one = bc_i(&K1), iota = *(const v16i *)ECON_IOTA;
    const uint32_t n = req->n_offers;
    const int32_t n_i32 = (int32_t)n;
    const v16i vn = bc_i(&n_i32);

    /* Hero of the Village discount factor: level > 0 ? 0.3 + 0.0625 * (level - 1) : 0 */
    const int32_t hl = req->hero_level;
    const int32_t hl_m1 = hl > 0 ? (hl - 1) : 0;
    const v16f hero_ratio = (hl > 0)
        ? fmadd_f(__builtin_convertvector(bc_i(&hl_m1), v16f), bc_f(&KF_HERO_S), bc_f(&KF_HERO_B))
        : bc_f(&KF_ZERO_C);
    const v16f rep_f = __builtin_convertvector(bc_i(&req->gossip_rep), v16f);

    uint32_t n_locked = 0;
    v16i cost_acc = zero;

    for (uint32_t i = 0; i < n; i += 16u) {
        const int32_t i32 = (int32_t)i;
        const kmask live = k_lt_i(bc_i(&i32) + iota, vn);

        v16i dem = *(const v16i *)(demand + i);
        v16i use = *(const v16i *)(uses + i);
        const v16i mxu = *(const v16i *)(max_u + i);

        if (req->op == 2u) {
            /* Exact MC MerchantOffer.updateDemand(): demand = max(0, demand + uses + uses - maxUses); uses = 0 */
            dem = vmax_i_e(dem + use + use - mxu, zero);
            use = zero;
            *(v16i *)(demand + i) = dem;
            *(v16i *)(uses + i)   = use;
        }

        const v16i bcost = *(const v16i *)(base_c + i);
        const v16i mstk  = *(const v16i *)(max_st + i);
        const v16f pm    = *(const v16f *)(pmult + i);
        const v16f bcf   = __builtin_convertvector(bcost, v16f);
        const v16f demf  = __builtin_convertvector(dem, v16f);

        /* Exact MC MerchantOffer.getCostA():
         *   demand_adj = max(0, floor(base * demand * priceMultiplier))
         *   rep_adj    = -floor(gossip_rep * priceMultiplier)
         *   hero_disc  = hero_level > 0 ? max(1, floor(base * hero_ratio)) : 0
         *   cost       = clamp(base + demand_adj + rep_adj - hero_disc, 1, max_stack) */
        const v16i dem_adj = vmax_i_e(floor_i_f((bcf * demf) * pm), zero);
        const v16i rep_adj = zero - floor_i_f(rep_f * pm);
        const v16i h_disc  = (hl > 0) ? vmax_i_e(floor_i_f(bcf * hero_ratio), one) : zero;
        const v16i raw_c   = bcost + dem_adj + rep_adj - h_disc;
        const v16i fin_c   = vmin_i_e(vmax_i_e(raw_c, one), mstk);

        const kmask is_lck = k_and(live, k_not(k_lt_i(use, mxu)));
        n_locked += k_popcnt(is_lck);
        cost_acc += sel_i(live, fin_c, zero);

        *(v16i *)(final_c + i) = sel_i(live, fin_c, zero);
        *(v16u *)(locked + i)  = (v16u)sel_i(is_lck, one, zero);
    }

    int32_t ca[16] KV32_AL64;
    *(v16i *)ca = cost_acc;
    int32_t sum_c = 0;
    for (int k = 0; k < 16; k++) sum_c += ca[k];

    for (uint32_t z = 0; z < 16u; z++) ((uint32_t *)out)[z] = 0u;
    out->n_offers = n;
    out->n_locked = n_locked;
    out->total_cost_sum = sum_c;
    return 0;
}
