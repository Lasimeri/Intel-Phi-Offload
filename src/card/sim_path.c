/* sim_path.c: Phase 4 16-Lane MVEX WalkNodeEvaluator & 16-Neighbor Lockstep 3D A* Pathfinder.
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc. One portable source for host and card. */
#include "sim_path.h"

/* 16 3D neighbor transitions evaluated simultaneously in one 16-lane MVEX vector:
 * Lanes  0..3 : Cardinal  (+X, -X, +Z, -Z, dY=0)   step cost 1.0
 * Lanes  4..7 : Diagonal  (+X+Z, +X-Z, -X+Z, -X-Z) step cost sqrt(2) = 1.41421356
 * Lanes  8..11: Step-Up   (+X, -X, +Z, -Z, dY=+1)  step cost 1.25 (jump cost)
 * Lanes 12..15: Drop-Down (+X, -X, +Z, -Z, dY=-1)  step cost 1.15 */
static const int32_t NB_DX[16] KV32_AL64 = {  1, -1,  0,  0,  1,  1, -1, -1,  1, -1,  0,  0,  1, -1,  0,  0 };
static const int32_t NB_DY[16] KV32_AL64 = {  0,  0,  0,  0,  0,  0,  0,  0,  1,  1,  1,  1, -1, -1, -1, -1 };
static const int32_t NB_DZ[16] KV32_AL64 = {  0,  0,  1, -1,  1, -1,  1, -1,  0,  0,  1, -1,  0,  0,  1, -1 };
static const float   NB_COST[16] KV32_AL64 = {
    1.0f, 1.0f, 1.0f, 1.0f,
    1.41421356f, 1.41421356f, 1.41421356f, 1.41421356f,
    1.25f, 1.25f, 1.25f, 1.25f,
    1.15f, 1.15f, 1.15f, 1.15f
};
static const float KF_ZERO_P  = 0.0f;
static const float KF_INF_P   = 1.0e20f;
static const float KF_H_W     = 1.001f; /* tie-breaking heuristic weight */
static const int32_t KI_ABSM_P = 0x7FFFFFFF;

static inline int aligned64(uint64_t v) { return (v & 63u) == 0; }
static inline int span_ok(uint64_t off, uint64_t bytes, uint64_t len) { return aligned64(off) && off <= len && bytes <= len - off; }

KV32_INLINE v16f abs_f_p(v16f x) { return (v16f)((v16i)x & bc_i(&KI_ABSM_P)); }

int sim_path_check(const struct sim_path_req *req, uint64_t bytes)
{
    if (!req || !aligned64((uintptr_t)req)) return -1;
    if (req->magic != SIM_PATH_MAGIC || req->version != SIM_PATH_VERSION) return -1;
    if (req->nx < 1u || req->nx > SIM_PATH_MAX_DIM || req->ny < 1u || req->ny > 16u || req->nz < 1u || req->nz > SIM_PATH_MAX_DIM) return -1;
    const uint64_t ncells = (uint64_t)req->nx * req->ny * req->nz;
    if (ncells > SIM_PATH_MAX_CELLS) return -1;
    if (!span_ok(req->grid_off, ncells, bytes)) return -1;
    if (req->n_agents == 0u || req->n_agents > 1024u) return -1;
    if (!span_ok(req->agents_off, (uint64_t)req->n_agents * sizeof(struct sim_path_agent), bytes)) return -1;
    return 0;
}

/* 16-Voxel MVEX WalkNodeEvaluator: converts raw NAV_BF_* bytes -> PathType bytes (ny == 16). */
void sim_path_classify_mvex(const uint8_t *raw_flags, uint8_t *pt_out, uint32_t nx, uint32_t ny, uint32_t nz)
{
    static const int32_t K0 = 0, K_SOL = NAV_BF_SOLID, K_WAT = NAV_BF_WATER, K_LAV = NAV_BF_LAVA;
    static const int32_t K_FIR = NAV_BF_FIRE, K_FEN = NAV_BF_FENCE;
    static const int32_t P_BLK = PT_BLOCKED, P_OPN = PT_OPEN, P_WLK = PT_WALKABLE;
    static const int32_t P_WAT = PT_WATER, P_LAV = PT_LAVA, P_FIR = PT_DAMAGE_FIRE, P_FEN = PT_FENCE;
    static const int32_t SH_DN[16] KV32_AL64 = { 0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14 };
    static const int32_t SH_UP[16] KV32_AL64 = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,15 };
    static const int32_t IOTA_P[16] KV32_AL64 = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    static const int32_t K15 = 15;

    if (ny != 16u) {
        /* Fallback for non-16 ny: copy direct */
        const uint32_t n = nx * ny * nz;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t f = raw_flags[i];
            pt_out[i] = (f & NAV_BF_LAVA) ? PT_LAVA : (f & NAV_BF_WATER) ? PT_WATER :
                        (f & NAV_BF_FENCE) ? PT_FENCE : (f & NAV_BF_SOLID) ? PT_BLOCKED : PT_WALKABLE;
        }
        return;
    }

    const v16i zero = bc_i(&K0), iota = *(const v16i *)IOTA_P;
    const v16i sh_dn = *(const v16i *)SH_DN, sh_up = *(const v16i *)SH_UP;
    const kmask not_y0  = k_lt_i(zero, iota);
    const kmask not_y15 = k_lt_i(iota, bc_i(&K15));

    const uint32_t ncols = nx * nz;
    for (uint32_t c = 0; c < ncols; c++) {
        const v16i flg = ld_u8_i(raw_flags + c * 16u);
        const v16i below = sel_i(not_y0, perm_i(sh_dn, flg), zero);
        const v16i above = sel_i(not_y15, perm_i(sh_up, flg), zero);

        const kmask is_sol   = k_not(k_eq_i(flg & bc_i(&K_SOL), zero));
        const kmask is_wat   = k_not(k_eq_i(flg & bc_i(&K_WAT), zero));
        const kmask is_lav   = k_not(k_eq_i(flg & bc_i(&K_LAV), zero));
        const kmask is_fir   = k_not(k_eq_i(flg & bc_i(&K_FIR), zero));
        const kmask is_fen   = k_not(k_eq_i(flg & bc_i(&K_FEN), zero));
        const kmask flr_sol  = k_not(k_eq_i(below & bc_i(&K_SOL), zero));
        const kmask head_blk = k_not(k_eq_i(above & bc_i(&K_SOL), zero));

        v16i pt = bc_i(&P_OPN);
        pt = sel_i(flr_sol,  bc_i(&P_WLK), pt);
        pt = sel_i(head_blk, bc_i(&P_BLK), pt);
        pt = sel_i(is_wat,   bc_i(&P_WAT), pt);
        pt = sel_i(is_fir,   bc_i(&P_FIR), pt);
        pt = sel_i(is_lav,   bc_i(&P_LAV), pt);
        pt = sel_i(is_fen,   bc_i(&P_FEN), pt);
        pt = sel_i(is_sol,   bc_i(&P_BLK), pt);
        st_u8_i(pt_out + c * 16u, pt);
    }
}

struct path_scr {
    uint32_t g_bits[SIM_PATH_MAX_CELLS];  /* 64 KB: IEEE-754 non-negative FP32 bits */
    uint32_t f_bits[SIM_PATH_MAX_CELLS];  /* 64 KB: order-preserving uint32_t heap key (0 x87!) */
    int32_t  parent[SIM_PATH_MAX_CELLS];  /* 64 KB */
    int32_t  heap[SIM_PATH_MAX_CELLS];    /* 64 KB: binary min-heap of cell indices */
    uint8_t  closed[SIM_PATH_MAX_CELLS];  /* 16 KB: 0=unseen, 1=open, 2=closed */
    uint8_t  pt[SIM_PATH_MAX_CELLS];      /* 16 KB: classified PathType grid */
    int32_t  wp_tmp[SIM_PATH_MAX_WP];
};
_Static_assert(sizeof(struct path_scr) <= SIM_PATH_SCRATCH_BYTES, "path scratch fits in 320 KiB");

static inline void heap_push(struct path_scr *S, int *hsz, int32_t cell)
{
    int i = (*hsz)++;
    S->heap[i] = cell;
    const uint32_t fc = S->f_bits[cell];
    while (i > 0) {
        int p = (i - 1) >> 1;
        if (S->f_bits[S->heap[p]] <= fc) break;
        S->heap[i] = S->heap[p];
        S->heap[p] = cell;
        i = p;
    }
}

static inline int32_t heap_pop(struct path_scr *S, int *hsz)
{
    int32_t top = S->heap[0];
    int n = --(*hsz);
    if (n > 0) {
        int32_t last = S->heap[n];
        const uint32_t fl = S->f_bits[last];
        int i = 0;
        for (;;) {
            int l = (i << 1) + 1, r = l + 1, sm = i;
            if (l < n && S->f_bits[S->heap[l]] < fl) sm = l;
            if (r < n && S->f_bits[S->heap[r]] < (sm == i ? fl : S->f_bits[S->heap[sm]])) sm = r;
            if (sm == i) break;
            S->heap[i] = S->heap[sm];
            i = sm;
        }
        S->heap[i] = last;
    }
    return top;
}

int sim_path_solve(const struct sim_path_req *req, const uint8_t *req_buf, void *scratch,
                   uint64_t scratch_bytes, struct sim_path_result *results, uint8_t *out_wp_buf, uint64_t out_wp_bytes)
{
    if (!req || !req_buf || !scratch || !results || scratch_bytes < sizeof(struct path_scr)) return -3;
    struct path_scr *S = (struct path_scr *)scratch;
    const uint32_t nx = req->nx, ny = req->ny, nz = req->nz;
    const uint32_t ncells = nx * ny * nz;
    const uint32_t ncells16 = KV32_PAD_F32(ncells);
    const uint8_t *pt_grid = req_buf + req->grid_off;
    if (req->flags & 1u) {
        sim_path_classify_mvex(pt_grid, S->pt, nx, ny, nz);
        pt_grid = S->pt;
    }

    const struct sim_path_agent *agents = (const struct sim_path_agent *)(req_buf + req->agents_off);
    static const int32_t K0 = 0, KM1 = -1;
    const v16i izero = bc_i(&K0), imone = bc_i(&KM1);
    const v16i vnx = bc_i((const int32_t *)&nx), vny = bc_i((const int32_t *)&ny), vnz = bc_i((const int32_t *)&nz);
    const v16i vdx = *(const v16i *)NB_DX, vdy = *(const v16i *)NB_DY, vdz = *(const v16i *)NB_DZ;
    const v16f vstep = *(const v16f *)NB_COST;
    const v16f vzero = bc_f(&KF_ZERO_P), vinf = bc_f(&KF_INF_P), vhw = bc_f(&KF_H_W);

    for (uint32_t ai = 0; ai < req->n_agents; ai++) {
        const struct sim_path_agent *ag = &agents[ai];
        /* MVEX initialize g_bits[] = +Inf, parent[] = -1, closed[] = 0 */
        for (uint32_t c = 0; c < ncells16; c += 16u) {
            *(v16i *)(S->g_bits + c) = (v16i)vinf;
            *(v16i *)(S->parent + c) = imone;
        }
        for (uint32_t c = 0; c < ncells16; c += 16u) st_u8_i(S->closed + c, izero);

        /* Build 16-entry per-mob PathType malus LUT as uint32_t bits -> 1 ZMM VPERMD register (0 x87!) */
        uint32_t malus_u[16] KV32_AL64;
        const uint32_t *ag_mw = (const uint32_t *)&ag->malus_water;
        const uint32_t *ag_ml = (const uint32_t *)&ag->malus_lava;
        const uint32_t *ag_mf = (const uint32_t *)&ag->malus_fire;
        for (int k = 0; k < 16; k++) malus_u[k] = 0xBF800000u; /* -1.0f */
        malus_u[PT_BLOCKED]     = 0xBF800000u; /* -1.0f */
        malus_u[PT_OPEN]        = 0x3F800000u; /*  1.0f */
        malus_u[PT_WALKABLE]    = 0x00000000u; /*  0.0f */
        malus_u[PT_WATER]       = *ag_mw;
        malus_u[PT_LAVA]        = *ag_ml;
        malus_u[PT_DANGER_FIRE] = *ag_mf;
        malus_u[PT_DAMAGE_FIRE] = 0xBF800000u;
        malus_u[PT_FENCE]       = 0xBF800000u;
        malus_u[PT_TRAPDOOR]    = 0x00000000u;
        const v16f vmalus = (v16f)(*(const v16i *)malus_u);

        const int32_t sx = ag->sx, sy = ag->sy, sz = ag->sz;
        const int32_t gx = ag->gx, gy = ag->gy, gz = ag->gz;
        const v16f vgx = __builtin_convertvector(bc_i(&gx), v16f);
        const v16f vgy = __builtin_convertvector(bc_i(&gy), v16f);
        const v16f vgz = __builtin_convertvector(bc_i(&gz), v16f);

        const int32_t start_c = (sz * (int32_t)nx + sx) * (int32_t)ny + sy;
        const int32_t goal_c  = (gz * (int32_t)nx + gx) * (int32_t)ny + gy;

        int hsz = 0;
        S->g_bits[start_c] = 0u;
        /* Initial heuristic via pure integer Manhattan + hardware vfmadd231ps (0 x87!) */
        {
            const int32_t ax = sx > gx ? sx - gx : gx - sx;
            const int32_t ay = sy > gy ? sy - gy : gy - sy;
            const int32_t az = sz > gz ? sz - gz : gz - sz;
            const int32_t man = ax + ay + az;
            const v16f h0 = fmadd_hw_f(__builtin_convertvector(bc_i(&man), v16f), vhw, vzero);
            uint32_t hbuf[16] KV32_AL64;
            *(v16i *)hbuf = (v16i)h0;
            S->f_bits[start_c] = hbuf[0];
        }
        S->closed[start_c] = 1u;
        heap_push(S, &hsz, start_c);

        int32_t best_c = start_c;
        uint32_t best_h_bits = 0x7F800000u; /* +Inf FP32 bits for integer compare (0 x87!) */
        uint32_t expanded = 0;
        uint32_t reached = 0;
        const uint32_t max_exp = ag->max_expansions ? ag->max_expansions : 512u;

        int32_t  nidx_a[16] KV32_AL64;
        uint32_t ng_u[16] KV32_AL64, nf_u[16] KV32_AL64, nh_bits_a[16] KV32_AL64;

        while (hsz > 0 && expanded < max_exp) {
            const int32_t cur = heap_pop(S, &hsz);
            if (S->closed[cur] == 2u) continue;
            S->closed[cur] = 2u;
            expanded++;
            if (cur == goal_c) { reached = 1u; best_c = cur; break; }

            const int32_t cy = cur % (int32_t)ny;
            const int32_t tmp = cur / (int32_t)ny;
            const int32_t cx = tmp % (int32_t)nx;
            const int32_t cz = tmp / (int32_t)nx;

            /* Evaluate ALL 16 3D neighbor transitions simultaneously in ONE MVEX pass! */
            const v16i tx = bc_i(&cx) + vdx;
            const v16i ty = bc_i(&cy) + vdy;
            const v16i tz = bc_i(&cz) + vdz;

            kmask ok = k_and(k_and(k_not(k_lt_i(tx, izero)), k_lt_i(tx, vnx)),
                             k_and(k_and(k_not(k_lt_i(ty, izero)), k_lt_i(ty, vny)),
                                   k_and(k_not(k_lt_i(tz, izero)), k_lt_i(tz, vnz))));
            const v16i nidx = sel_i(ok, (tz * vnx + tx) * vny + ty, izero);

            /* Gather PathType + closed flags + current g_cost across all 16 neighbors */
            const v16i pt   = sel_i(ok, gather_u8(pt_grid, nidx), izero);
            const v16i cl   = sel_i(ok, gather_u8(S->closed, nidx), izero);
            const v16f mal  = perm_f(pt, vmalus);

            /* Passable iff malus >= 0.0f and not closed (cl != 2) */
            static const int32_t K2 = 2;
            ok = k_and(ok, k_and(k_le_f(vzero, mal), k_not(k_eq_i(cl, bc_i(&K2)))));
            if (!k_any(ok)) continue;

            const v16f cur_g = (v16f)bc_u(S->g_bits + cur);
            const v16f new_g = cur_g + vstep + mal;
            const v16f old_g = (v16f)gather_i((const int32_t *)S->g_bits, nidx);
            const kmask imp  = k_and(ok, k_lt_f(new_g, old_g));
            if (!k_any(imp)) continue;

            /* 16-lane Manhattan/Euclidean hybrid heuristic + f = g + h */
            const v16f dx = abs_f_p(__builtin_convertvector(tx, v16f) - vgx);
            const v16f dy = abs_f_p(__builtin_convertvector(ty, v16f) - vgy);
            const v16f dz = abs_f_p(__builtin_convertvector(tz, v16f) - vgz);
            const v16f h  = (dx + dy + dz) * vhw;
            const v16f nf = new_g + h;

            *(v16i *)nidx_a    = nidx;
            *(v16i *)ng_u      = (v16i)new_g;
            *(v16i *)nf_u      = (v16i)nf;
            *(v16i *)nh_bits_a = (v16i)h;

            uint32_t mask = (uint32_t)k_bits(imp);
            while (mask) {
                const int lane = __builtin_ctz(mask);
                mask &= mask - 1u;
                const int32_t nc = nidx_a[lane];
                S->g_bits[nc] = ng_u[lane];
                S->f_bits[nc] = nf_u[lane];
                S->parent[nc] = cur;
                S->closed[nc] = 1u;
                heap_push(S, &hsz, nc);
                if (nh_bits_a[lane] < best_h_bits) {
                    best_h_bits = nh_bits_a[lane];
                    best_c = nc;
                }
            }
        }

        /* Reconstruct compacted 3D waypoint chain from best_c -> start_c */
        uint32_t wp_cnt = 0;
        int32_t walk = best_c;
        while (walk >= 0 && wp_cnt < SIM_PATH_MAX_WP) {
            const int32_t wy = walk % (int32_t)ny;
            const int32_t t  = walk / (int32_t)ny;
            const int32_t wx = t % (int32_t)nx;
            const int32_t wz = t / (int32_t)nx;
            S->wp_tmp[wp_cnt++] = wx | (wy << 8) | (wz << 16);
            if (walk == start_c) break;
            walk = S->parent[walk];
        }
        const uint32_t emit = wp_cnt < ag->max_wp ? wp_cnt : ag->max_wp;
        if (out_wp_buf && (uint64_t)ag->out_wp_off + (uint64_t)emit * 4u <= out_wp_bytes) {
            int32_t *dst = (int32_t *)(out_wp_buf + ag->out_wp_off);
            for (uint32_t k = 0; k < emit; k++) dst[k] = S->wp_tmp[wp_cnt - 1u - k];
        }

        results[ai].reached = reached;
        results[ai].n_wp = emit;
        results[ai].expanded = expanded;
        *(uint32_t *)&results[ai].final_cost = S->g_bits[best_c];
    }
    return 0;
}
