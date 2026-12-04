/* worldstore.c: freestanding 12 GiB GDDR5 Resident World Program & Chunk Cache Store.
 * 0 x87, 0 FP64 (*pd), 16-lane MVEX vmovnrngoaps zero/copy. */
#include "worldstore.h"
#include "kncv32.h"
#include "dp/link.h"
#include "dp/flatten.h"

#ifdef KNCV_CARD
/* Raw Linux x86-64 syscalls (freestanding card worker has no libc!) */
static inline int64_t sys6(int64_t nr, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5, int64_t a6)
{
    int64_t ret;
    register int64_t r10 __asm__("r10") = a4;
    register int64_t r8  __asm__("r8")  = a5;
    register int64_t r9  __asm__("r9")  = a6;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
    return ret;
}

static void *ws_alloc_gddr(uint64_t bytes, uint64_t *actual_cap, uint32_t *is_huge)
{
    const uint64_t HUGE = 2097152ULL;
    uint64_t hbytes = (bytes + HUGE - 1ULL) & ~(HUGE - 1ULL);
    /* Try 2 MiB hugepages first (MAP_PRIVATE=2 | MAP_ANONYMOUS=0x20 | MAP_HUGETLB=0x40000) */
    int64_t p = sys6(9, 0, (int64_t)hbytes, 3, 0x40022, -1, 0);
    if ((uint64_t)p <= (uint64_t)-4096LL) {
        *actual_cap = hbytes;
        *is_huge = 1u;
        return (void *)p;
    }
    uint64_t pbytes = (bytes + 4095ULL) & ~4095ULL;
    p = sys6(9, 0, (int64_t)pbytes, 3, 0x22, -1, 0);
    if ((uint64_t)p <= (uint64_t)-4096LL) {
        *actual_cap = pbytes;
        *is_huge = 0u;
        return (void *)p;
    }
    *actual_cap = 0;
    *is_huge = 0u;
    return 0;
}

static void ws_free_gddr(void *p, uint64_t cap)
{
    if (p && cap) (void)sys6(11, (int64_t)(uintptr_t)p, (int64_t)cap, 0, 0, 0, 0);
}
#else
#include <stdlib.h>
static void *ws_alloc_gddr(uint64_t bytes, uint64_t *actual_cap, uint32_t *is_huge)
{
    uint64_t cap = (bytes + 4095ULL) & ~4095ULL;
    void *p = 0;
    if (posix_memalign(&p, 64, (size_t)cap) != 0) { *actual_cap = 0; *is_huge = 0; return 0; }
    *actual_cap = cap;
    *is_huge = 0u;
    return p;
}
static void ws_free_gddr(void *p, uint64_t cap) { (void)cap; free(p); }
#endif

void *ws_alloc_gddr_public(uint64_t bytes, uint64_t *actual_cap, uint32_t *is_huge)
{
    return ws_alloc_gddr(bytes, actual_cap, is_huge);
}

/* ================================================================ 16-LANE MVEX ZERO & COPY */
void ws_zero_mvex(void *dst, uint64_t bytes)
{
    static const float KF_Z = 0.0f;
    v16f z = bc_f(&KF_Z);
    float *p = (float *)dst;
    uint64_t n16 = bytes >> 6; /* 64 bytes = 16 float32 lanes */
    for (uint64_t i = 0; i < n16; i++) {
        st_f32_nrngo(p + i * 16u, z);
    }
    kv32_fence();
}

void ws_copy_mvex(void *dst, const void *src, uint64_t bytes)
{
    const uint64_t n16 = bytes >> 6;
    const float *s = (const float *)src;
    float *d = (float *)dst;
    for (uint64_t i = 0; i < n16; i++) {
        v16f v = *(const v16f *)(s + i * 16u);
        st_f32_nrngo(d + i * 16u, v);
    }
    uint64_t rem = bytes & 63u;
    if (rem) {
        uint8_t *db = (uint8_t *)dst + (n16 << 6);
        const uint8_t *sb = (const uint8_t *)src + (n16 << 6);
        for (uint64_t i = 0; i < rem; i++) db[i] = sb[i];
    }
    kv32_fence();
}

static uint64_t fnv1a_bytes(const uint8_t *p, uint64_t len)
{
    uint64_t h = 14695981039346656037ULL;
    for (uint64_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* ================================================================ RESIDENT PROGRAM STORE */
struct ws_arena_entry {
    int32_t sx, sy, sz, stepx, stepy, stepz;
    uint32_t ax, ay, az;
    int64_t arena;
};

struct ws_prog_slot {
    uint8_t *data;
    uint64_t cap;
    uint32_t len;
    uint32_t gen_id;
    uint32_t flags;
    uint32_t huge;
    uint64_t fnv1a64;
    uint32_t nmemo;
    struct ws_arena_entry memo[WS_ARENA_MEMO];
};

static struct ws_prog_slot g_slots[WS_MAX_SLOTS];
static uint64_t g_prog_bytes = 0;
static uint32_t g_prog_used = 0;

/* ================================================================ 12 GiB CHUNK SLAB CACHE */
#define WS_CACHE_BUCKETS 65536u /* power of 2; holds full 96-VD (37,249 chunks) with < 60% load */

struct ws_chunk_tag {
    int32_t dim;
    int32_t cx;
    int32_t cz;
    uint32_t used;
};

static uint8_t *g_cache_mem = 0;
static uint64_t g_cache_cap = 0;
static uint32_t g_cache_huge = 0;
static uint32_t g_cache_stride = 0;
static uint32_t g_cache_nslabs = 0;
static uint64_t g_cache_used = 0;
static uint64_t g_cache_hits = 0;
static uint64_t g_cache_misses = 0;
static struct ws_chunk_tag g_cache_tags[WS_CACHE_BUCKETS] KV32_AL64;

struct mc_pmu_stats g_mc_pmu KV32_AL64;

static inline uint32_t chunk_hash(int32_t dim, int32_t cx, int32_t cz)
{
    uint32_t h = (uint32_t)cx * 374761393u + (uint32_t)cz * 668265263u + (uint32_t)dim * 2147483647u;
    h ^= h >> 13;
    h *= 1274126177u;
    return h ^ (h >> 16);
}

/* 8-way set-associative lock-free GDDR5 chunk slab cache:
 * Eliminates direct-mapped birthday-paradox conflict thrashing across 37,249+ chunks at 96-VD.
 * Tag state encoding in t->used: 0 = empty, 1 = busy/claiming, 2 = valid/ready. */
#define WS_CACHE_WAYS 8u

uint8_t *ws_chunk_find(int32_t dim, int32_t cx, int32_t cz)
{
    if (!g_cache_mem || g_cache_nslabs < WS_CACHE_WAYS) {
        __atomic_fetch_add(&g_cache_misses, 1ULL, __ATOMIC_RELAXED);
        return 0;
    }
    const uint32_t nsets = g_cache_nslabs / WS_CACHE_WAYS;
    const uint32_t base = (chunk_hash(dim, cx, cz) % nsets) * WS_CACHE_WAYS;
    for (uint32_t w = 0; w < WS_CACHE_WAYS; w++) {
        const struct ws_chunk_tag *t = &g_cache_tags[base + w];
        const uint32_t u = __atomic_load_n(&t->used, __ATOMIC_ACQUIRE);
        if (u == 2u && t->dim == dim && t->cx == cx && t->cz == cz) {
            __atomic_fetch_add(&g_cache_hits, 1ULL, __ATOMIC_RELAXED);
            return g_cache_mem + (uint64_t)(base + w) * (uint64_t)g_cache_stride;
        }
    }
    __atomic_fetch_add(&g_cache_misses, 1ULL, __ATOMIC_RELAXED);
    return 0;
}

uint8_t *ws_chunk_alloc(int32_t dim, int32_t cx, int32_t cz)
{
    if (!g_cache_mem || g_cache_nslabs < WS_CACHE_WAYS) return 0;
    const uint32_t nsets = g_cache_nslabs / WS_CACHE_WAYS;
    const uint32_t h = chunk_hash(dim, cx, cz);
    const uint32_t base = (h % nsets) * WS_CACHE_WAYS;
    /* Pass 1: reuse existing matching slot if present */
    for (uint32_t w = 0; w < WS_CACHE_WAYS; w++) {
        struct ws_chunk_tag *t = &g_cache_tags[base + w];
        if (__atomic_load_n(&t->used, __ATOMIC_ACQUIRE) == 2u &&
            t->dim == dim && t->cx == cx && t->cz == cz) {
            return g_cache_mem + (uint64_t)(base + w) * (uint64_t)g_cache_stride;
        }
    }
    /* Pass 2: atomically claim first empty way (0 -> 1) */
    for (uint32_t w = 0; w < WS_CACHE_WAYS; w++) {
        struct ws_chunk_tag *t = &g_cache_tags[base + w];
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&t->used, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            t->dim = dim; t->cx = cx; t->cz = cz;
            __atomic_store_n(&t->used, 2u, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_cache_used, 1ULL, __ATOMIC_RELAXED);
            return g_cache_mem + (uint64_t)(base + w) * (uint64_t)g_cache_stride;
        }
    }
    /* Pass 3: set full -> evict pseudo-random way atomically (2 -> 1 -> 2) */
    const uint32_t vw = (h >> 16) & (WS_CACHE_WAYS - 1u);
    struct ws_chunk_tag *t = &g_cache_tags[base + vw];
    uint32_t exp = 2u;
    while (!__atomic_compare_exchange_n(&t->used, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        exp = 2u;
    }
    t->dim = dim; t->cx = cx; t->cz = cz;
    __atomic_store_n(&t->used, 2u, __ATOMIC_RELEASE);
    return g_cache_mem + (uint64_t)(base + vw) * (uint64_t)g_cache_stride;
}

uint32_t ws_chunk_stride(void)
{
    return g_cache_stride;
}

const uint8_t *ws_get_prog(uint32_t slot_id, uint32_t gen_id, uint32_t *out_len)
{
    if (slot_id >= WS_MAX_SLOTS) return 0;
    const struct ws_prog_slot *s = &g_slots[slot_id];
    if (!s->data || s->len == 0 || s->gen_id != gen_id) return 0;
    if (out_len) *out_len = s->len;
    return s->data;
}

const uint8_t *ws_get_prog_any(uint32_t slot_id, uint32_t *out_len, uint32_t *out_gen)
{
    if (slot_id >= WS_MAX_SLOTS) return 0;
    const struct ws_prog_slot *s = &g_slots[slot_id];
    if (!s->data || s->len == 0) return 0;
    if (out_len) *out_len = s->len;
    if (out_gen) *out_gen = s->gen_id;
    return s->data;
}

const uint8_t *ws_get_dp_prog(uint32_t slot_id, uint32_t gen_id, uint32_t *out_len)
{
    if (slot_id >= WS_MAX_SLOTS) return 0;
    const struct ws_prog_slot *s = &g_slots[slot_id];
    if (!s->data || s->len == 0 || s->gen_id != gen_id || !(s->flags & WS_F_DP_PROG)) return 0;
    if (out_len) *out_len = s->len;
    return s->data;
}

int64_t ws_arena_get(uint32_t slot_id, uint32_t gen_id, int32_t sx, int32_t sy, int32_t sz,
                     int32_t stepx, int32_t stepy, int32_t stepz, uint32_t ax, uint32_t ay, uint32_t az)
{
    if (slot_id >= WS_MAX_SLOTS) return -1;
    const struct ws_prog_slot *s = &g_slots[slot_id];
    if (!s->data || s->gen_id != gen_id) return -1;
    for (uint32_t i = 0; i < s->nmemo; i++) {
        const struct ws_arena_entry *e = &s->memo[i];
        if (e->sx == sx && e->sy == sy && e->sz == sz && e->stepx == stepx && e->stepy == stepy &&
            e->stepz == stepz && e->ax == ax && e->ay == ay && e->az == az) {
            return e->arena;
        }
    }
    return -1;
}

void ws_arena_put(uint32_t slot_id, uint32_t gen_id, int32_t sx, int32_t sy, int32_t sz,
                  int32_t stepx, int32_t stepy, int32_t stepz, uint32_t ax, uint32_t ay, uint32_t az, int64_t arena)
{
    if (slot_id >= WS_MAX_SLOTS) return;
    struct ws_prog_slot *s = &g_slots[slot_id];
    if (!s->data || s->gen_id != gen_id || s->nmemo >= WS_ARENA_MEMO) return;
    s->memo[s->nmemo++] = (struct ws_arena_entry){ sx, sy, sz, stepx, stepy, stepz, ax, ay, az, arena };
}

void ws_pmu_record(uint64_t vpu_inst_delta, uint64_t vpu_elem_delta, uint64_t jobs_delta, uint64_t res_hits_delta)
{
    __atomic_fetch_add(&g_mc_pmu.vpu_inst, vpu_inst_delta, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_mc_pmu.vpu_elem, vpu_elem_delta, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_mc_pmu.jobs_done, jobs_delta, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_mc_pmu.resident_hits, res_hits_delta, __ATOMIC_RELAXED);
}

void ws_pmu_note_ring(void)
{
    __atomic_fetch_add(&g_mc_pmu.ring_completed, 1ULL, __ATOMIC_RELAXED);
}

void ws_pmu_snapshot(void *dst64)
{
    g_mc_pmu.gddr_prog_bytes = g_prog_bytes;
    g_mc_pmu.gddr_cache_bytes = g_cache_cap;
    const v16i v = *(const v16i *)&g_mc_pmu;
    *(v16i *)dst64 = v;
}

static void fill_reply_stats(struct ws_reply *rep)
{
    rep->prog_slots_used = g_prog_used;
    rep->prog_bytes = g_prog_bytes;
    rep->cache_cap_bytes = g_cache_cap;
    rep->cache_chunks_cap = g_cache_nslabs;
    rep->cache_chunks_used = g_cache_used;
    rep->cache_hits = g_cache_hits;
    rep->cache_misses = g_cache_misses;
    rep->resident_prog_hits = g_mc_pmu.resident_hits;
    rep->pmu_vpu_inst = g_mc_pmu.vpu_inst;
    rep->pmu_vpu_elem = g_mc_pmu.vpu_elem;
}

int ws_handle(const uint8_t *req_buf, uint64_t req_len, uint8_t *out_buf, uint64_t out_len)
{
    if (!req_buf || req_len < sizeof(struct ws_req) || !out_buf || out_len < sizeof(struct ws_reply)) return -1;
    ws_zero_mvex(out_buf, sizeof(struct ws_reply));
    struct ws_reply *rep = (struct ws_reply *)out_buf;
    const struct ws_req *rq = (const struct ws_req *)req_buf;
    if (rq->magic != WS_MAGIC || rq->version != WS_VERSION) {
        rep->status = -1;
        return -1;
    }
    rep->op = rq->op;
    rep->slot_id = rq->slot_id;
    rep->gen_id = rq->gen_id;

    if (rq->op == WS_OP_PUT_PROG) {
        if (rq->slot_id >= WS_MAX_SLOTS || rq->payload_len == 0 || (rq->payload_len & 63u) != 0) {
            rep->status = -2;
            return -1;
        }
        if ((uint64_t)sizeof(struct ws_req) + (uint64_t)rq->payload_len > req_len) {
            rep->status = -3;
            return -1;
        }
        const uint8_t *payload = req_buf + sizeof(struct ws_req);
        if (rq->flags & WS_F_DP_PROG) {
            if (dp_program_check_kernels(payload, rq->payload_len, dp_link_checks) != 0) {
                rep->status = -4;
                return -1;
            }
        }
        struct ws_prog_slot *s = &g_slots[rq->slot_id];
        if (!s->data || s->cap < rq->payload_len) {
            if (s->data) {
                g_prog_bytes -= s->cap;
                ws_free_gddr(s->data, s->cap);
                s->data = 0;
                s->cap = 0;
            } else {
                g_prog_used++;
            }
            uint64_t cap = 0;
            uint32_t huge = 0;
            void *mem = ws_alloc_gddr(rq->payload_len, &cap, &huge);
            if (!mem) {
                g_prog_used--;
                rep->status = -5;
                return -1;
            }
            s->data = (uint8_t *)mem;
            s->cap = cap;
            s->huge = huge;
            g_prog_bytes += cap;
        }
        ws_copy_mvex(s->data, payload, rq->payload_len);
        s->len = rq->payload_len;
        s->gen_id = rq->gen_id;
        s->flags = rq->flags;
        s->nmemo = 0;
        s->fnv1a64 = fnv1a_bytes(s->data, s->len);
        rep->status = 0;
        rep->huge_backed = s->huge;
        rep->fnv1a64 = s->fnv1a64;
        fill_reply_stats(rep);
        return 0;
    }

    if (rq->op == WS_OP_INIT_CACHE) {
        if (rq->max_mb == 0 || rq->max_mb > WS_MAX_CACHE_MB || rq->chunk_bytes < 64u || (rq->chunk_bytes & 63u) != 0) {
            rep->status = -2;
            return -1;
        }
        uint64_t want = (uint64_t)rq->max_mb * 1048576ULL;
        uint64_t nslabs = want / (uint64_t)rq->chunk_bytes;
        if (nslabs == 0) { rep->status = -2; return -1; }
        if (nslabs > WS_CACHE_BUCKETS) {
            nslabs = WS_CACHE_BUCKETS;
            want = nslabs * (uint64_t)rq->chunk_bytes;
        }
        if (g_cache_mem) {
            ws_free_gddr(g_cache_mem, g_cache_cap);
            g_cache_mem = 0; g_cache_cap = 0; g_cache_nslabs = 0; g_cache_used = 0;
        }
        uint64_t cap = 0;
        uint32_t huge = 0;
        void *mem = ws_alloc_gddr(want, &cap, &huge);
        if (!mem) { rep->status = -5; return -1; }
        g_cache_mem = (uint8_t *)mem;
        g_cache_cap = cap;
        g_cache_huge = huge;
        g_cache_stride = rq->chunk_bytes;
        g_cache_nslabs = (uint32_t)nslabs;
        g_cache_used = 0;
        g_cache_hits = 0;
        g_cache_misses = 0;
        ws_zero_mvex(g_cache_tags, sizeof(g_cache_tags));
        rep->status = 0;
        rep->huge_backed = huge;
        fill_reply_stats(rep);
        return 0;
    }

    if (rq->op == WS_OP_QUERY) {
        rep->status = 0;
        rep->huge_backed = g_cache_huge;
        fill_reply_stats(rep);
        return 0;
    }

    if (rq->op == WS_OP_CLEAR) {
        for (uint32_t i = 0; i < WS_MAX_SLOTS; i++) {
            if (g_slots[i].data) {
                ws_free_gddr(g_slots[i].data, g_slots[i].cap);
                g_slots[i].data = 0; g_slots[i].cap = 0; g_slots[i].len = 0; g_slots[i].nmemo = 0;
            }
        }
        g_prog_bytes = 0;
        g_prog_used = 0;
        if ((rq->flags & 1u) && g_cache_mem) {
            ws_free_gddr(g_cache_mem, g_cache_cap);
            g_cache_mem = 0; g_cache_cap = 0; g_cache_nslabs = 0; g_cache_used = 0;
        }
        rep->status = 0;
        fill_reply_stats(rep);
        return 0;
    }

    rep->status = -6;
    return -1;
}
