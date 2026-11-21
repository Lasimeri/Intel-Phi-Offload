/* glue.c: flat entry points of the interp kernels for the Java gate (java.lang.foreign). Every function copies the
 * caller's floats into 64-byte aligned registers padded to a multiple of 16 (the padding filled with a marker the
 * kernel must overwrite or leave harmless), runs dp_check and the kernel from src/card/dp/interp.c, and copies the
 * n output floats back. A volume is nine ints: sx, sy, sz, x0, y0, z0, stepx, stepy, stepz. Returns 0, or a negative code. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "interp.h"

static void mkvol(struct dp_vol *v, const int32_t *a)
{
    memset(v, 0, sizeof *v);
    v->sx = a[0]; v->sy = a[1]; v->sz = a[2]; v->x0 = a[3]; v->y0 = a[4]; v->z0 = a[5];
    v->stepx = a[6]; v->stepy = a[7]; v->stepz = a[8];
    v->n = (uint32_t)((int64_t)a[0] * a[1] * a[2]);
    v->npad = (v->n + 15u) & ~15u;
}

static float *reg(const float *src, uint32_t n)
{
    uint32_t np = (n + 15u) & ~15u;
#ifdef EXACT
    float *r = aligned_alloc(64, (size_t)np * 4); /* no slack: AddressSanitizer sees any read or write past the padded register */
#else
    float *r = aligned_alloc(64, (size_t)np * 4 + 64);
#endif
    /* an input register has defined (zero) padding; an output register gets a marker the kernel must overwrite */
    for (uint32_t i = 0; i < np; i++) { uint32_t m = src ? 0u : 0x7FC0BEEFu; memcpy(&r[i], &m, 4); }
    if (src) memcpy(r, src, (size_t)n * 4);
    return r;
}

/* plan of the interpolation: out[0] = passthrough flag (1, 0, -1), out[1..10] = the corner volume (9 ints) and n */
int glue_cell_plan(const int32_t *vol, int cxz, int cy, int32_t *o)
{
    struct dp_vol v, c;
    mkvol(&v, vol);
    memset(&c, 0, sizeof c);
    int r = dp_interp_cell_plan(&v, cxz, cy, &c);
    o[0] = r;
    o[1] = c.sx; o[2] = c.sy; o[3] = c.sz; o[4] = c.x0; o[5] = c.y0; o[6] = c.z0; o[7] = c.stepx; o[8] = c.stepy; o[9] = c.stepz;
    return r;
}

/* cvol: the corner volume the game asked its input for (nine ints); cin: the input over it */
int glue_cell(const int32_t *vol, int cxz, int cy, float invxz, float invy, const int32_t *cvol, const float *cin, float *out)
{
    struct dp_vol v;
    struct dp_interp_cell p;
    mkvol(&v, vol);
    memset(&p, 0, sizeof p);
    p.cell_xz = cxz; p.cell_y = cy; p.inv_xz = invxz; p.inv_y = invy;
    mkvol(&p.corner, cvol);
    if (dp_interp_cell_check(&p, sizeof p)) return -2;
    float *ri = reg(cin, p.corner.n), *ro = reg(NULL, v.n);
    const float *ins[1] = { ri };
    dp_interp_cell(&v, &p, ins, ro);
    memcpy(out, ro, (size_t)v.n * 4);
    /* the padding lanes must be written by the kernel: report any that kept the marker */
    int stale = 0;
    for (uint32_t i = v.n; i < v.npad; i++) { uint32_t m; memcpy(&m, &ro[i], 4); stale += (m == 0x7FC0BEEFu); }
    free(ri); free(ro);
    return stale ? -3 : 0;
}

int glue_value(const int32_t *vol, int cxz, int cy, const float *in8, float *out)
{
    struct dp_vol v;
    mkvol(&v, vol);
    uint32_t n = v.n;
    size_t sz = sizeof(struct dp_interp_value) + 4u * (size_t)(cxz + cy);
    sz = (sz + 63u) & ~(size_t)63u;
    unsigned char *pb = aligned_alloc(64, sz);
    memset(pb, 0, sz);
    struct dp_interp_value *p = (struct dp_interp_value *)pb;
    p->cell_xz = cxz; p->cell_y = cy;
    p->off_frac_xz = (int32_t)sizeof *p;
    p->off_frac_y = (int32_t)(sizeof *p + 4u * (size_t)cxz);
    float *fx = (float *)(pb + p->off_frac_xz), *fy = (float *)(pb + p->off_frac_y);
    for (int m = 0; m < cxz; m++) fx[m] = (float)m / (float)cxz;
    for (int m = 0; m < cy; m++) fy[m] = (float)m / (float)cy;
    if (dp_interp_value_check(p, sz)) { free(pb); return -2; }
    float *ri[8];
    const float *ins[8];
    for (int k = 0; k < 8; k++) { ri[k] = reg(in8 + (size_t)k * n, n); ins[k] = ri[k]; }
    float *ro = reg(NULL, n);
    dp_interp_value(&v, p, ins, ro);
    memcpy(out, ro, (size_t)n * 4);
    for (int k = 0; k < 8; k++) free(ri[k]);
    free(ro); free(pb);
    return 0;
}

int glue_slice(const int32_t *vol, int mode, const float *in, int nin, float *out)
{
    struct dp_vol v;
    struct dp_interp_slice p;
    mkvol(&v, vol);
    memset(&p, 0, sizeof p);
    p.mode = mode;
    if (dp_interp_slice_check(&p, sizeof p)) return -2;
    float *ri = reg(in, (uint32_t)nin), *ro = reg(NULL, v.n);
    const float *ins[1] = { ri };
    dp_interp_slice(&v, &p, ins, ro);
    memcpy(out, ro, (size_t)v.n * 4);
    int stale = 0;
    for (uint32_t i = v.n; i < v.npad; i++) { uint32_t m; memcpy(&m, &ro[i], 4); stale += (m == 0x7FC0BEEFu); }
    free(ri); free(ro);
    return stale ? -3 : 0;
}

int glue_slice_vol(const int32_t *vol, int mode, int ca, int cb, int32_t *o)
{
    struct dp_vol v, s;
    mkvol(&v, vol);
    dp_interp_slice_vol(&v, mode, ca, cb, &s);
    o[0] = s.sx; o[1] = s.sy; o[2] = s.sz; o[3] = s.x0; o[4] = s.y0; o[5] = s.z0; o[6] = s.stepx; o[7] = s.stepy; o[8] = s.stepz;
    return 0;
}

int glue_gradient(const int32_t *vol, int mode, int axis, int from, int a, int b, float fromValue, float factor, float *out)
{
    struct dp_vol v;
    struct dp_interp_gradient p;
    mkvol(&v, vol);
    memset(&p, 0, sizeof p);
    p.mode = mode; p.axis = axis; p.from = from; p.a = a; p.b = b; p.from_value = fromValue; p.factor = factor;
    if (dp_interp_gradient_check(&p, sizeof p)) return -2;
    float *ro = reg(NULL, v.n);
    dp_interp_gradient(&v, &p, NULL, ro);
    memcpy(out, ro, (size_t)v.n * 4);
    int stale = 0;
    for (uint32_t i = v.n; i < v.npad; i++) { uint32_t m; memcpy(&m, &ro[i], 4); stale += (m == 0x7FC0BEEFu); }
    free(ro);
    return stale ? -3 : 0;
}

int glue_distance(const int32_t *vol, int x, int y, int z, int metric, float *out)
{
    struct dp_vol v;
    struct dp_interp_distance p;
    mkvol(&v, vol);
    p.x = x; p.y = y; p.z = z; p.metric = metric;
    if (dp_interp_distance_check(&p, sizeof p)) return -2;
    float *ro = reg(NULL, v.n);
    dp_interp_distance(&v, &p, NULL, ro);
    memcpy(out, ro, (size_t)v.n * 4);
    free(ro);
    return 0;
}

/* plan: o[0..8] = the levels volume, o[9..12] = the params (lower, ch, first level y, nlevels) */
int glue_top_plan(const int32_t *vol, int lower, int ch, int ytop, int32_t *o)
{
    struct dp_vol v, l;
    struct dp_interp_top p;
    mkvol(&v, vol);
    int r = dp_interp_top_plan(&v, lower, ch, ytop, &p, &l);
    if (r) return r;
    o[0] = l.sx; o[1] = l.sy; o[2] = l.sz; o[3] = l.x0; o[4] = l.y0; o[5] = l.z0; o[6] = l.stepx; o[7] = l.stepy; o[8] = l.stepz;
    o[9] = p.lower_bound; o[10] = p.cell_height; o[11] = p.first_level_y; o[12] = p.nlevels;
    return 0;
}

int glue_top(const int32_t *vol, const int32_t *pp, const float *upper, const float *dens, int ndens, float *out)
{
    struct dp_vol v;
    struct dp_interp_top p;
    mkvol(&v, vol);
    p.lower_bound = pp[0]; p.cell_height = pp[1]; p.first_level_y = pp[2]; p.nlevels = pp[3];
    if (dp_interp_top_check(&p, sizeof p)) return -2;
    float *ru = reg(upper, v.n), *rd = reg(dens, (uint32_t)ndens), *ro = reg(NULL, v.n);
    const float *ins[2] = { ru, rd };
    dp_interp_top(&v, &p, ins, ro);
    memcpy(out, ro, (size_t)v.n * 4);
    free(ru); free(rd); free(ro);
    return 0;
}

int glue_sqrt(const float *in, float *out, int n)
{
    uint32_t np = ((uint32_t)n + 15u) & ~15u;
    float *a = reg(in, (uint32_t)n), *b = reg(NULL, (uint32_t)n);
    dp_interp_sqrt_test(a, b, np);
    memcpy(out, b, (size_t)n * 4);
    free(a); free(b);
    return 0;
}
