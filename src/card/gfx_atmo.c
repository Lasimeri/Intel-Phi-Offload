/* gfx_atmo.c: Pure 512-Bit MVEX Atmospheric Sky Dome, Minimax Trig, Celestial Bodies
 * (Sun, Moon, Starfield, Nether Crimson, End Nebula), and Volumetric 3D Cloud Layer.
 *
 * 100% 16-lane FP32/INT32 KNC MVEX (vfmadd231ps, vexp223ps, vrcp23ps, vrsqrt23ps).
 * 0 x87, 0 FP64 (*pd), 0 host SSE/AVX, 0 libc, freestanding. */
#include "gfx_mvex.h"

static inline v16f atmo_bc_bits(const uint32_t *p) { return (v16f)bc_i((const int32_t *)p); }

static inline v16f atmo_abs_f(v16f x)
{
    static const int32_t KABS = 0x7FFFFFFF;
    return (v16f)((v16i)x & bc_i(&KABS));
}

/* Branchless 16-lane minimax sin(x) in pure 512-bit MVEX (< 2e-4 max error across full domain).
 * Uses triangle-wave range reduction to [-pi/2, pi/2] followed by 3-term odd Horner polynomial. */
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

    /* t in [0, 1) */
    const v16f u = fmadd_hw_f(x, bc_f(&K_INV2PI), bc_f(&K_QUART));
    const v16f f = u - floor_f(u);
    const v16f t2 = bc_f(&K_TWO) * bc_f(&K_HALF) - atmo_abs_f(fmadd_hw_f(f, bc_f(&K_FOUR), -bc_f(&K_TWO)));
    const v16f a  = t2 * (bc_f(&K_PI) * bc_f(&K_HALF));
    const v16f a2 = a * a;
    const v16f p  = fmadd_hw_f(a2, fmadd_hw_f(a2, bc_f(&K_C7), bc_f(&K_C5)), bc_f(&K_C3));
    return fmadd_hw_f(a * a2, p, a);
}

void gfx_sin_v(const v16f *x, v16f *out)
{
    *out = gfx_sin_inline(*x);
}

void gfx_cos_v(const v16f *x, v16f *out)
{
    static const float K_HALF_PI = 1.57079632679f;
    *out = gfx_sin_inline(*x + bc_f(&K_HALF_PI));
}

/* Fast 2D value noise in 512-bit MVEX for volumetric 3D clouds (zero memory gathers!). */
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
    static const float K_THREE = 3.0f, K_TWO = 2.0f, K_ONE = 1.0f;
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
    (void)K_ONE;
    return fmadd_hw_f(uz, b - a, a);
}

static inline v16f fbm_cloud_f(v16f x, v16f z)
{
    static const float K_HALF = 0.5f, K_QUART = 0.25f, K_TWO = 2.03f, K_FOUR = 4.07f;
    static const float K_OX = 17.3f, K_OZ = 31.7f;
    v16f n = vnoise2d_f(x, z) * bc_f(&K_HALF);
    n = fmadd_hw_f(vnoise2d_f(x * bc_f(&K_TWO) + bc_f(&K_OX), z * bc_f(&K_TWO) + bc_f(&K_OZ)),
                   bc_f(&K_QUART), n);
    n = fmadd_hw_f(vnoise2d_f(x * bc_f(&K_FOUR) - bc_f(&K_OZ), z * bc_f(&K_FOUR) + bc_f(&K_OX)),
                   bc_f(&K_QUART) * bc_f(&K_HALF), n);
    return n;
}

/* Evaluate linear HDR sky color [0..6+] (Overworld Rayleigh+Mie+Sun+Moon+Stars, Nether, End). */
void gfx_eval_sky(const v16f *pdx, const v16f *pdy, const v16f *pdz, const struct gfx_scene_uniforms *u,
                  v16f *out_r, v16f *out_g, v16f *out_b)
{
    const v16f dx = *pdx, dy = *pdy, dz = *pdz;
    static const float K0 = 0.0f, K1 = 1.0f, K_HALF = 0.5f, K_TWO = 2.0f;
    const v16f vz0 = bc_f(&K0), vone = bc_f(&K1);

    if (u->dimension_id == 1u) {
        /* Nether: deep crimson volcanic haze */
        static const float KNR0 = 0.28f, KNG0 = 0.04f, KNB0 = 0.03f;
        static const float KNR1 = 0.10f, KNG1 = 0.015f, KNB1 = 0.015f;
        const v16f t = maxnum_f(vz0, minnum_f(vone, atmo_abs_f(dy)));
        *out_r = fmadd_hw_f(t, bc_f(&KNR1) - bc_f(&KNR0), bc_f(&KNR0));
        *out_g = fmadd_hw_f(t, bc_f(&KNG1) - bc_f(&KNG0), bc_f(&KNG0));
        *out_b = fmadd_hw_f(t, bc_f(&KNB1) - bc_f(&KNB0), bc_f(&KNB0));
        return;
    }
    if (u->dimension_id == 2u) {
        /* The End: deep void purple + procedural starfield */
        static const float KER = 0.035f, KEG = 0.022f, KEB = 0.065f;
        static const float K_SC = 140.0f, K_STHR = 0.985f, K_SVAL = 1.6f;
        const v16i sx = floor_i_f(dx * bc_f(&K_SC));
        const v16i sz = floor_i_f(dz * bc_f(&K_SC) + dy * bc_f(&K_SC));
        const kmask star = k_lt_f(bc_f(&K_STHR), hash2d_f(sx, sz));
        const v16f sv = sel_f(star, bc_f(&K_SVAL), vz0);
        *out_r = bc_f(&KER) + sv * bc_f(&K_HALF);
        *out_g = bc_f(&KEG) + sv * bc_f(&K_HALF);
        *out_b = bc_f(&KEB) + sv;
        return;
    }

    /* Overworld analytical Rayleigh + Mie scattering */
    const v16f zr = atmo_bc_bits(&u->sky_zenith[0]);
    const v16f zg = atmo_bc_bits(&u->sky_zenith[1]);
    const v16f zb = atmo_bc_bits(&u->sky_zenith[2]);
    const v16f hr = atmo_bc_bits(&u->sky_horizon[0]);
    const v16f hg = atmo_bc_bits(&u->sky_horizon[1]);
    const v16f hb = atmo_bc_bits(&u->sky_horizon[2]);

    /* Smooth horizon-to-zenith Rayleigh curve: pow(1 - max(dy, 0), 3) */
    const v16f up = maxnum_f(vz0, dy);
    const v16f inv_up = vone - up;
    const v16f horiz_w = inv_up * inv_up * inv_up;
    const v16f zen_w = vone - horiz_w;

    v16f r = fmadd_hw_f(zen_w, zr, horiz_w * hr);
    v16f g = fmadd_hw_f(zen_w, zg, horiz_w * hg);
    v16f b = fmadd_hw_f(zen_w, zb, horiz_w * hb);

    /* Rain / thunder overcast desaturation */
    const v16f rain = atmo_bc_bits(&u->weather[0]);
    static const float K_OV_R = 0.30f, K_OV_G = 0.34f, K_OV_B = 0.40f, K_RMIX = 0.72f;
    const v16f rm = rain * bc_f(&K_RMIX);
    const v16f day_f = atmo_bc_bits(&u->sun_col[3]);
    const v16f ov_scale = fmadd_hw_f(day_f, bc_f(&K1) - bc_f(&K_HALF) * bc_f(&K_HALF), bc_f(&K_HALF) * bc_f(&K_HALF));
    r = fmadd_hw_f(vone - rm, r, rm * bc_f(&K_OV_R) * ov_scale);
    g = fmadd_hw_f(vone - rm, g, rm * bc_f(&K_OV_G) * ov_scale);
    b = fmadd_hw_f(vone - rm, b, rm * bc_f(&K_OV_B) * ov_scale);

    /* Mie forward-scattering solar aureole + crisp HDR sun disc + moon disc */
    const v16f sx = atmo_bc_bits(&u->sun_dir[0]);
    const v16f sy = atmo_bc_bits(&u->sun_dir[1]);
    const v16f sz = atmo_bc_bits(&u->sun_dir[2]);
    const v16f sr = atmo_bc_bits(&u->sun_col[0]);
    const v16f sg = atmo_bc_bits(&u->sun_col[1]);
    const v16f sb = atmo_bc_bits(&u->sun_col[2]);

    const v16f sdot = fmadd_hw_f(dx, sx, fmadd_hw_f(dy, sy, dz * sz));
    const v16f s_pos = maxnum_f(vz0, sdot);
    /* Mie halo: pow(max(sdot,0), 8) */
    const v16f s2 = s_pos * s_pos;
    const v16f s4 = s2 * s2;
    const v16f s8 = s4 * s4;
    static const float K_MIE = 0.42f, K_SUN_THR = 0.9965f, K_SUN_HDR = 5.5f;
    const v16f clear_sky = vone - rm;
    const v16f mie = s8 * bc_f(&K_MIE) * clear_sky * day_f;
    r = fmadd_hw_f(mie, sr, r);
    g = fmadd_hw_f(mie, sg, g);
    b = fmadd_hw_f(mie, sb, b);

    /* Crisp HDR Sun Disc (> 5.0 linear radiance feeds Host 8-core Bloom!) */
    const kmask in_sun = k_and(k_lt_f(bc_f(&K_SUN_THR), sdot), k_lt_f(vz0, sy));
    const v16f sun_w = sel_f(in_sun, clear_sky * bc_f(&K_SUN_HDR), vz0);
    r = fmadd_hw_f(sun_w, sr, r);
    g = fmadd_hw_f(sun_w, sg, g);
    b = fmadd_hw_f(sun_w, sb, b);

    /* Moon disc opposite sun + procedural starfield at night */
    static const float K_MOON_THR = -0.9970f, K_MR = 1.35f, K_MG = 1.45f, K_MB = 1.80f;
    const kmask in_moon = k_and(k_lt_f(sdot, bc_f(&K_MOON_THR)), k_lt_f(sy, vz0));
    const v16f moon_w = sel_f(in_moon, clear_sky, vz0);
    r = fmadd_hw_f(moon_w, bc_f(&K_MR), r);
    g = fmadd_hw_f(moon_w, bc_f(&K_MG), g);
    b = fmadd_hw_f(moon_w, bc_f(&K_MB), b);

    /* Twinkling night starfield when day_f < 0.35 and looking above horizon */
    static const float K_NTHR = 0.35f, K_STAR_SC = 160.0f, K_STAR_CUT = 0.992f, K_STAR_BR = 1.4f;
    const v16f night_w = maxnum_f(vz0, (bc_f(&K_NTHR) - day_f) * bc_f(&K_TWO)) * clear_sky * maxnum_f(vz0, dy);
    if (k_any(k_lt_f(vz0, night_w))) {
        const v16i stx = floor_i_f(dx * bc_f(&K_STAR_SC) + dy * bc_f(&K_STAR_SC));
        const v16i stz = floor_i_f(dz * bc_f(&K_STAR_SC) - dy * bc_f(&K_STAR_SC));
        const v16f sh  = hash2d_f(stx, stz);
        const kmask is_st = k_lt_f(bc_f(&K_STAR_CUT), sh);
        const v16f st_v = sel_f(is_st, night_w * bc_f(&K_STAR_BR), vz0);
        r = r + st_v;
        g = g + st_v;
        b = b + st_v * bc_f(&K_MR);
    }

    *out_r = r;
    *out_g = g;
    *out_b = b;
}

/* Volumetric 3D Cloud Layer Raymarch (4 steps through [cloud_y_min..cloud_y_max] with sun self-shadowing). */
void gfx_eval_clouds(const v16f *pox, const v16f *poy, const v16f *poz,
                     const v16f *pdx, const v16f *pdy, const v16f *pdz,
                     const v16f *phit_dist, kmask is_hit, const struct gfx_scene_uniforms *u,
                     v16f *io_r, v16f *io_g, v16f *io_b)
{
    const v16f ox = *pox, oy = *poy, oz = *poz;
    const v16f dx = *pdx, dy = *pdy, dz = *pdz;
    const v16f hit_dist = *phit_dist;
    if (u->dimension_id != 0u) return;

    static const float K0 = 0.0f, K1 = 1.0f, K_MIN_DY = 0.03f, K_SCALE = 0.0085f;
    static const float K_DRIFT_X = 0.9f, K_DRIFT_Z = 0.35f, K_STEP_SH = 14.0f;
    static const float K_FADE_INV = 1.0f / 750.0f, K_DENS_GAIN = 2.6f, K_ABSORB = 1.65f;
    static const float K_SH_DARK = 0.42f, K_SH_LITE = 1.08f, K_AMBI = 0.35f;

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

    const v16f sx = atmo_bc_bits(&u->sun_dir[0]);
    const v16f sz = atmo_bc_bits(&u->sun_dir[2]);
    const v16f sr = atmo_bc_bits(&u->sun_col[0]);
    const v16f sg = atmo_bc_bits(&u->sun_col[1]);
    const v16f sb = atmo_bc_bits(&u->sun_col[2]);
    const v16f day_f = atmo_bc_bits(&u->sun_col[3]);
    const v16f rain  = atmo_bc_bits(&u->weather[0]);

    /* 4-step volumetric density accumulation */
    static const float K_QUART = 0.25f;
    const v16f dt = (t1 - t0) * bc_f(&K_QUART);
    const v16f sc = bc_f(&K_SCALE);
    const v16f drift_x = wtime * bc_f(&K_DRIFT_X);
    const v16f drift_z = wtime * bc_f(&K_DRIFT_Z);
    /* Rain increases cloud coverage */
    static const float K_RCOV = 0.14f;
    const v16f eff_thr = maxnum_f(bc_f(&K_QUART), cov - rain * bc_f(&K_RCOV));

    v16f trans = vone;
    v16f acc_l = vz0;
    v16f t = fmadd_hw_f(dt, bc_f(&K_QUART) + bc_f(&K_QUART), t0);

    for (int s = 0; s < 4; s++) {
        const v16f px = fmadd_hw_f(dx, t, ox) + drift_x;
        const v16f pz = fmadd_hw_f(dz, t, oz) + drift_z;
        const v16f n  = fbm_cloud_f(px * sc, pz * sc);
        const v16f d  = maxnum_f(vz0, (n - eff_thr) * bc_f(&K_DENS_GAIN));

        /* 1-tap directional sun self-shadowing sample */
        const v16f n_sun = fbm_cloud_f((px + sx * bc_f(&K_STEP_SH)) * sc,
                                       (pz + sz * bc_f(&K_STEP_SH)) * sc);
        const v16f d_sun = maxnum_f(vz0, (n_sun - eff_thr) * bc_f(&K_DENS_GAIN));
        const v16f lit   = maxnum_f(bc_f(&K_SH_DARK), bc_f(&K_SH_LITE) - d_sun * bc_f(&K_ABSORB));

        /* Exponential step transmittance via hardware vexp223ps */
        const v16f alpha = vone - exp2_f(-d * bc_f(&K_ABSORB));
        acc_l = fmadd_hw_f(trans * alpha, lit, acc_l);
        trans = trans * (vone - alpha);
        t = t + dt;
    }

    /* Smooth aerial horizon fade so distant clouds melt seamlessly into the sky */
    const v16f hfade = maxnum_f(vz0, vone - t0 * bc_f(&K_FADE_INV));
    const v16f cov_a = (vone - trans) * hfade;
    const v16f eff_a = sel_f(unoccl, cov_a, vz0);

    /* Cloud color: warm sun-lit tops + cool sky-ambient undersides */
    const v16f hr = atmo_bc_bits(&u->sky_horizon[0]);
    const v16f hg = atmo_bc_bits(&u->sky_horizon[1]);
    const v16f hb = atmo_bc_bits(&u->sky_horizon[2]);
    const v16f cl_r = fmadd_hw_f(acc_l * day_f, sr, hr * bc_f(&K_AMBI) * (vone - trans));
    const v16f cl_g = fmadd_hw_f(acc_l * day_f, sg, hg * bc_f(&K_AMBI) * (vone - trans));
    const v16f cl_b = fmadd_hw_f(acc_l * day_f, sb, hb * bc_f(&K_AMBI) * (vone - trans));

    const v16f inv_a = vone - eff_a;
    *io_r = fmadd_hw_f(*io_r, inv_a, cl_r * hfade);
    *io_g = fmadd_hw_f(*io_g, inv_a, cl_g * hfade);
    *io_b = fmadd_hw_f(*io_b, inv_a, cl_b * hfade);
}
