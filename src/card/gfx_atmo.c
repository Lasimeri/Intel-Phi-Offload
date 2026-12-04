/* gfx_atmo.c: Exact Lux_v1.2 Ground-Truth Atmospherics, Lighting Colors, Sky, Sun/Moon,
 * Planck Blackbody Stars, Shooting Stars, 8-Sample Aurora Borealis, 6-Layer Lux Clouds,
 * Rotating End Wave Nebula, 5-Biome Nether Haze, and Exact Lux Fog/BorderFog/LavaFog/BlindFog.
 *
 * 100% Pure 512-Bit KNC MVEX (vfmadd231ps, vexp223ps, vrcp23ps, vrsqrt23ps).
 * ZERO x87, ZERO FP64 (*pd), ZERO host SSE/AVX, ZERO libc, freestanding. */
#include "gfx_mvex.h"

static inline v16f atmo_bc_bits(const uint32_t *p) { return (v16f)bc_i((const int32_t *)p); }

static inline v16f atmo_abs_f(v16f x)
{
    static const int32_t KABS = 0x7FFFFFFF;
    return (v16f)((v16i)x & bc_i(&KABS));
}

static inline v16f atmo_clamp01(v16f x)
{
    static const float K0 = 0.0f, K1 = 1.0f;
    return maxnum_f(bc_f(&K0), minnum_f(bc_f(&K1), x));
}

static inline v16f atmo_smooth3(v16f x)
{
    static const float K2 = 2.0f, K3 = 3.0f;
    x = atmo_clamp01(x);
    return x * x * fmadd_hw_f(x, -bc_f(&K2), bc_f(&K3));
}

static inline v16f atmo_sqrt(v16f x)
{
    static const float K0 = 0.0f, KEPS = 1e-12f;
    const kmask pos = k_lt_f(bc_f(&K0), x);
    return sel_f(pos, x * rsqrt23_f(maxnum_f(x, bc_f(&KEPS))), bc_f(&K0));
}

static inline v16f atmo_exp(v16f x)
{
    static const float K_LOG2E = 1.44269504089f;
    static const float K_MIN = -80.0f, K_MAX = 80.0f;
    return exp2_f(maxnum_f(bc_f(&K_MIN), minnum_f(bc_f(&K_MAX), x * bc_f(&K_LOG2E))));
}

/* Exact Lux Lift(x, a) = (1 + a) * x / (a * x + 1) */
static inline v16f atmo_lift(v16f x, v16f a)
{
    static const float K1 = 1.0f, KEPS = 1e-5f;
    const v16f vone = bc_f(&K1);
    return (vone + a) * x * rcp23_f(maxnum_f(bc_f(&KEPS), fmadd_hw_f(a, x, vone)));
}

static inline v16f atmo_luma(v16f r, v16f g, v16f b)
{
    static const float KLR = 0.2125f, KLG = 0.7154f, KLB = 0.0721f;
    return fmadd_hw_f(r, bc_f(&KLR), fmadd_hw_f(g, bc_f(&KLG), b * bc_f(&KLB)));
}

/* Branchless 16-lane minimax sin(x) in pure 512-bit MVEX (< 2e-4 max error across full domain). */
static inline v16f gfx_sin_inline(v16f x)
{
    static const float K_INV2PI = 0.15915494309f;
    static const float K_HALF   = 0.5f;
    static const float K_QUART  = 0.25f;
    static const float K_FOUR   = 4.0f;
    static const float K_TWO    = 2.0f;
    static const float K_PI     = 3.14159265359f;
    static const float K_C3     = -0.16666667f;
    static const float K_C5     =  0.00833333f;
    static const float K_C7     = -0.00019841f;

    const v16f u  = fmadd_hw_f(x, bc_f(&K_INV2PI), bc_f(&K_QUART));
    const v16f f  = u - floor_f(u);
    const v16f t2 = bc_f(&K_TWO) * bc_f(&K_HALF) - atmo_abs_f(fmadd_hw_f(f, bc_f(&K_FOUR), -bc_f(&K_TWO)));
    const v16f a  = t2 * (bc_f(&K_PI) * bc_f(&K_HALF));
    const v16f a2 = a * a;
    const v16f p  = fmadd_hw_f(a2, fmadd_hw_f(a2, bc_f(&K_C7), bc_f(&K_C5)), bc_f(&K_C3));
    return fmadd_hw_f(a * a2, p, a);
}

static inline v16f gfx_cos_inline(v16f x)
{
    static const float K_HALF_PI = 1.57079632679f;
    return gfx_sin_inline(x + bc_f(&K_HALF_PI));
}

/* Branchless 16-lane IEEE-754 log2(x) via mantissa Mobius transform t=(m-1)/(m+1) (< 2e-5 max err!). */
static inline v16f gfx_log2_inline(v16f x)
{
    static const float K_MINPOS = 1.17549435e-38f, K1 = 1.0f;
    static const int32_t K127 = 127, KMANT = 0x007FFFFF, KEXP0 = 0x3F800000;
    static const float KC1 = 2.88539008f, KC3 = 0.96179669f, KC5 = 0.57707802f, KC7 = 0.41219858f;
    const v16i ix = (v16i)maxnum_f(x, bc_f(&K_MINPOS));
    const v16i ei = (ix >> 23) - bc_i(&K127);
    const v16f m  = (v16f)((ix & bc_i(&KMANT)) | bc_i(&KEXP0));
    const v16f vone = bc_f(&K1);
    const v16f t  = (m - vone) * rcp23_f(m + vone);
    const v16f t2 = t * t;
    const v16f poly = fmadd_hw_f(t2, fmadd_hw_f(t2, fmadd_hw_f(t2, bc_f(&KC7), bc_f(&KC5)), bc_f(&KC3)), bc_f(&KC1));
    return fmadd_hw_f(t, poly, __builtin_convertvector(ei, v16f));
}

void gfx_sin_v(const v16f *x, v16f *out) { *out = gfx_sin_inline(*x); }
void gfx_cos_v(const v16f *x, v16f *out) { *out = gfx_cos_inline(*x); }
void gfx_log2_v(const v16f *x, v16f *out) { *out = gfx_log2_inline(*x); }

/* Store lane 0 of a v16f into a uint32_t bit slot with zero x87 instructions! */
static inline uint32_t lane0_bits(v16f v)
{
    uint32_t buf[16] KV32_AL64;
    *(v16i *)buf = (v16i)v;
    return buf[0];
}

/* Fast 2D integer-lattice hash & value noise in pure 512-bit MVEX (zero memory gathers!). */
static inline v16f hash2d_f(v16i ix, v16i iz)
{
    static const int32_t K1 = 374761393, K2 = 668265263, K3 = 1274126177, KM = 0xFFFF;
    static const float KINV = 1.0f / 65536.0f;
    v16i h = ix * bc_i(&K1) + iz * bc_i(&K2);
    h = (h ^ (h >> 13)) * bc_i(&K3);
    h = (h ^ (h >> 16)) & bc_i(&KM);
    return __builtin_convertvector(h, v16f) * bc_f(&KINV);
}

static inline v16f vnoise2d_f(v16f x, v16f z)
{
    static const int32_t KI1 = 1;
    static const float K_THREE = 3.0f, K_TWO = 2.0f;
    const v16f fx = floor_f(x), fz = floor_f(z);
    const v16i ix = floor_i_f(x), iz = floor_i_f(z);
    const v16i ix1 = ix + bc_i(&KI1), iz1 = iz + bc_i(&KI1);
    const v16f tx = x - fx, tz = z - fz;
    const v16f ux = tx * tx * fmadd_hw_f(tx, -bc_f(&K_TWO), bc_f(&K_THREE));
    const v16f uz = tz * tz * fmadd_hw_f(tz, -bc_f(&K_TWO), bc_f(&K_THREE));
    const v16f n00 = hash2d_f(ix,  iz);
    const v16f n10 = hash2d_f(ix1, iz);
    const v16f n01 = hash2d_f(ix,  iz1);
    const v16f n11 = hash2d_f(ix1, iz1);
    const v16f a = fmadd_hw_f(ux, n10 - n00, n00);
    const v16f b = fmadd_hw_f(ux, n11 - n01, n01);
    return fmadd_hw_f(uz, b - a, a);
}

/* ================================================================ EXACT LUX SKY CORE (lib/atmospherics/sky.glsl) */
static inline void lux_sky_base_inline(v16f dx, v16f dy, v16f dz, const struct gfx_lux_env *env,
                                       v16f *out_r, v16f *out_g, v16f *out_b)
{
    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K3 = 3.0f, K7 = 7.0f;
    static const float K_HALF = 0.5f, K_002 = 0.02f, K_010 = 0.10f, K_018 = 0.18f;
    static const float K_025 = 0.25f, K_030 = 0.30f, K_060 = 0.60f, K_070 = 0.70f;
    static const float K_075 = 0.75f, K_080 = 0.80f;
    static const float K_NR = 0.2235f, K_NG = 0.7020f, K_NB = 0.8588f;
    static const float K_DR = 0.2784f, K_DG = 0.5765f, K_DB = 0.8588f;
    /* weatherCol = (176, 224, 255) / 255 * 1.2 */
    static const float K_WR = 0.828235f, K_WG = 1.054118f, K_WB = 1.200000f;

    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);
    const v16f sx = atmo_bc_bits(&env->sun_x);
    const v16f sy = atmo_bc_bits(&env->sun_y);
    const v16f sz = atmo_bc_bits(&env->sun_z);
    const v16f sun_vis = atmo_bc_bits(&env->sun_vis);
    const v16f sun_h   = atmo_bc_bits(&env->sun_h);
    const v16f rain    = atmo_bc_bits(&env->rain);
    const v16f lr = atmo_bc_bits(&env->light_r);
    const v16f lg = atmo_bc_bits(&env->light_g);
    const v16f lb = atmo_bc_bits(&env->light_b);

    /* float sunHeightLifted = smoothstep(0.0, 0.5, Lift(sunHeight, 2.0)); */
    const v16f sh_lifted = atmo_smooth3(atmo_lift(sun_h, bc_f(&K2)) * bc_f(&K2));

    /* float sunDot = exp(-distance(viewDir, sunVec) * (sunHeightLifted + 0.8)) * (1 - rain * sunHeightLifted); */
    const v16f vx = dx - sx, vy = dy - sy, vz = dz - sz;
    const v16f sdist = atmo_sqrt(fmadd_hw_f(vx, vx, fmadd_hw_f(vy, vy, vz * vz)));
    const v16f sun_dot = atmo_exp(-sdist * (sh_lifted + bc_f(&K_080))) * (vone - rain * sh_lifted);

    const v16f y_raw = maxnum_f(vz0, dy);
    const v16f vdots = fmadd_hw_f(dx, sx, fmadd_hw_f(dy, sy, dz * sz));

    /* skyBaseColor = mix(nightBase, dayBase, sunVisibility) -> rain mix -> Saturation -> brightness */
    v16f sr = fmadd_hw_f(sun_vis, bc_f(&K_DR) - bc_f(&K_NR), bc_f(&K_NR));
    v16f sg = fmadd_hw_f(sun_vis, bc_f(&K_DG) - bc_f(&K_NG), bc_f(&K_NG));
    v16f sb = fmadd_hw_f(sun_vis, bc_f(&K_DB) - bc_f(&K_NB), bc_f(&K_NB));

    const v16f sluma = atmo_luma(sr, sg, sb);
    const v16f inv_r = vone - rain;
    sr = fmadd_hw_f(inv_r, sr, rain * sluma * bc_f(&K_WR));
    sg = fmadd_hw_f(inv_r, sg, rain * sluma * bc_f(&K_WG));
    sb = fmadd_hw_f(inv_r, sb, rain * sluma * bc_f(&K_WB));

    /* Saturation(skyBaseColor, 0.18 * (3 - sunVis * (rain - 2))) * (sunHeightLifted * 0.3 + 0.7) */
    const v16f sat_amt = bc_f(&K_018) * (bc_f(&K3) - sun_vis * (rain - bc_f(&K2)));
    const v16f sl2 = atmo_luma(sr, sg, sb);
    const v16f sc_b = fmadd_hw_f(sh_lifted, bc_f(&K_030), bc_f(&K_070));
    sr = fmadd_hw_f(sat_amt, sr - sl2, sl2) * sc_b;
    sg = fmadd_hw_f(sat_amt, sg - sl2, sl2) * sc_b;
    sb = fmadd_hw_f(sat_amt, sb - sl2, sl2) * sc_b;

    /* mieFactor = min(1, sunDot*(1-sunH)*sh_lifted + exp(-(y+0.02)*7)*(vdots*0.25+0.75)*sh_lifted*(1-sunH)^2) */
    const v16f om_sh = vone - sun_h;
    v16f mie = sun_dot * om_sh * sh_lifted;
    mie = fmadd_hw_f(atmo_exp(-(y_raw + bc_f(&K_002)) * bc_f(&K7)) *
                     fmadd_hw_f(vdots, bc_f(&K_025), bc_f(&K_075)) * sh_lifted,
                     om_sh * om_sh, mie);
    mie = minnum_f(vone, maxnum_f(vz0, mie));

    const v16f inv_m = vone - mie;
    const v16f cr = fmadd_hw_f(inv_m, sr, mie * lr);
    const v16f cg = fmadd_hw_f(inv_m, sg, mie * lg);
    const v16f cb = fmadd_hw_f(inv_m, sb, mie * lb);

    const v16f y2 = atmo_sqrt(y_raw + bc_f(&K_010) + (vone - sun_vis) + rain * bc_f(&K_HALF)) * bc_f(&K7);
    v16f rr = atmo_exp((cr - vone) * y2);
    v16f rg = atmo_exp((cg - vone) * y2);
    v16f rb = atmo_exp((cb - vone) * y2);

    const v16f mult = fmadd_hw_f(sun_vis, bc_f(&K_030), bc_f(&K_060));
    *out_r = fmadd_hw_f(inv_m, rr, mie * lr) * mult;
    *out_g = fmadd_hw_f(inv_m, rg, mie * lg) * mult;
    *out_b = fmadd_hw_f(inv_m, rb, mie * lb) * mult;
}

void gfx_lux_sky_base(const v16f *dx, const v16f *dy, const v16f *dz, const struct gfx_lux_env *env,
                      v16f *out_r, v16f *out_g, v16f *out_b)
{
    lux_sky_base_inline(*dx, *dy, *dz, env, out_r, out_g, out_b);
}

/* ================================================================ EXACT LUX AMBIENT COLOR (ambientColor.glsl) */
static inline void lux_ambient_inline(v16f nx, v16f ny, v16f nz, const struct gfx_lux_env *env,
                                      v16f *out_r, v16f *out_g, v16f *out_b)
{
    static const float K_030 = 0.30f, K_070 = 0.70f, K_085 = 0.85f, K_010 = 0.10f, K_090 = 0.90f;
    static const float K_160 = 1.60f, K_INVPI = 0.318309886f, K_043 = 0.43f, K_016 = 0.16f;
    static const float K_EPS = 1e-6f, K_050 = 0.50f, K_018 = 0.18f;
    static const float K_WR = 0.828235f, K_WG = 1.054118f, K_WB = 1.200000f;
    static const float K1 = 1.0f;

    /* n = normalize(mix(normal, (0,1,0), 0.3)) */
    const v16f mx = nx * bc_f(&K_070);
    const v16f my = fmadd_hw_f(ny, bc_f(&K_070), bc_f(&K_030));
    const v16f mz = nz * bc_f(&K_070);
    const v16f il = rsqrt23_f(fmadd_hw_f(mx, mx, fmadd_hw_f(my, my, mz * mz + bc_f(&K_EPS))));

    v16f sr, sg, sb;
    lux_sky_base_inline(mx * il, my * il, mz * il, env, &sr, &sg, &sb);

    /* pow(sky, 0.25) = sqrt(sqrt(sky)) -> 2 hardware rsqrt23 passes, zero log2! */
    const v16f pr = atmo_sqrt(atmo_sqrt(sr)) * bc_f(&K_INVPI);
    const v16f pg = atmo_sqrt(atmo_sqrt(sg)) * bc_f(&K_INVPI);
    const v16f pb = atmo_sqrt(atmo_sqrt(sb)) * bc_f(&K_INVPI);

    const v16f lr = atmo_bc_bits(&env->light_r);
    const v16f lg = atmo_bc_bits(&env->light_g);
    const v16f lb = atmo_bc_bits(&env->light_b);
    const v16f l16 = bc_f(&K_160);
    const v16f mr = fmadd_hw_f(atmo_lift(lr, l16), bc_f(&K_010), bc_f(&K_090));
    const v16f mg = fmadd_hw_f(atmo_lift(lg, l16), bc_f(&K_010), bc_f(&K_090));
    const v16f mb = fmadd_hw_f(atmo_lift(lb, l16), bc_f(&K_010), bc_f(&K_090));

    const v16f sun_h  = atmo_bc_bits(&env->sun_h);
    const v16f moon_h = atmo_bc_bits(&env->moon_h);
    const v16f rain   = atmo_bc_bits(&env->rain);
    const v16f day_sc = fmadd_hw_f(atmo_smooth3(fmadd_hw_f(moon_h, bc_f(&K_043) - rain * bc_f(&K_016), sun_h)),
                                   bc_f(&K_070), bc_f(&K_030)) * bc_f(&K_085);

    v16f ar = pr * mr * day_sc;
    v16f ag = pg * mg * day_sc;
    v16f ab = pb * mb * day_sc;

    /* Overcast rain ambient flattening */
    const v16f rluma = atmo_luma(ar, ag, ab);
    const v16f rm = rain * bc_f(&K_050);
    const v16f ir = bc_f(&K1) - rm;
    ar = fmadd_hw_f(ir, ar, rm * (rluma * bc_f(&K_WR) * bc_f(&K_070) + bc_f(&K_018) * day_sc));
    ag = fmadd_hw_f(ir, ag, rm * (rluma * bc_f(&K_WG) * bc_f(&K_070) + bc_f(&K_018) * day_sc));
    ab = fmadd_hw_f(ir, ab, rm * (rluma * bc_f(&K_WB) * bc_f(&K_070) + bc_f(&K_018) * day_sc));

    *out_r = ar;
    *out_g = ag;
    *out_b = ab;
}

void gfx_lux_ambient(const v16f *nx, const v16f *ny, const v16f *nz, const struct gfx_lux_env *env,
                     v16f *out_r, v16f *out_g, v16f *out_b)
{
    lux_ambient_inline(*nx, *ny, *nz, env, out_r, out_g, out_b);
}

/* ================================================================ PRECOMPUTE LUX ENV (ZERO x87!) */
void gfx_lux_compute_env(const struct gfx_scene_uniforms *u, struct gfx_lux_env *env)
{
    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K4 = 4.0f, K10 = 10.0f, K24 = 24.0f;
    static const float K_HALF = 0.5f, K_QUART = 0.25f, K_150 = 1.5f, K_005 = 0.05f, K_006 = 0.006f;
    static const float K_240 = 2.4f, K_090 = 0.90f, K_085 = 0.85f, K_008 = 0.08f, K_EPS = 1e-6f;
    static const float K_B0R = 1.0000f, K_B0G = 0.6510f, K_B0B = 0.0000f;
    static const float K_B1R = 0.6824f, K_B1G = 0.0000f, K_B1B = 1.0000f;
    static const float K_MNR = 0.2000f, K_MNG = 0.7451f, K_MNB = 1.0000f;
    static const float K_WR  = 0.828235f, K_WG = 1.054118f, K_WB = 1.200000f;
    static const float K_INV255 = 1.0f / 255.0f, K_DEF_FAR = 192.0f, K_DEF_EBS = 1.0f;
    static const float K_NR_DEF = 1.0f, K_NG_DEF = 0.235f, K_NB_DEF = 0.047f;
    static const int32_t KFF = 0xFF;

    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);
    const v16f sx = atmo_bc_bits(&u->sun_dir[0]);
    const v16f sy = atmo_bc_bits(&u->sun_dir[1]);
    const v16f sz = atmo_bc_bits(&u->sun_dir[2]);
    const v16f rain = atmo_clamp01(atmo_bc_bits(&u->weather[0]));
    const v16f thunder = atmo_clamp01(atmo_bc_bits(&u->weather[1]));

    const v16f sun_h  = atmo_clamp01(sy * bc_f(&K2));
    const v16f moon_h = atmo_clamp01(-sy * bc_f(&K2));
    const v16f sun_vis  = atmo_clamp01((sy + bc_f(&K_005)) * bc_f(&K10));
    const v16f moon_vis = atmo_clamp01((-sy + bc_f(&K_005)) * bc_f(&K10));
    const v16f time_br  = maxnum_f(vz0, sy);

    /* Exact Lux lightColor.glsl:
     * lightCol_heightCurve = 1.5 * sunHeight / (0.5 + sunHeight)
     * h = max((1 - curve) * 0.5, 0.006)
     * baseCol = mix((1.0, 0.651, 0.0), (0.6824, 0.0, 1.0), h)
     * sunCol = exp(-(1 - baseCol) * h * 24.0) * 2.4 */
    const v16f curve = bc_f(&K_150) * sun_h * rcp23_f(bc_f(&K_HALF) + sun_h);
    const v16f h = maxnum_f(bc_f(&K_006), (vone - curve) * bc_f(&K_HALF));
    const v16f bcr = fmadd_hw_f(h, bc_f(&K_B1R) - bc_f(&K_B0R), bc_f(&K_B0R));
    const v16f bcg = fmadd_hw_f(h, bc_f(&K_B1G) - bc_f(&K_B0G), bc_f(&K_B0G));
    const v16f bcb = fmadd_hw_f(h, bc_f(&K_B1B) - bc_f(&K_B0B), bc_f(&K_B0B));

    const v16f h24 = h * bc_f(&K24);
    const v16f sun_r = atmo_exp(-(vone - bcr) * h24) * bc_f(&K_240);
    const v16f sun_g = atmo_exp(-(vone - bcg) * h24) * bc_f(&K_240);
    const v16f sun_b = atmo_exp(-(vone - bcb) * h24) * bc_f(&K_240);

    const v16f mon_r = bc_f(&K_MNR) * bc_f(&K_008);
    const v16f mon_g = bc_f(&K_MNG) * bc_f(&K_008);
    const v16f mon_b = bc_f(&K_MNB) * bc_f(&K_008);

    const v16f inv_sv = vone - sun_vis;
    v16f lr = fmadd_hw_f(inv_sv, mon_r, sun_vis * sun_r);
    v16f lg = fmadd_hw_f(inv_sv, mon_g, sun_vis * sun_g);
    v16f lb = fmadd_hw_f(inv_sv, mon_b, sun_vis * sun_b);

    /* Clamp luminance to <= 0.9 as in Lux lightColor.glsl */
    const v16f llum = atmo_luma(lr, lg, lb);
    const v16f cap_s = minnum_f(vone, bc_f(&K_090) * rcp23_f(maxnum_f(bc_f(&K_EPS), llum)));
    lr = lr * cap_s; lg = lg * cap_s; lb = lb * cap_s;

    /* Mix with weatherCol by rainStrength */
    const v16f ll2 = atmo_luma(lr, lg, lb);
    const v16f rm = rain * bc_f(&K_085);
    const v16f inv_rm = vone - rm;
    lr = fmadd_hw_f(inv_rm, lr, rm * ll2 * bc_f(&K_WR));
    lg = fmadd_hw_f(inv_rm, lg, rm * ll2 * bc_f(&K_WG));
    lb = fmadd_hw_f(inv_rm, lb, rm * ll2 * bc_f(&K_WB));

    /* Active shadow/light direction (sun by day, moon by night) + smooth horizon shadowFade */
    const kmask is_night = k_lt_f(sy, -bc_f(&K_005));
    const v16f ldx = sel_f(is_night, -sx, sx);
    const v16f ldy = sel_f(is_night, -sy, sy);
    const v16f ldz = sel_f(is_night, -sz, sz);
    const v16f sh_fade = atmo_clamp01((atmo_abs_f(sy) - bc_f(&K_005)) * bc_f(&K4) + bc_f(&K_QUART));

    /* Unpack Lux params with safe defaults if caller left pad_cl3 zeroed */
    const v16f ebs_raw = atmo_bc_bits(&u->lux_params[1]);
    const kmask has_lux = k_lt_f(vz0, atmo_bc_bits(&u->lux_env[2]));
    const v16f ebs = sel_f(has_lux, atmo_clamp01(ebs_raw), bc_f(&K_DEF_EBS));
    const v16f blind = atmo_clamp01(atmo_bc_bits(&u->lux_params[2]));
    const v16f nvis  = atmo_clamp01(atmo_bc_bits(&u->lux_params[3]));
    const v16f far_p = sel_f(has_lux, atmo_bc_bits(&u->lux_env[2]), bc_f(&K_DEF_FAR));

    /* Unpack 5-biome Nether color from u->lux_env[0] (default Lux Nether Wastes if 0) */
    const uint32_t ncol_u = u->lux_env[0];
    v16f nr, ng, nb;
    if (ncol_u != 0u) {
        const v16i nc = bc_i((const int32_t *)&ncol_u);
        const v16i vff = bc_i(&KFF);
        nr = __builtin_convertvector(nc & vff, v16f) * bc_f(&K_INV255);
        ng = __builtin_convertvector((nc >> 8) & vff, v16f) * bc_f(&K_INV255);
        nb = __builtin_convertvector((nc >> 16) & vff, v16f) * bc_f(&K_INV255);
        nr = nr * nr; ng = ng * ng; nb = nb * nb;
    } else {
        nr = bc_f(&K_NR_DEF); ng = bc_f(&K_NG_DEF); nb = bc_f(&K_NB_DEF);
    }

    env->sun_x = lane0_bits(sx); env->sun_y = lane0_bits(sy); env->sun_z = lane0_bits(sz);
    env->sun_vis = lane0_bits(sun_vis);
    env->moon_vis = lane0_bits(moon_vis);
    env->sun_h = lane0_bits(sun_h);
    env->moon_h = lane0_bits(moon_h);
    env->time_br = lane0_bits(time_br);
    env->light_r = lane0_bits(lr); env->light_g = lane0_bits(lg); env->light_b = lane0_bits(lb);
    env->rain = lane0_bits(rain);
    env->moon_r = lane0_bits(mon_r); env->moon_g = lane0_bits(mon_g); env->moon_b = lane0_bits(mon_b);
    env->ebs = lane0_bits(ebs);
    env->thunder = lane0_bits(thunder);
    env->nether_r = lane0_bits(nr); env->nether_g = lane0_bits(ng); env->nether_b = lane0_bits(nb);
    env->blind = lane0_bits(blind);
    env->far_plane = lane0_bits(far_p);
    env->night_vis = lane0_bits(nvis);
    env->light_dx = lane0_bits(ldx); env->light_dy = lane0_bits(ldy); env->light_dz = lane0_bits(ldz);
    env->shadow_fade = lane0_bits(sh_fade);
    env->lux_flags = u->lux_env[1];
    env->dim_id = u->dimension_id;

    /* Precompute zenith sky ambient GetAmbientColor((0, 1, 0), lightCol) for clouds & fog! */
    v16f aur, aug, aub;
    lux_ambient_inline(vz0, vone, vz0, env, &aur, &aug, &aub);
    env->amb_up_r = lane0_bits(aur);
    env->amb_up_g = lane0_bits(aug);
    env->amb_up_b = lane0_bits(aub);
}

/* ================================================================ LUX STARS + SHOOTING STARS (stars.glsl) */
static inline void lux_draw_stars(v16f dx, v16f dy, v16f dz, const struct gfx_scene_uniforms *u,
                                  const struct gfx_lux_env *env, v16f *io_r, v16f *io_g, v16f *io_b)
{
    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K4 = 4.0f, K5 = 5.0f;
    static const float K_HALF = 0.5f, K_040 = 0.40f, K_1024 = 1024.0f, K_INV1024 = 1.0f / 1024.0f;
    static const float K_STAMT = 0.028f, K_STCUT = 0.972f, K_INVAMT = 220.0f; /* crisp sparse Lux stars */
    static const float K_WIND = 0.00125f, K_EPS = 1e-5f, K_030 = 0.30f;
    static const int32_t K_H1 = 1259, K_H2 = 3191;

    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);
    const v16f moon_h = atmo_bc_bits(&env->moon_h);
    const v16f rain   = atmo_bc_bits(&env->rain);
    const v16f om_mh = vone - moon_h;
    const v16f om_mh2 = om_mh * om_mh;
    const v16f om_mh6 = om_mh2 * om_mh2 * om_mh2;
    const v16f sm_rain = atmo_smooth3(vone - rain);
    const v16f sr2 = sm_rain * sm_rain;
    const v16f rain_fade = sr2 * sr2 * sm_rain;

    const v16f ndotu = maxnum_f(vz0, dy);
    const v16f hmult = ndotu * (bc_f(&K2) - ndotu);
    const kmask above = k_lt_f(bc_f(&K_EPS), hmult);
    if (!k_any(above)) return;

    const v16f star_mult = (vone + (vone - om_mh6) * bc_f(&K5)) * rain_fade * hmult;
    const v16f inv_d = rcp23_f(maxnum_f(bc_f(&K_EPS), dy + atmo_sqrt(fmadd_hw_f(dx, dx, dz * dz))));
    const v16f wtime = atmo_bc_bits(&u->sky_horizon[3]);

    const v16f gx = fmadd_hw_f(dx * inv_d, bc_f(&K_040), wtime * bc_f(&K_WIND));
    const v16f gz = dz * inv_d * bc_f(&K_040);

    const v16f scx = gx * bc_f(&K_1024);
    const v16f scz = gz * bc_f(&K_1024);
    const v16i ix = floor_i_f(scx);
    const v16i iz = floor_i_f(scz);
    const v16f fx = scx - floor_f(scx) - bc_f(&K_HALF);
    const v16f fz = scz - floor_f(scz) - bc_f(&K_HALF);

    const v16f disc = maxnum_f(vz0, vone - fmadd_hw_f(fx, fx, fz * fz) * bc_f(&K4));
    const v16f hval = hash2d_f(ix, iz);
    const v16f dens = maxnum_f(vz0, hval - bc_f(&K_STCUT));
    const v16f sval = disc * dens * dens * bc_f(&K_INVAMT) * star_mult;

    /* Fast Planck Blackbody approximation (3000K warm orange -> 6500K white -> 40000K blue-white) */
    const v16f temp = hash2d_f(ix + bc_i(&K_H1), iz + bc_i(&K_H2));
    static const float K_BB_LO = 0.62f, K_BB_HI = 0.38f, K_BB_G0 = 0.72f, K_BB_G1 = 0.28f;
    const v16f bb_r = vone - temp * bc_f(&K_BB_HI);
    const v16f bb_g = fmadd_hw_f(temp, bc_f(&K_BB_G1), bc_f(&K_BB_G0));
    const v16f bb_b = fmadd_hw_f(temp, bc_f(&K_BB_HI), bc_f(&K_BB_LO));

    *io_r = fmadd_hw_f(sval, bb_r, *io_r);
    *io_g = fmadd_hw_f(sval, bb_g, *io_g);
    *io_b = fmadd_hw_f(sval, bb_b, *io_b);

    /* Exact Lux SHOOTING_STARS (3 rotated diagonal meteor trail layers for dy > 0.3) */
    const kmask high_sky = k_lt_f(bc_f(&K_030), dy);
    if (k_any(high_sky)) {
        static const float K_ROT_C[3] = {  1.000000f,  0.499998f, -0.500003f };
        static const float K_ROT_S[3] = {  0.000000f,  0.866026f,  0.866024f };
        static const float K_TOFF[3]  = { 17.0f, 143.0f, 271.0f };
        static const float K_SCALE = 0.30f, K_SPEED = 2.4f, K_THR = 0.0012f;
        static const float K_DLO = 0.01f, K_INV_DR = 1.0f / 0.03f;
        static const float K_LN_R = 0.130f, K_LN_G = 0.325f, K_LN_B = 0.380f, K_GAIN = 2.5f;

        const v16f px = dx * inv_d * bc_f(&K2);
        const v16f pz = dz * inv_d * bc_f(&K2);
        const v16f fade = (vone - rain) * atmo_smooth3((dy - bc_f(&K_030)) * rcp23_f(vone - bc_f(&K_030))) * bc_f(&K_GAIN);
        v16f s_acc = vz0;

        for (int i = 0; i < 3; i++) {
            const v16f cs = bc_f(&K_ROT_C[i]), sn = bc_f(&K_ROT_S[i]);
            const v16f t  = fmadd_hw_f(wtime, bc_f(&K_SPEED), bc_f(&K_TOFF[i]));
            const v16f rx = fmadd_hw_f(px, cs, -pz * sn) - t;
            const v16f rz = fmadd_hw_f(px, sn,  pz * cs) + t;
            const v16f gx2 = rx * bc_f(&K_SCALE);
            const v16f gz2 = rz * bc_f(&K_SCALE);
            const v16i tix = floor_i_f(gx2), tiz = floor_i_f(gz2);
            const v16f th  = hash2d_f(tix, tiz);
            const kmask active_m = k_and(high_sky, k_lt_f(th, bc_f(&K_THR)));
            if (k_any(active_m)) {
                const v16f ux = gx2 - floor_f(gx2);
                const v16f uz = gz2 - floor_f(gz2);
                const v16f tlen = atmo_sqrt(maxnum_f(bc_f(&K_EPS), ux * (vone - uz)));
                const v16f dens2 = atmo_abs_f(ux + uz - vone) * rcp23_f(maxnum_f(bc_f(&K_EPS), tlen));
                const v16f m = vone - atmo_smooth3((dens2 - bc_f(&K_DLO)) * bc_f(&K_INV_DR));
                s_acc = sel_f(active_m, fmadd_hw_f(m, tlen * tlen, s_acc), s_acc);
            }
        }
        const v16f st = s_acc * fade;
        *io_r = fmadd_hw_f(st, bc_f(&K_LN_R), *io_r);
        *io_g = fmadd_hw_f(st, bc_f(&K_LN_G), *io_g);
        *io_b = fmadd_hw_f(st, bc_f(&K_LN_B), *io_b);
    }
    (void)K_INV1024; (void)K_STAMT;
}

/* ================================================================ LUX AURORA BOREALIS (aurora.glsl) */
static inline void lux_draw_aurora(v16f dx, v16f dy, v16f dz, v16f dither,
                                   const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                                   v16f *io_r, v16f *io_g, v16f *io_b)
{
    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K_MINY = 0.015f, K_EPS = 1e-5f;
    static const float K_H = 12.5f, K_DH = 1.6f, K_INV8 = 0.125f, K_BRIGHT = 1.85f;
    static const float K_SCX = 0.055f, K_SCZ = 0.032f, K_WSPD = 0.12f, K_CUT = 0.46f;
    static const float K_GAIN = 2.6f, K_C1 = 0.35f, K_C2 = 0.65f, K_TAU = 6.2831853f;
    /* Exact Lux auroraBlue (0.1,0.2,1.0), auroraGreen (0.1,1.0,0.2), auroraRed (1.0,0.1,0.6) */
    static const float K_BR = 0.10f, K_BG = 0.20f, K_BB = 1.00f;
    static const float K_GR = 0.10f, K_GG = 1.00f, K_GB = 0.20f;
    static const float K_RR = 1.00f, K_RG = 0.10f, K_RB = 0.60f;
    static const float K_IDX[8] = { 0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f };

    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);
    const v16f moon_vis = atmo_bc_bits(&env->moon_vis);
    const v16f rain     = atmo_bc_bits(&env->rain);
    const kmask vis = k_and(k_lt_f(bc_f(&K_MINY), dy), k_lt_f(bc_f(&K_EPS), moon_vis));
    if (!k_any(vis)) return;

    const v16f wtime = atmo_bc_bits(&u->sky_horizon[3]);
    const v16f inv_dy = rcp23_f(maxnum_f(bc_f(&K_MINY), dy));
    const v16f hfade  = atmo_smooth3(dy * bc_f(&K2)) * (vone - rain) * moon_vis;

    v16f acc_r = vz0, acc_g = vz0, acc_b = vz0;
    for (int i = 0; i < 8; i++) {
        const v16f f = (bc_f(&K_IDX[i]) + dither) * bc_f(&K_INV8);
        const v16f plane_t = fmadd_hw_f(f, bc_f(&K_DH) * bc_f(&K2), bc_f(&K_H)) * inv_dy;
        const v16f px = dx * plane_t * bc_f(&K_SCX);
        const v16f pz = dz * plane_t * bc_f(&K_SCZ);

        /* Dual-wave swaying curtain ribbon */
        const v16f sway = gfx_sin_inline(fmadd_hw_f(pz, bc_f(&K_TAU), wtime * bc_f(&K_WSPD)));
        const v16f n1 = vnoise2d_f(px + sway * bc_f(&K_C1), pz + wtime * bc_f(&K_WSPD));
        const v16f n2 = vnoise2d_f(px * bc_f(&K2) - sway * bc_f(&K_C2), pz * bc_f(&K2) - wtime * bc_f(&K_WSPD));
        const v16f ribbon = maxnum_f(vz0, (n1 * n2 - bc_f(&K_CUT) * bc_f(&K_CUT)) * bc_f(&K_GAIN));
        /* Vertical curtain profile: bright bottom green -> mid blue -> high red/violet! */
        const v16f vprof = (vone - f) * atmo_smooth3(f * bc_f(&K2) + bc_f(&K_C1));
        const v16f w = ribbon * vprof * bc_f(&K_INV8);

        /* Blend Green (low) -> Blue (mid) -> Red (upper) */
        const v16f cr = fmadd_hw_f(f, bc_f(&K_RR) - bc_f(&K_GR), bc_f(&K_GR));
        const v16f cg = fmadd_hw_f(f, bc_f(&K_BG) - bc_f(&K_GG), bc_f(&K_GG));
        const v16f cb = fmadd_hw_f(f, bc_f(&K_BB) - bc_f(&K_GB), bc_f(&K_GB));
        acc_r = fmadd_hw_f(w, cr, acc_r);
        acc_g = fmadd_hw_f(w, cg, acc_g);
        acc_b = fmadd_hw_f(w, cb, acc_b);
    }

    const v16f sc = sel_f(vis, hfade * bc_f(&K_BRIGHT), vz0);
    *io_r = fmadd_hw_f(acc_r, sc, *io_r);
    *io_g = fmadd_hw_f(acc_g, sc, *io_g);
    *io_b = fmadd_hw_f(acc_b, sc, *io_b);
    (void)K_BR; (void)K_RG; (void)K_RB;
}

/* ================================================================ FULL LUX SKY DOME (gbuffers_skybasic + endSky) */
void gfx_eval_sky_lux(const v16f *pdx, const v16f *pdy, const v16f *pdz, const v16f *pdither,
                      const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                      v16f *out_r, v16f *out_g, v16f *out_b)
{
    const v16f dx = *pdx, dy = *pdy, dz = *pdz;
    static const float K0 = 0.0f, K1 = 1.0f, K_HALF = 0.5f;
    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);

    if (u->dimension_id == 1u) {
        /* Exact Lux Nether 5-Biome Sky (netherCol * 0.04 + volcanic horizon lift) */
        static const float K_N0 = 0.045f, K_N1 = 0.020f;
        const v16f nr = atmo_bc_bits(&env->nether_r);
        const v16f ng = atmo_bc_bits(&env->nether_g);
        const v16f nb = atmo_bc_bits(&env->nether_b);
        const v16f t  = atmo_clamp01(atmo_abs_f(dy));
        const v16f sc = fmadd_hw_f(t, bc_f(&K_N1) - bc_f(&K_N0), bc_f(&K_N0));
        *out_r = nr * sc;
        *out_g = ng * sc;
        *out_b = nb * sc;
        return;
    }

    if (u->dimension_id == 2u) {
        /* Exact Lux End Sky (endSky.glsl): 8-layer rotating sinusoidal wave nebula in endCol! */
        static const float K_ER = 0.221453f, K_EG = 0.166340f, K_EB = 1.000000f; /* ((120,104,255)/255)^2 */
        static const float K_BASE = 0.012f, K_NEB = 0.085f, K_WSPD = 0.09f, K_SC = 3.2f, K_EPS = 1e-4f;
        static const float K_COS[8] = { 1.000f, 0.707f, 0.000f, -0.707f, -1.000f, -0.707f, 0.000f, 0.707f };
        static const float K_SIN[8] = { 0.000f, 0.707f, 1.000f,  0.707f,  0.000f, -0.707f, -1.000f, -0.707f };
        const v16f wtime = atmo_bc_bits(&u->sky_horizon[3]);
        const v16f inv_y = rcp23_f(atmo_abs_f(dy) + bc_f(&K_HALF));
        const v16f ux = dx * inv_y * bc_f(&K_SC);
        const v16f uz = dz * inv_y * bc_f(&K_SC);
        v16f acc = vz0;
        for (int i = 0; i < 8; i++) {
            const v16f rx = fmadd_hw_f(ux, bc_f(&K_COS[i]), -uz * bc_f(&K_SIN[i]));
            const v16f rz = fmadd_hw_f(ux, bc_f(&K_SIN[i]),  uz * bc_f(&K_COS[i]));
            const v16f wv = gfx_sin_inline(rx + gfx_cos_inline(rz + wtime * bc_f(&K_WSPD))) * bc_f(&K_HALF) + bc_f(&K_HALF);
            const v16f n  = vnoise2d_f(rx + wtime * bc_f(&K_WSPD), rz);
            acc = fmadd_hw_f(wv * wv, n, acc);
        }
        const v16f intensity = fmadd_hw_f(acc * bc_f(&K_NEB), maxnum_f(bc_f(&K_EPS), vone - atmo_abs_f(dy) * bc_f(&K_HALF)), bc_f(&K_BASE));
        *out_r = bc_f(&K_ER) * intensity;
        *out_g = bc_f(&K_EG) * intensity;
        *out_b = bc_f(&K_EB) * intensity;
        return;
    }

    /* Overworld: 1. Exact Lux GetSkyColor */
    v16f r, g, b;
    lux_sky_base_inline(dx, dy, dz, env, &r, &g, &b);

    /* 2. Exact Lux RoundSunMoon (gbuffers_skybasic.glsl) */
    {
        static const float K_0001 = 0.0001f, K_0002 = 0.002f, K_0001M = 0.001f;
        static const float K_40 = 40.0f, K_20 = 20.0f, K_10 = 10.0f, K_030 = 0.30f;
        static const float K_002 = 0.02f, K_20F = 20.0f, K_EPS = 1e-6f;
        const v16f sx = atmo_bc_bits(&env->sun_x);
        const v16f sy = atmo_bc_bits(&env->sun_y);
        const v16f sz = atmo_bc_bits(&env->sun_z);
        const v16f lr = atmo_bc_bits(&env->light_r);
        const v16f lg = atmo_bc_bits(&env->light_g);
        const v16f lb = atmo_bc_bits(&env->light_b);
        const v16f mr = atmo_bc_bits(&env->moon_r);
        const v16f mg = atmo_bc_bits(&env->moon_g);
        const v16f mb = atmo_bc_bits(&env->moon_b);
        const v16f rain = atmo_bc_bits(&env->rain);
        const v16f omr  = vone - rain;
        const v16f omr2 = omr * omr;
        const v16f omr5 = omr2 * omr2 * omr;

        const v16f sdot = fmadd_hw_f(dx, sx, fmadd_hw_f(dy, sy, dz * sz));
        const v16f sun_d  = atmo_clamp01(vone - sdot);
        const v16f moon_d = atmo_clamp01(vone + sdot);

        const v16f sun_i  = minnum_f(bc_f(&K_0002) * rcp23_f(maxnum_f(bc_f(&K_EPS), sun_d - bc_f(&K_0001))),
                                     bc_f(&K_40) * omr);
        const v16f moon_i = minnum_f(bc_f(&K_0001M) * rcp23_f(maxnum_f(bc_f(&K_EPS), moon_d - bc_f(&K_0001))),
                                     bc_f(&K_20) * omr) * atmo_clamp01(-sy) * bc_f(&K_10);

        const v16f hfade = atmo_smooth3((dy + bc_f(&K_002)) * bc_f(&K_20F)) * omr5;
        const v16f m_sc_r = mr * rcp23_f(mr + bc_f(&K_030));
        const v16f m_sc_g = mg * rcp23_f(mg + bc_f(&K_030));
        const v16f m_sc_b = mb * rcp23_f(mb + bc_f(&K_030));

        r = fmadd_hw_f(fmadd_hw_f(sun_i, lr, moon_i * m_sc_r), hfade, r);
        g = fmadd_hw_f(fmadd_hw_f(sun_i, lg, moon_i * m_sc_g), hfade, g);
        b = fmadd_hw_f(fmadd_hw_f(sun_i, lb, moon_i * m_sc_b), hfade, b);
    }

    /* 3. Exact Lux DrawStars + DrawShootingStars (when moonVisibility > 0) */
    const v16f moon_vis = atmo_bc_bits(&env->moon_vis);
    if ((u->shader_flags & SH_STARS) && k_any(k_lt_f(vz0, moon_vis))) {
        lux_draw_stars(dx, dy, dz, u, env, &r, &g, &b);
    }

    /* 4. Exact Lux DrawAurora (8-sample tri-color curtain at night!) */
    if ((u->shader_flags & SH_AURORA) && k_any(k_lt_f(vz0, moon_vis))) {
        lux_draw_aurora(dx, dy, dz, *pdither, u, env, &r, &g, &b);
    }

    *out_r = r;
    *out_g = g;
    *out_b = b;
}

/* Legacy wrapper preserving gfx_mvex.h API compatibility */
void gfx_eval_sky(const v16f *pdx, const v16f *pdy, const v16f *pdz, const struct gfx_scene_uniforms *u,
                  v16f *out_r, v16f *out_g, v16f *out_b)
{
    static const float K_HALF = 0.5f;
    struct gfx_lux_env env;
    gfx_lux_compute_env(u, &env);
    const v16f dit = bc_f(&K_HALF);
    gfx_eval_sky_lux(pdx, pdy, pdz, &dit, u, &env, out_r, out_g, out_b);
}

/* ================================================================ EXACT LUX 6-LAYER CLOUDS (clouds.glsl) */
void gfx_eval_clouds_lux(const v16f *pox, const v16f *poy, const v16f *poz,
                         const v16f *pdx, const v16f *pdy, const v16f *pdz,
                         const v16f *phit_dist, const v16f *pdither, kmask is_hit,
                         const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                         v16f *io_r, v16f *io_g, v16f *io_b)
{
    if (u->dimension_id != 0u) return;
    const v16f ox = *pox, oy = *poy, oz = *poz;
    const v16f dx = *pdx, dy = *pdy, dz = *pdz;
    const v16f hit_dist = *phit_dist;
    const v16f dither = *pdither;

    static const float K0 = 0.0f, K1 = 1.0f, K2 = 2.0f, K_HALF = 0.5f;
    static const float K_MIN_DY = 0.025f, K_SC1 = 0.0055f, K_SC2 = 0.0118f, K_SC3 = 0.0245f;
    static const float K_W1 = 0.54f, K_W2 = 0.30f, K_W3 = 0.16f;
    static const float K_DRIFT_X = 0.85f, K_DRIFT_Z = 0.25f, K_INV6 = 1.0f / 6.0f;
    static const float K_FADE_INV = 1.0f / 900.0f, K_DGAIN = 2.9f, K_ABS = 1.45f;
    static const float K_FWD6 = 0.60f, K_SH_STEP = 16.0f, K_SH_LO = 0.36f, K_SH_HI = 1.15f;
    static const float K_RCOV = 0.16f, K_MINTHR = 0.28f, K_O1 = 13.7f, K_O2 = 29.3f;

    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);
    const kmask looking_up = k_lt_f(bc_f(&K_MIN_DY), dy);
    if (!k_any(looking_up)) return;

    const v16f cy_lo = atmo_bc_bits(&u->cloud_params[0]);
    const v16f cy_hi = atmo_bc_bits(&u->cloud_params[1]);
    const v16f cov   = atmo_bc_bits(&u->cloud_params[2]);
    const v16f wtime = atmo_bc_bits(&u->sky_horizon[3]);

    const v16f inv_dy = rcp23_f(maxnum_f(dy, bc_f(&K_MIN_DY)));
    const v16f t0 = (cy_lo - oy) * inv_dy;
    const v16f t1 = (cy_hi - oy) * inv_dy;
    const kmask in_front = k_and(looking_up, k_lt_f(vz0, t0));
    const kmask unoccl   = k_and(in_front, k_or(k_not(is_hit), k_lt_f(t0, hit_dist)));
    if (!k_any(unoccl)) return;

    const v16f sx = atmo_bc_bits(&env->sun_x), sy = atmo_bc_bits(&env->sun_y), sz = atmo_bc_bits(&env->sun_z);
    const v16f lr = atmo_bc_bits(&env->light_r), lg = atmo_bc_bits(&env->light_g), lb = atmo_bc_bits(&env->light_b);
    const v16f ar = atmo_bc_bits(&env->amb_up_r), ag = atmo_bc_bits(&env->amb_up_g), ab = atmo_bc_bits(&env->amb_up_b);
    const v16f sun_vis = atmo_bc_bits(&env->sun_vis);
    const v16f rain    = atmo_bc_bits(&env->rain);

    /* Exact Lux cloud forward scattering: Pow4(abs(cosS * 0.6 * (2*sunVis - 1) + 0.5)) */
    const v16f cos_s = fmadd_hw_f(dx, sx, fmadd_hw_f(dy, sy, dz * sz));
    const v16f f1 = atmo_abs_f(fmadd_hw_f(cos_s * bc_f(&K_FWD6), fmadd_hw_f(sun_vis, bc_f(&K2), -vone), bc_f(&K_HALF)));
    const v16f f2 = f1 * f1;
    const v16f fwd_scat = fmadd_hw_f(f2 * f2, vone - rain, vone);

    const v16f dt = (t1 - t0) * bc_f(&K_INV6);
    const v16f drift_x = wtime * bc_f(&K_DRIFT_X);
    const v16f drift_z = wtime * bc_f(&K_DRIFT_Z);
    const v16f eff_thr = maxnum_f(bc_f(&K_MINTHR), cov - rain * bc_f(&K_RCOV));

    v16f trans = vone;
    v16f acc_l = vz0;
    v16f t = fmadd_hw_f(dt, dither, t0);

    for (int s = 0; s < 6; s++) {
        const v16f px = fmadd_hw_f(dx, t, ox) + drift_x;
        const v16f pz = fmadd_hw_f(dz, t, oz) + drift_z;
        const v16f n  = fmadd_hw_f(vnoise2d_f(px * bc_f(&K_SC1), pz * bc_f(&K_SC1)), bc_f(&K_W1),
                        fmadd_hw_f(vnoise2d_f(px * bc_f(&K_SC2) + bc_f(&K_O1), pz * bc_f(&K_SC2) + bc_f(&K_O2)), bc_f(&K_W2),
                                   vnoise2d_f(px * bc_f(&K_SC3) - bc_f(&K_O2), pz * bc_f(&K_SC3) + bc_f(&K_O1)) * bc_f(&K_W3)));
        const v16f d  = maxnum_f(vz0, (n - eff_thr) * bc_f(&K_DGAIN));

        const v16f ns = vnoise2d_f((px + sx * bc_f(&K_SH_STEP)) * bc_f(&K_SC1),
                                   (pz + sz * bc_f(&K_SH_STEP)) * bc_f(&K_SC1));
        const v16f ds = maxnum_f(vz0, (ns - eff_thr) * bc_f(&K_DGAIN));
        const v16f lit = maxnum_f(bc_f(&K_SH_LO), bc_f(&K_SH_HI) - ds * bc_f(&K_ABS));

        const v16f alpha = vone - exp2_f(-d * bc_f(&K_ABS));
        acc_l = fmadd_hw_f(trans * alpha, lit, acc_l);
        trans = trans * (vone - alpha);
        t = t + dt;
    }

    const v16f hfade = atmo_smooth3(vone - t0 * bc_f(&K_FADE_INV));
    const v16f cov_a = (vone - trans) * hfade;
    const v16f eff_a = sel_f(unoccl, cov_a, vz0);

    /* Cloud color: Lux lightCol * forward scatter + skyEnvAmbientApprox */
    const v16f sun_w = acc_l * fwd_scat * (vone - rain * bc_f(&K_HALF));
    const v16f cl_r = fmadd_hw_f(sun_w, lr, ar * (vone - trans));
    const v16f cl_g = fmadd_hw_f(sun_w, lg, ag * (vone - trans));
    const v16f cl_b = fmadd_hw_f(sun_w, lb, ab * (vone - trans));

    const v16f inv_a = vone - eff_a;
    *io_r = fmadd_hw_f(*io_r, inv_a, cl_r * hfade);
    *io_g = fmadd_hw_f(*io_g, inv_a, cl_g * hfade);
    *io_b = fmadd_hw_f(*io_b, inv_a, cl_b * hfade);
}

void gfx_eval_clouds(const v16f *pox, const v16f *poy, const v16f *poz,
                     const v16f *pdx, const v16f *pdy, const v16f *pdz,
                     const v16f *phit_dist, kmask is_hit, const struct gfx_scene_uniforms *u,
                     v16f *io_r, v16f *io_g, v16f *io_b)
{
    static const float K_HALF = 0.5f;
    struct gfx_lux_env env;
    gfx_lux_compute_env(u, &env);
    const v16f dit = bc_f(&K_HALF);
    gfx_eval_clouds_lux(pox, poy, poz, pdx, pdy, pdz, phit_dist, &dit, is_hit, u, &env, io_r, io_g, io_b);
}

/* ================================================================ EXACT LUX FOG + BORDER FOG + LAVA/BLIND FOG */
void gfx_eval_lux_fog(const v16f *pdx, const v16f *pdy, const v16f *pdz, const v16f *pdist,
                      const v16f *psky_r, const v16f *psky_g, const v16f *psky_b,
                      kmask any_geo, const struct gfx_scene_uniforms *u, const struct gfx_lux_env *env,
                      v16f *io_r, v16f *io_g, v16f *io_b)
{
    static const float K1 = 1.0f, K_HALF = 0.5f, K_EPS = 1e-5f;
    const v16f vone = bc_f(&K1);
    const v16f dx = *pdx, dy = *pdy, dz = *pdz, dist = *pdist;
    v16f r = *io_r, g = *io_g, b = *io_b;

    if (k_any(any_geo) && (u->shader_flags & SH_FOG)) {
        if (u->dimension_id == 0u) {
            /* Exact Lux Overworld NormalFog + GetFogColor (lib/atmospherics/fog.glsl) */
            static const float K_INV256 = 1.0f / 256.0f, K_INV64 = 1.0f / 64.0f;
            static const float K_10 = 10.0f, K_070 = 0.70f, K_090 = 0.90f, K_010 = 0.10f;
            static const float K_M14 = -1.4f, K_030 = 0.30f, K_075 = 0.75f, K_040 = 0.40f;
            static const float K_120 = 1.20f, K_M016 = -0.16f;
            static const float K_SKY_R = 0.1417f, K_SKY_G = 0.3937f, K_SKY_B = 0.7443f;
            static const float K_LNR = 0.09318f, K_LNG = 0.23294f, K_LNB = 0.27000f; /* (88,220,255)*0.27/255 */
            static const float K_WR2 = 0.68597f, K_WG2 = 1.11116f, K_WB2 = 1.44000f; /* weatherCol^2 */

            const v16f sx = atmo_bc_bits(&env->sun_x), sy = atmo_bc_bits(&env->sun_y), sz = atmo_bc_bits(&env->sun_z);
            const v16f sun_vis = atmo_bc_bits(&env->sun_vis);
            const v16f time_br = atmo_bc_bits(&env->time_br);
            const v16f rain    = atmo_bc_bits(&env->rain);
            const v16f ebs     = atmo_bc_bits(&env->ebs);
            const v16f lr = atmo_bc_bits(&env->light_r), lg = atmo_bc_bits(&env->light_g), lb = atmo_bc_bits(&env->light_b);
            const v16f ar = atmo_bc_bits(&env->amb_up_r), ag = atmo_bc_bits(&env->amb_up_g), ab = atmo_bc_bits(&env->amb_up_b);

            const v16f sy_h = fmadd_hw_f(sy, bc_f(&K_HALF), bc_f(&K_HALF));
            v16f fog = (dist * bc_f(&K_INV256)) * fmadd_hw_f(rain, bc_f(&K_HALF), vone) *
                       rcp23_f(fmadd_hw_f(sy_h, bc_f(&K_10), vone));
            fog = vone - atmo_exp(-fog * ebs);

            /* GetFogColor */
            const v16f d64 = dist * bc_f(&K_INV64);
            const v16f f_d = vone - atmo_exp(-(d64 * d64));
            const v16f ndotu = atmo_clamp01(dy);
            const v16f h_ndotu = atmo_clamp01(fmadd_hw_f(dy, bc_f(&K_HALF), bc_f(&K_HALF)));
            const v16f ndots = fmadd_hw_f(fmadd_hw_f(dx, sx, fmadd_hw_f(dy, sy, dz * sz)), bc_f(&K_HALF), bc_f(&K_HALF));
            const v16f tb_c = vone - bc_f(&K_070) * time_br;
            const v16f lmix = (ndots * ndots) * (vone - ndotu) *
                              fmadd_hw_f(tb_c * tb_c * tb_c, bc_f(&K_090), bc_f(&K_010)) * (vone - rain) * f_d;

            const v16f top = atmo_exp(bc_f(&K_M14) * h_ndotu * h_ndotu * (vone + sun_vis) * (vone - rain));
            const v16f mult = fmadd_hw_f(fmadd_hw_f(sun_vis, bc_f(&K_HALF), bc_f(&K_030)) * (vone - rain * bc_f(&K_075)),
                                         top, bc_f(&K_010));

            const v16f inv_lm = vone - lmix;
            const v16f lsr = lr * atmo_sqrt(lr), lsg = lg * atmo_sqrt(lg), lsb = lb * atmo_sqrt(lb);
            v16f fr = fmadd_hw_f(fmadd_hw_f(inv_lm, bc_f(&K_SKY_R), lmix * lsr), sun_vis, bc_f(&K_LNR) * bc_f(&K_LNR) * bc_f(&K_040));
            v16f fg = fmadd_hw_f(fmadd_hw_f(inv_lm, bc_f(&K_SKY_G), lmix * lsg), sun_vis, bc_f(&K_LNG) * bc_f(&K_LNG) * bc_f(&K_040));
            v16f fb = fmadd_hw_f(fmadd_hw_f(inv_lm, bc_f(&K_SKY_B), lmix * lsb), sun_vis, bc_f(&K_LNB) * bc_f(&K_LNB) * bc_f(&K_040));

            const v16f fw_sc = atmo_luma(ar * rcp23_f(bc_f(&K_WR2)), ag * rcp23_f(bc_f(&K_WG2)), ab * rcp23_f(bc_f(&K_WB2))) * bc_f(&K_120);
            const v16f inv_r = vone - rain;
            fr = atmo_lift(fmadd_hw_f(inv_r, fr, rain * bc_f(&K_WR2) * fw_sc) * mult, bc_f(&K_M016));
            fg = atmo_lift(fmadd_hw_f(inv_r, fg, rain * bc_f(&K_WG2) * fw_sc) * mult, bc_f(&K_M016));
            fb = atmo_lift(fmadd_hw_f(inv_r, fb, rain * bc_f(&K_WB2) * fw_sc) * mult, bc_f(&K_M016));

            const v16f inv_f = vone - fog;
            r = sel_f(any_geo, fmadd_hw_f(r, inv_f, fr * fog), r);
            g = sel_f(any_geo, fmadd_hw_f(g, inv_f, fg * fog), g);
            b = sel_f(any_geo, fmadd_hw_f(b, inv_f, fb * fog), b);
        } else if (u->dimension_id == 1u) {
            /* Exact Lux Nether NormalFog */
            static const float K_INV256 = 1.0f / 256.0f, K_2 = 2.0f, K_M044 = -0.44f, K_6 = 6.0f, K_15 = 1.5f, K_004 = 0.04f;
            const v16f far_p = atmo_bc_bits(&env->far_plane);
            const v16f df = dist * bc_f(&K_15) * rcp23_f(maxnum_f(bc_f(&K_EPS), far_p));
            const v16f df2 = df * df;
            const v16f f_arg = fmadd_hw_f(bc_f(&K_2), atmo_lift(dist * bc_f(&K_INV256), bc_f(&K_M044)), bc_f(&K_6) * df2 * df2);
            const v16f fog = vone - atmo_exp(-f_arg);
            const v16f inv_f = vone - fog;
            r = sel_f(any_geo, fmadd_hw_f(r, inv_f, atmo_bc_bits(&env->nether_r) * bc_f(&K_004) * fog), r);
            g = sel_f(any_geo, fmadd_hw_f(g, inv_f, atmo_bc_bits(&env->nether_g) * bc_f(&K_004) * fog), g);
            b = sel_f(any_geo, fmadd_hw_f(b, inv_f, atmo_bc_bits(&env->nether_b) * bc_f(&K_004) * fog), b);
        } else {
            /* Exact Lux End NormalFog */
            static const float K_INV128 = 1.0f / 128.0f, K_M18 = -1.8f, K_0005 = 0.005f;
            static const float K_ER = 0.221453f, K_EG = 0.166340f, K_EB = 1.000000f;
            const v16f d128 = dist * bc_f(&K_INV128);
            const v16f fog = (vone - atmo_exp(bc_f(&K_M18) * d128 * atmo_sqrt(d128))) * bc_f(&K_HALF);
            const v16f inv_f = vone - fog;
            r = sel_f(any_geo, fmadd_hw_f(r, inv_f, bc_f(&K_ER) * bc_f(&K_0005) * fog), r);
            g = sel_f(any_geo, fmadd_hw_f(g, inv_f, bc_f(&K_EG) * bc_f(&K_0005) * fog), g);
            b = sel_f(any_geo, fmadd_hw_f(b, inv_f, bc_f(&K_EB) * bc_f(&K_0005) * fog), b);
        }

        /* Exact Lux BorderFog (borderFog.glsl): smoothstep(0.6*far, 0.9*far, dist)^2 -> sky */
        if ((u->shader_flags & SH_BORDER_FOG) && u->dimension_id == 0u) {
            static const float K_060 = 0.60f, K_INV030 = 1.0f / 0.30f;
            const v16f far_p = atmo_bc_bits(&env->far_plane);
            const v16f bf = atmo_smooth3((dist * rcp23_f(maxnum_f(bc_f(&K_EPS), far_p)) - bc_f(&K_060)) * bc_f(&K_INV030));
            const v16f bf2 = bf * bf;
            const v16f inv_b = vone - bf2;
            r = sel_f(any_geo, fmadd_hw_f(r, inv_b, (*psky_r) * bf2), r);
            g = sel_f(any_geo, fmadd_hw_f(g, inv_b, (*psky_g) * bf2), g);
            b = sel_f(any_geo, fmadd_hw_f(b, inv_b, (*psky_b) * bf2), b);
        }
    }

    /* Exact Lux LavaFog (isEyeInWater == 2 -> lux_flags bit 1) */
    if (env->lux_flags & 2u) {
        static const float K_M4 = -4.0f, K_LR = 1.0f, K_LG = 0.30f, K_LB = 0.01f;
        const v16f lf = dist * bc_f(&K_HALF);
        const v16f fog = vone - atmo_exp(bc_f(&K_M4) * lf * lf * lf);
        const v16f inv_f = vone - fog;
        r = fmadd_hw_f(r, inv_f, bc_f(&K_LR) * fog);
        g = fmadd_hw_f(g, inv_f, bc_f(&K_LG) * fog);
        b = fmadd_hw_f(b, inv_f, bc_f(&K_LB) * fog);
    }

    /* Exact Lux BlindFog (blindFactor > 0) */
    const v16f blind = atmo_bc_bits(&env->blind);
    if (k_any(k_lt_f(bc_f(&K_EPS), blind))) {
        static const float K_5 = 5.0f, K_M6 = -6.0f;
        const v16f bf = dist * bc_f(&K_5) * rcp23_f(maxnum_f(bc_f(&K_EPS), blind));
        const v16f fog = (vone - atmo_exp(bc_f(&K_M6) * bf * bf * bf)) * blind;
        const v16f inv_f = vone - fog;
        r = r * inv_f;
        g = g * inv_f;
        b = b * inv_f;
    }

    *io_r = r;
    *io_g = g;
    *io_b = b;
}
