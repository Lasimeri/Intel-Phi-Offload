/* gfx_world.c: Persistent 269 MiB 2 MiB-Hugepage GDDR5 Toroidal 3D Chunk-Section Ring
 * (32 x 16 x 32 sections = 512 x 256 x 512 blocks!) for Xeon Phi 7120A Partition 1.
 *
 * Indexed with zero modulo and zero hash probes during 16-ray lockstep DDA:
 *   sec_slot = ((sz & 31) << 9) | ((sx & 31) << 4) | (sy & 15)
 *   vox_idx  = (sec_slot << 12) | (lz << 8) | (lx << 4) | ly   (packed u32: mat:12|blk:4|sky:4|tint:8|flg:4)
 *
 * 100% freestanding integer + 512-bit MVEX streaming stores (0 x87, 0 FP64, 0 libc). */
#include "gfx_mvex.h"
#include "worldstore.h"

static struct gfx_world_ring g_ring;
static uint32_t g_ring_init_lock = 0;

/* Allocate the 269 MiB GDDR5 toroidal world ring once on first GFX_OP_WORLD_DELTA. */
static int gfx_world_ensure_init(void)
{
    if (__atomic_load_n(&g_ring.ready, __ATOMIC_ACQUIRE) == 1) return 0;

    uint32_t exp = 0u;
    if (__atomic_compare_exchange_n(&g_ring_init_lock, &exp, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (g_ring.ready == 0) {
            const uint64_t b_hdr   = ((uint64_t)GFX_RING_SECS * sizeof(struct gfx_sec_hdr) + 63ULL) & ~63ULL;
            const uint64_t b_tag   = ((uint64_t)GFX_RING_SECS * 4ULL + 63ULL) & ~63ULL;
            const uint64_t b_socc  = ((uint64_t)GFX_RING_SECS * 2ULL * 4ULL + 63ULL) & ~63ULL;
            const uint64_t b_bocc  = ((uint64_t)GFX_RING_SECS * 128ULL * 4ULL + 63ULL) & ~63ULL;
            const uint64_t b_lod4  = ((uint64_t)GFX_RING_SECS * 64ULL * 4ULL + 63ULL) & ~63ULL;
            const uint64_t b_vox   = ((uint64_t)GFX_RING_SECS * 4096ULL * 4ULL + 63ULL) & ~63ULL;
            const uint64_t total_b = b_hdr + b_tag + b_socc + b_bocc + b_lod4 + b_vox;

            uint64_t cap = 0;
            uint32_t huge = 0;
            uint8_t *mem = (uint8_t *)ws_alloc_gddr_public(total_b, &cap, &huge);
            if (!mem) {
                __atomic_store_n(&g_ring_init_lock, 0u, __ATOMIC_RELEASE);
                return -1;
            }
            ws_zero_mvex(mem, b_hdr + b_tag + b_socc + b_bocc + b_lod4);

            uint64_t off = 0;
            g_ring.hdr       = (struct gfx_sec_hdr *)(mem + off); off += b_hdr;
            g_ring.tag       = (uint32_t *)(mem + off);           off += b_tag;
            g_ring.sec_occ   = (uint32_t *)(mem + off);           off += b_socc;
            g_ring.brick_occ = (uint32_t *)(mem + off);           off += b_bocc;
            g_ring.lod4      = (uint32_t *)(mem + off);           off += b_lod4;
            g_ring.vox       = (uint32_t *)(mem + off);
            g_ring.huge_backed = huge;
            g_ring.active_sections = 0;
            __atomic_store_n(&g_ring.ready, 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&g_ring_init_lock, 0u, __ATOMIC_RELEASE);
        return 0;
    }

    while (__atomic_load_n(&g_ring.ready, __ATOMIC_ACQUIRE) == 0) {
        if (__atomic_load_n(&g_ring_init_lock, __ATOMIC_ACQUIRE) == 0 &&
            __atomic_load_n(&g_ring.ready, __ATOMIC_ACQUIRE) == 0) {
            return -1;
        }
        __asm__ __volatile__("" ::: "memory");
    }
    return 0;
}

const struct gfx_world_ring *gfx_world_get(void)
{
    if (__atomic_load_n(&g_ring.ready, __ATOMIC_ACQUIRE) != 1) return 0;
    return &g_ring;
}

int gfx_world_check(const struct gfx_head *h, const uint8_t *base)
{
    if (h->total_bytes < sizeof(struct gfx_head) + sizeof(struct gfx_world_delta_hdr)) return -1;
    const struct gfx_world_delta_hdr *dh = (const struct gfx_world_delta_hdr *)(base + sizeof(struct gfx_head));
    if (dh->n_sections > 4096u) return -1;
    const uint64_t hdrs_end = sizeof(struct gfx_head) + sizeof(struct gfx_world_delta_hdr)
                            + (uint64_t)dh->n_sections * sizeof(struct gfx_sec_delta_entry);
    if (hdrs_end > h->total_bytes) return -1;
    const struct gfx_sec_delta_entry *ents =
        (const struct gfx_sec_delta_entry *)(base + sizeof(struct gfx_head) + sizeof(struct gfx_world_delta_hdr));
    for (uint32_t i = 0; i < dh->n_sections; i++) {
        if (!ents[i].is_air) {
            if ((ents[i].payload_off & 63u) != 0u) return -1;
            if ((uint64_t)ents[i].payload_off + 16384ULL > h->total_bytes) return -1;
        }
    }
    if (h->out_bytes < sizeof(struct gfx_out_hdr)) return -1;
    return 0;
}

static inline uint32_t ring_slot_of(int32_t cx, int32_t sy, int32_t cz)
{
    return ((((uint32_t)cz) & 31u) << 9) | ((((uint32_t)cx) & 31u) << 4) | (((uint32_t)sy) & 15u);
}

static uint32_t g_wbar_gen = 0;
static uint32_t g_wbar_cnt = 0;

static inline void world_barrier(int nslices)
{
    uint32_t my_gen = __atomic_load_n(&g_wbar_gen, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&g_wbar_cnt, 1u, __ATOMIC_ACQ_REL) == (uint32_t)nslices) {
        __atomic_store_n(&g_wbar_cnt, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_wbar_gen, my_gen + 1u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_wbar_gen, __ATOMIC_ACQUIRE) == my_gen) {
            __asm__ __volatile__("" ::: "memory");
        }
    }
}

void gfx_world_delta_slice(const struct gfx_head *h, const uint8_t *base, uint8_t *out, int slice, int nslices)
{
    (void)h;
    if (gfx_world_ensure_init() != 0) {
        if (slice == 0) {
            struct gfx_out_hdr *oh = (struct gfx_out_hdr *)out;
            oh->status = 0xFFFFFFFDu;
        }
        return;
    }

    const struct gfx_world_delta_hdr *dh = (const struct gfx_world_delta_hdr *)(base + sizeof(struct gfx_head));
    const struct gfx_sec_delta_entry *ents =
        (const struct gfx_sec_delta_entry *)(base + sizeof(struct gfx_head) + sizeof(struct gfx_world_delta_hdr));

    /* Optional parallel full-ring clear on dimension change / world reload */
    if (dh->clear_all || g_ring.dim_id != dh->dim_id) {
        for (uint32_t s = (uint32_t)slice; s < GFX_RING_SECS; s += (uint32_t)nslices) {
            g_ring.hdr[s].flags = 0u;
            g_ring.tag[s] = 0u;
            g_ring.sec_occ[s * 2u + 0u] = 0u;
            g_ring.sec_occ[s * 2u + 1u] = 0u;
        }
        if (slice == 0) {
            g_ring.dim_id = dh->dim_id;
            g_ring.active_sections = 0u;
        }
        world_barrier(nslices);
    }

    /* Process all dirty 16x16x16 sections in parallel across all 118 MVEX pool threads! */
    const uint32_t nsec = dh->n_sections;
    for (uint32_t i = (uint32_t)slice; i < nsec; i += (uint32_t)nslices) {
        const struct gfx_sec_delta_entry *e = &ents[i];
        const uint32_t slot = ring_slot_of(e->cx, e->sy, e->cz);

        if (e->is_air) {
            g_ring.sec_occ[slot * 2u + 0u] = 0u;
            g_ring.sec_occ[slot * 2u + 1u] = 0u;
            g_ring.hdr[slot].cx = e->cx;
            g_ring.hdr[slot].sy = e->sy;
            g_ring.hdr[slot].cz = e->cz;
            __atomic_store_n(&g_ring.tag[slot], GFX_SEC_TAG(e->cx, e->sy, e->cz, 1u), __ATOMIC_RELEASE);
            __atomic_store_n(&g_ring.hdr[slot].flags, 1u, __ATOMIC_RELEASE); /* valid, empty */
            continue;
        }

        const uint32_t *src = (const uint32_t *)(base + e->payload_off);
        uint32_t *dst = g_ring.vox + ((uint64_t)slot << 12);

        /* 16-lane MVEX non-temporal copy of all 4096 packed u32 voxels (16 KiB = 256 ZMM stores) */
        for (uint32_t k = 0; k < 4096u; k += 16u) {
            const v16f v = *(const v16f *)(src + k);
            st_f32_nrngo((float *)(dst + k), v);
        }

        /* Build exact 4x4x4 brick occupancy bitmasks (brick_occ[128]), section brick mask (sec_occ[2]),
         * and 4x4x4 far-field LOD representative voxel (lod4[64])!
         * Local voxel index convention: (lz << 8) | (lx << 4) | ly
         * Brick index: (bz << 4) | (bx << 2) | by   where bx=lx>>2, by=ly>>2, bz=lz>>2 (0..63) */
        uint32_t socc0 = 0u, socc1 = 0u;
        uint32_t sec_flags = 1u; /* valid */
        uint32_t *bocc_dst = g_ring.brick_occ + ((uint64_t)slot << 7);
        uint32_t *lod4_dst = g_ring.lod4 + ((uint64_t)slot << 6);

        for (uint32_t bz = 0; bz < 4u; bz++) {
            for (uint32_t bx = 0; bx < 4u; bx++) {
                for (uint32_t by = 0; by < 4u; by++) {
                    const uint32_t bid = (bz << 4) | (bx << 2) | by;
                    uint32_t b0 = 0u, b1 = 0u;
                    uint32_t rep_vox = 0u;
                    uint32_t solid_cnt = 0u;

                    for (uint32_t dz = 0; dz < 4u; dz++) {
                        const uint32_t lz = (bz << 2) | dz;
                        for (uint32_t dx = 0; dx < 4u; dx++) {
                            const uint32_t lx = (bx << 2) | dx;
                            const uint32_t base_idx = (lz << 8) | (lx << 4) | (by << 2);
                            for (uint32_t dy = 0; dy < 4u; dy++) {
                                const uint32_t v = src[base_idx | dy];
                                const uint32_t mat = v & 0xFFFu;
                                if (mat != 0u) {
                                    const uint32_t bit = (dz << 4) | (dx << 2) | dy;
                                    if (bit < 32u) b0 |= (1u << bit);
                                    else           b1 |= (1u << (bit - 32u));
                                    if (v & (1u << 28)) sec_flags |= 4u; /* has_water */
                                    solid_cnt++;
                                    /* Prefer top-most solid voxel as the 4x4x4 far LOD representative */
                                    rep_vox = v;
                                }
                            }
                        }
                    }

                    bocc_dst[bid * 2u + 0u] = b0;
                    bocc_dst[bid * 2u + 1u] = b1;
                    lod4_dst[bid] = (solid_cnt >= 4u) ? rep_vox : ((solid_cnt > 0u) ? rep_vox : 0u);
                    if ((b0 | b1) != 0u) {
                        sec_flags |= 2u; /* non_empty */
                        if (bid < 32u) socc0 |= (1u << bid);
                        else           socc1 |= (1u << (bid - 32u));
                    }
                }
            }
        }

        g_ring.sec_occ[slot * 2u + 0u] = socc0;
        g_ring.sec_occ[slot * 2u + 1u] = socc1;
        g_ring.hdr[slot].cx = e->cx;
        g_ring.hdr[slot].sy = e->sy;
        g_ring.hdr[slot].cz = e->cz;
        __atomic_store_n(&g_ring.tag[slot], GFX_SEC_TAG(e->cx, e->sy, e->cz, sec_flags), __ATOMIC_RELEASE);
        __atomic_store_n(&g_ring.hdr[slot].flags, sec_flags, __ATOMIC_RELEASE);
    }

    kv32_fence();
    world_barrier(nslices);

    if (slice == 0) {
        uint32_t act = 0u;
        for (uint32_t s = 0; s < GFX_RING_SECS; s++) {
            if ((g_ring.hdr[s].flags & 3u) == 3u) act++;
        }
        g_ring.active_sections = act;
        struct gfx_out_hdr *oh = (struct gfx_out_hdr *)out;
        uint32_t *w = (uint32_t *)oh;
        for (int k = 0; k < 16; k++) w[k] = 0u;
        oh->status = 0u;
        oh->op = GFX_OP_WORLD_DELTA;
        oh->tris_visible = nsec;
        oh->ring_sections = act;
    }
}
