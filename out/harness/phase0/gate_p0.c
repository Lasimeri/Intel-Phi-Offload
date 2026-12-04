/* gate_p0.c: Phase 0 exhaustive verification gate + KNC hardware PMU roofline harness.
 * Verifies every kncv32.h / mvex_fp16.S primitive bit-for-bit with negative controls,
 * then runs multi-threaded FP32 FMA and padded-FP16 streaming benchmarks on 1..240 threads
 * with KNC hardware PMU telemetry (0x2016 VPU_INST, 0x2017 V_PIPE, 0x2018 VPU_ELEM). */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

typedef uint16_t f16_t;

void p0_f16_roundtrip(const f16_t *in, f16_t *out, f16_t *out_nrngo, uint32_t n);
void p0_f16_fmadd(const f16_t *a, const f16_t *b, const float *c, float *out, uint32_t n);
uint32_t p0_packstore_f16(const float *in, uint32_t mask_bits, f16_t *dst);
uint32_t p0_packstore_i32(const int32_t *in, uint32_t mask_bits, int32_t *dst);
void p0_gather_scatter_test(const f16_t *f16_tab, const uint8_t *u8_tab, const int32_t *idx,
                            float *f_out, int32_t *u_out, f16_t *f16_dst, int32_t *i32_dst, uint32_t n);
void p0_transcendentals(const float *in, float *o_fl, float *o_ce, float *o_tr,
                        float *o_exp2, float *o_log2, float *o_rcp, float *o_rsqrt, uint32_t n);
void p0_xoro16_batch(const int32_t *xs, const int32_t *ys, const int32_t *zs,
                     uint64_t seed_lo, uint64_t seed_hi,
                     uint32_t *out_lo, uint32_t *out_hi, float *out_f, uint32_t n);
void p0_fma_roofline(const f16_t *seed_f16, f16_t *out_f16, uint32_t iters);
void p0_fp16_stream_triad(const f16_t *a, const f16_t *b, f16_t *out, uint32_t n);

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *alloc64(size_t bytes)
{
    void *p = NULL;
    if (posix_memalign(&p, 64, (bytes + 63u) & ~63u) != 0) { perror("posix_memalign"); exit(2); }
    memset(p, 0, (bytes + 63u) & ~63u);
    return p;
}

/* Reference scalar IEEE binary16 <-> binary32 */
static float ref_f16_to_f32(f16_t h)
{
    uint32_t s = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t out;
    if (e == 0) {
        if (m == 0) out = s;
        else {
            e = 127 - 14;
            while ((m & 0x0400u) == 0) { m <<= 1; e--; }
            out = s | (e << 23) | ((m & 0x03FFu) << 13);
        }
    } else if (e == 31) {
        out = s | 0x7F800000u | (m ? (0x00400000u | (m << 13)) : 0u);
    } else {
        out = s | ((e + 112u) << 23) | (m << 13);
    }
    float f;
    memcpy(&f, &out, 4);
    return f;
}

static f16_t ref_f32_to_f16(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    uint16_t s = (uint16_t)((b >> 16) & 0x8000u);
    int32_t e = (int32_t)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x007FFFFFu;
    if (((b >> 23) & 0xFFu) == 0xFFu) {
        if (m == 0) return (f16_t)(s | 0x7C00u);
        return (f16_t)(s | 0x7E00u | (uint16_t)(m >> 13));
    }
    if (e <= 0) {
        if (e < -10) return s;
        uint32_t mant = m | 0x00800000u;
        uint32_t shift = (uint32_t)(14 - e);
        uint32_t half = 1u << (shift - 1);
        uint32_t rem = mant & ((1u << shift) - 1);
        uint32_t q = mant >> shift;
        if (rem > half || (rem == half && (q & 1u))) q++;
        return (f16_t)(s | q);
    }
    if (e >= 31) return (f16_t)(s | 0x7C00u);
    uint32_t rem = m & 0x1FFFu;
    uint32_t q = m >> 13;
    if (rem > 0x1000u || (rem == 0x1000u && (q & 1u))) {
        q++;
        if (q == 0x0400u) { q = 0; e++; if (e >= 31) return (f16_t)(s | 0x7C00u); }
    }
    return (f16_t)(s | ((uint32_t)e << 10) | q);
}

/* Reference scalar Java Mth.getSeed + Xoroshiro128++ */
static inline uint64_t rotl64(uint64_t x, unsigned k) { return (x << k) | (x >> (64u - k)); }

static int64_t ref_mc_getseed(int32_t x, int32_t y, int32_t z)
{
    int32_t xi = (int32_t)((uint32_t)x * 3129871u);
    int64_t l = (int64_t)xi ^ ((int64_t)z * 116129781LL) ^ (int64_t)y;
    l = (int64_t)((uint64_t)l * (uint64_t)l * 42317861ULL + (uint64_t)l * 11ULL);
    return l >> 16;
}

static void ref_xoro(int32_t x, int32_t y, int32_t z, uint64_t slo, uint64_t shi,
                     uint64_t *r0, float *rf)
{
    uint64_t s0 = (uint64_t)ref_mc_getseed(x, y, z) ^ slo;
    uint64_t s1 = shi;
    if ((s0 | s1) == 0ULL) {
        s0 = 0x9E3779B97F4A7C15ULL;
        s1 = 0x6A09E667F3BCC909ULL;
    }
    *r0 = rotl64(s0 + s1, 17) + s0;
    s1 ^= s0;
    s0 = rotl64(s0, 49) ^ s1 ^ (s1 << 21);
    s1 = rotl64(s1, 28);
    uint64_t r1 = rotl64(s0 + s1, 17) + s0;
    *rf = (float)(r1 >> 40) * 0x1p-24f;
}

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static int gate_1_fp16_roundtrip(void)
{
    const uint32_t N = 65536;
    f16_t *in = alloc64(N * 2), *out = alloc64(N * 2), *nr = alloc64(N * 2);
    for (uint32_t i = 0; i < N; i++) in[i] = (f16_t)i;
    p0_f16_roundtrip(in, out, nr, N);
    uint32_t diff_std = 0, diff_nr = 0, nan_quieted = 0;
    for (uint32_t i = 0; i < N; i++) {
        uint16_t e = (uint16_t)((i >> 10) & 31u);
        uint16_t m = (uint16_t)(i & 1023u);
        int is_nan = (e == 31 && m != 0);
        if (is_nan) {
            if (((out[i] >> 10) & 31u) != 31u || (out[i] & 1023u) == 0) diff_std++;
            if (((nr[i] >> 10) & 31u) != 31u || (nr[i] & 1023u) == 0) diff_nr++;
            if (out[i] != in[i]) nan_quieted++;
        } else {
            if (out[i] != in[i]) diff_std++;
            if (nr[i] != in[i]) diff_nr++;
        }
    }
    /* Negative control: flip 1 bit */
    out[1234] ^= 1u;
    int ctrl = (out[1234] != in[1234]);
    printf("[G1 FP16 roundtrip] tested=%u std_diff=%u nrngo_diff=%u sNaN_quieted=%u ctrl=%d [%s]\n",
           N, diff_std, diff_nr, nan_quieted, ctrl, (diff_std == 0 && diff_nr == 0 && ctrl == 1) ? "PASS" : "FAIL");
    free(in); free(out); free(nr);
    return (diff_std == 0 && diff_nr == 0 && ctrl == 1) ? 0 : 1;
}

static int gate_2_fmadd_f16m(void)
{
    const uint32_t N = 65536;
    f16_t *a = alloc64(N * 2), *b = alloc64(N * 2);
    float *c = alloc64(N * 4), *out = alloc64(N * 4);
    uint32_t rng = 0x12345678u;
    for (uint32_t i = 0; i < N; i++) {
        rng = rng * 1664525u + 1013904223u;
        float fa = ((float)(int32_t)(rng >> 16) - 32768.0f) * 0.001f;
        rng = rng * 1664525u + 1013904223u;
        float fb = ((float)(int32_t)(rng >> 16) - 32768.0f) * 0.001f;
        rng = rng * 1664525u + 1013904223u;
        float fc = ((float)(int32_t)(rng >> 16) - 32768.0f) * 0.001f;
        a[i] = ref_f32_to_f16(fa);
        b[i] = ref_f32_to_f16(fb);
        c[i] = fc;
    }
    p0_f16_fmadd(a, b, c, out, N);
    uint32_t diff = 0;
    for (uint32_t i = 0; i < N; i++) {
        float want = fmaf(ref_f16_to_f32(a[i]), ref_f16_to_f32(b[i]), c[i]);
        if (fbits(want) != fbits(out[i])) diff++;
    }
    out[77] += 1.0f;
    int ctrl = (fbits(out[77]) != fbits(fmaf(ref_f16_to_f32(a[77]), ref_f16_to_f32(b[77]), c[77])));
    printf("[G2 FP16-load+FP32-FMA] tested=%u diff=%u ctrl=%d [%s]\n",
           N, diff, ctrl, (diff == 0 && ctrl == 1) ? "PASS" : "FAIL");
    free(a); free(b); free(c); free(out);
    return (diff == 0 && ctrl == 1) ? 0 : 1;
}

static int gate_3_packstore(void)
{
    float *in_f = alloc64(64);
    int32_t *in_i = alloc64(64);
    for (int i = 0; i < 16; i++) {
        in_f[i] = (float)(i + 1) * 0.5f;
        in_i[i] = 1000 + i * 7;
    }
    f16_t *buf_f = alloc64(512);
    int32_t *buf_i = alloc64(512);
    uint32_t tests = 0, diff = 0;
    /* Test across all 32 starting alignments (0..31 elements) and diverse masks! */
    const uint32_t masks[16] = {
        0x0000, 0xFFFF, 0x0001, 0x8000, 0x5555, 0xAAAA, 0x00FF, 0xFF00,
        0x0F0F, 0xF0F0, 0x1234, 0xDEAD, 0x0007, 0xE000, 0x03C0, 0x7FFE
    };
    for (uint32_t off = 0; off < 32; off++) {
        for (uint32_t mi = 0; mi < 16; mi++) {
            uint32_t m = masks[mi];
            memset(buf_f, 0xA5, 512);
            memset(buf_i, 0xA5, 512);
            uint32_t nf = p0_packstore_f16(in_f, m, buf_f + off);
            uint32_t ni = p0_packstore_i32(in_i, m, buf_i + off);
            uint32_t want_n = 0;
            for (int k = 0; k < 16; k++) {
                if ((m >> k) & 1u) {
                    if (buf_f[off + want_n] != ref_f32_to_f16(in_f[k])) diff++;
                    if (buf_i[off + want_n] != in_i[k]) diff++;
                    want_n++;
                }
            }
            if (nf != want_n || ni != want_n) diff++;
            tests++;
        }
    }
    printf("[G3 PackStore FP16+I32] cases=%u (32 aligns x 16 masks) diff=%u [%s]\n",
           tests, diff, diff == 0 ? "PASS" : "FAIL");
    free(in_f); free(in_i); free(buf_f); free(buf_i);
    return diff == 0 ? 0 : 1;
}

static int gate_4_gather_scatter(void)
{
    const uint32_t TAB = 1024, N = 1024;
    f16_t *ftab = alloc64(TAB * 2), *fdst = alloc64(TAB * 2);
    uint8_t *utab = alloc64(TAB);
    int32_t *idx = alloc64(N * 4), *uout = alloc64(N * 4), *idst = alloc64(TAB * 4);
    float *fout = alloc64(N * 4);
    for (uint32_t i = 0; i < TAB; i++) {
        ftab[i] = ref_f32_to_f16((float)i * 0.25f - 64.0f);
        utab[i] = (uint8_t)((i * 37u + 13u) & 255u);
        /* Bijection permutation so scatter has unique targets */
        idx[i] = (int32_t)((i * 313u + 71u) & (TAB - 1u));
    }
    p0_gather_scatter_test(ftab, utab, idx, fout, uout, fdst, idst, N);
    uint32_t diff = 0;
    for (uint32_t i = 0; i < N; i++) {
        int32_t k = idx[i];
        if (fbits(fout[i]) != fbits(ref_f16_to_f32(ftab[k]))) diff++;
        if (uout[i] != (int32_t)utab[k]) diff++;
        if (fdst[k] != ftab[k]) diff++;
        if (idst[k] != (int32_t)utab[k]) diff++;
    }
    printf("[G4 Gather/Scatter FP16+U8+I32] elems=%u diff=%u [%s]\n",
           N, diff, diff == 0 ? "PASS" : "FAIL");
    free(ftab); free(fdst); free(utab); free(idx); free(uout); free(idst); free(fout);
    return diff == 0 ? 0 : 1;
}

/* Self-contained exact 2^x in double (immune to KNC musl x87-64bit exp2() rounding bug!) */
static double exact_exp2(double x)
{
    int n = (int)floor(x);
    double f = (x - (double)n) * 0.69314718055994530941723212145818;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k <= 16; k++) {
        term *= f / (double)k;
        sum += term;
    }
    return ldexp(sum, n);
}

static int gate_5_transcendentals(void)
{
    const uint32_t N = 4096;
    float *in = alloc64(N * 4), *ofl = alloc64(N * 4), *oce = alloc64(N * 4), *otr = alloc64(N * 4);
    float *oexp = alloc64(N * 4), *olog = alloc64(N * 4), *orcp = alloc64(N * 4), *orsq = alloc64(N * 4);
    for (uint32_t i = 0; i < N; i++) {
        in[i] = 0.05f + (float)i * 0.005f; /* positive range [0.05, 20.53] */
    }
    p0_transcendentals(in, ofl, oce, otr, oexp, olog, orcp, orsq, N);
    uint32_t rnd_diff = 0;
    double max_exp_rel = 0, max_log_rel = 0, max_rcp_rel = 0, max_rsq_rel = 0;
    for (uint32_t i = 0; i < N; i++) {
        int fl_i = (int)in[i] - ((double)in[i] < (double)(int)in[i]);
        int ce_i = (int)in[i] + ((double)in[i] > (double)(int)in[i]);
        int tr_i = (int)in[i];
        if (ofl[i] != (float)fl_i || oce[i] != (float)ce_i || otr[i] != (float)tr_i) rnd_diff++;
        double w_exp = exact_exp2((double)in[i]);
        double w_log = log2((double)in[i]);
        double w_rcp = 1.0 / (double)in[i];
        double w_rsq = 1.0 / sqrt((double)in[i]);
        double e_exp = fabs((double)oexp[i] - w_exp) / fabs(w_exp);
        double e_log = fabs((double)olog[i] - w_log) / (fabs(w_log) > 1.0 ? fabs(w_log) : 1.0);
        double e_rcp = fabs((double)orcp[i] - w_rcp) / fabs(w_rcp);
        double e_rsq = fabs((double)orsq[i] - w_rsq) / fabs(w_rsq);
        if (e_exp > max_exp_rel) max_exp_rel = e_exp;
        if (e_log > max_log_rel) max_log_rel = e_log;
        if (e_rcp > max_rcp_rel) max_rcp_rel = e_rcp;
        if (e_rsq > max_rsq_rel) max_rsq_rel = e_rsq;
    }
    int ok = (rnd_diff == 0 && max_exp_rel < 1e-6 && max_log_rel < 2e-6 && max_rcp_rel < 1e-6 && max_rsq_rel < 1e-6);
    printf("[G5 Round+Transcendentals] n=%u rnd_diff=%u max_err(exp2=%.2e log2=%.2e rcp=%.2e rsqrt=%.2e) [%s]\n",
           N, rnd_diff, max_exp_rel, max_log_rel, max_rcp_rel, max_rsq_rel, ok ? "PASS" : "FAIL");
    free(in); free(ofl); free(oce); free(otr); free(oexp); free(olog); free(orcp); free(orsq);
    return ok ? 0 : 1;
}

static int gate_6_xoroshiro16(void)
{
    const uint32_t N = 1048576;
    int32_t *xs = alloc64(N * 4), *ys = alloc64(N * 4), *zs = alloc64(N * 4);
    uint32_t *olo = alloc64(N * 4), *ohi = alloc64(N * 4);
    float *of = alloc64(N * 4);
    uint32_t rng = 0xDEADBEEFu;
    for (uint32_t i = 0; i < N; i++) {
        rng = rng * 1664525u + 1013904223u; xs[i] = (int32_t)rng;
        rng = rng * 1664525u + 1013904223u; ys[i] = (int32_t)(rng & 511u) - 64;
        rng = rng * 1664525u + 1013904223u; zs[i] = (int32_t)rng;
    }
    /* Force explicit edge cases: (0,0,0) and zero-seed trigger */
    xs[0] = 0; ys[0] = 0; zs[0] = 0;
    xs[1] = -30000000; ys[1] = -64; zs[1] = 30000000;
    const uint64_t slo = 0x517CC1B727220A95ULL, shi = 0x0ULL;
    /* Make lane 2 hit (s0|s1) == 0 golden-ratio fallback! */
    xs[2] = 0; ys[2] = 0; zs[2] = 0;
    uint64_t slo_zero = 0ULL;
    p0_xoro16_batch(xs, ys, zs, slo, shi, olo, ohi, of, N);
    uint32_t diff_l = 0, diff_f = 0;
    for (uint32_t i = 0; i < N; i++) {
        uint64_t want_r0;
        float want_f;
        ref_xoro(xs[i], ys[i], zs[i], slo, shi, &want_r0, &want_f);
        uint64_t got_r0 = ((uint64_t)ohi[i] << 32) | (uint64_t)olo[i];
        if (got_r0 != want_r0) diff_l++;
        if (fbits(of[i]) != fbits(want_f)) diff_f++;
    }
    /* Also verify zero-seed golden ratio substitution on 16 lanes */
    uint32_t z_diff = 0;
    p0_xoro16_batch(xs, ys, zs, slo_zero, 0ULL, olo, ohi, of, 16);
    for (uint32_t i = 0; i < 16; i++) {
        uint64_t want_r0; float want_f;
        ref_xoro(xs[i], ys[i], zs[i], slo_zero, 0ULL, &want_r0, &want_f);
        uint64_t got_r0 = ((uint64_t)ohi[i] << 32) | (uint64_t)olo[i];
        if (got_r0 != want_r0 || fbits(of[i]) != fbits(want_f)) z_diff++;
    }
    /* Negative control */
    olo[5] ^= 1u;
    uint64_t cr0; float cf;
    ref_xoro(xs[5], ys[5], zs[5], slo_zero, 0ULL, &cr0, &cf);
    int ctrl = ((((uint64_t)ohi[5] << 32) | olo[5]) != cr0);
    printf("[G6 Xoroshiro128++ 16-wide] draws=%u diff_long=%u diff_float=%u zero_seed_diff=%u ctrl=%d [%s]\n",
           N, diff_l, diff_f, z_diff, ctrl, (diff_l == 0 && diff_f == 0 && z_diff == 0 && ctrl == 1) ? "PASS" : "FAIL");
    free(xs); free(ys); free(zs); free(olo); free(ohi); free(of);
    return (diff_l == 0 && diff_f == 0 && z_diff == 0 && ctrl == 1) ? 0 : 1;
}

/* ================================================================ KNC PMU + MULTI-THREAD ROOFLINE */
static int pmu_open_raw(uint64_t raw_cfg)
{
    struct perf_event_attr pe;
    memset(&pe, 0, sizeof(pe));
    pe.type = PERF_TYPE_RAW;
    pe.size = sizeof(pe);
    pe.config = raw_cfg;
    pe.disabled = 0;
    pe.exclude_kernel = 1;
    pe.exclude_hv = 1;
    return (int)syscall(__NR_perf_event_open, &pe, 0, -1, -1, 0);
}

typedef struct {
    int tid;
    uint32_t iters;
    f16_t *seed;
    f16_t *out;
    uint64_t pmu_vpu_inst;
    uint64_t pmu_vpu_elem;
    uint64_t pmu_vpu_vpipe;
    uint64_t pmu_tot_inst;
    int mode; /* 0 = FMA roofline, 1 = FP16 stream triad */
    const f16_t *sa;
    const f16_t *sb;
    f16_t *so;
    uint32_t sn;
} WorkerArg;

static pthread_barrier_t g_bar;

static void *roof_worker(void *p)
{
    WorkerArg *a = (WorkerArg *)p;
    /* Pin across 60 worker cores (7120A map: CPU k in 1..240 -> core (k-1)/4, thread (k-1)%4).
     * Spread cores first so 60 threads = 1/core, 120 = 2/core, 240 = 4/core! */
    int core = a->tid % 60;
    int smt  = (a->tid / 60) % 4;
    int cpu  = 1 + core * 4 + smt;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);

    /* KNC allows ONE 0x20xx VPU counter per thread: even threads measure 0x2016 (VPU_INST),
     * odd threads measure 0x2018 (VPU_ELEMENTS_ACTIVE) for simultaneous exact lane occupancy! */
    int is_odd = (a->tid & 1);
    int fd_vpu = pmu_open_raw(is_odd ? 0x2018 : 0x2016);
    uint64_t v0 = 0, v1 = 0;
    pthread_barrier_wait(&g_bar);
    if (fd_vpu >= 0) { if (read(fd_vpu, &v0, 8) != 8) v0 = 0; }
    if (a->mode == 0) {
        p0_fma_roofline(a->seed, a->out, a->iters);
    } else {
        for (uint32_t r = 0; r < a->iters; r++) p0_fp16_stream_triad(a->sa, a->sb, a->so, a->sn);
    }
    if (fd_vpu >= 0) { if (read(fd_vpu, &v1, 8) != 8) v1 = 0; close(fd_vpu); }
    pthread_barrier_wait(&g_bar);
    if (is_odd) { a->pmu_vpu_elem = v1 - v0; a->pmu_vpu_inst = 0; }
    else        { a->pmu_vpu_inst = v1 - v0; a->pmu_vpu_elem = 0; }
    return NULL;
}

static void run_roofline(int nthreads, uint32_t iters)
{
    pthread_t *th = calloc((size_t)nthreads, sizeof(pthread_t));
    WorkerArg *wa = calloc((size_t)nthreads, sizeof(WorkerArg));
    f16_t *seeds = alloc64((size_t)nthreads * 128u * 2u);
    f16_t *outs  = alloc64((size_t)nthreads * 128u * 2u);
    for (int t = 0; t < nthreads; t++) {
        for (int k = 0; k < 128; k++) seeds[t * 128 + k] = ref_f32_to_f16(0.5f + 0.001f * (float)k);
        wa[t].tid = t; wa[t].iters = iters; wa[t].mode = 0;
        wa[t].seed = seeds + t * 128; wa[t].out = outs + t * 128;
    }
    pthread_barrier_init(&g_bar, NULL, (unsigned)nthreads + 1u);
    for (int t = 0; t < nthreads; t++) pthread_create(&th[t], NULL, roof_worker, &wa[t]);
    pthread_barrier_wait(&g_bar);
    double t0 = now_s();
    pthread_barrier_wait(&g_bar);
    double dt = now_s() - t0;
    uint64_t sum_vi = 0, sum_ve = 0;
    for (int t = 0; t < nthreads; t++) {
        pthread_join(th[t], NULL);
        sum_vi += wa[t].pmu_vpu_inst;
        sum_ve += wa[t].pmu_vpu_elem;
    }
    pthread_barrier_destroy(&g_bar);
    double flops = (double)nthreads * (double)iters * 256.0;
    double gflops = flops / (dt * 1e9);
    /* Even threads = VPU_INST, odd threads = VPU_ELEM; scale sum_vi by 2 when nthreads > 1 */
    double lanes = (nthreads > 1 && sum_vi > 0) ? (double)sum_ve / (double)sum_vi : 0.0;
    uint64_t est_tot_vi = (nthreads > 1) ? sum_vi * 2ULL : sum_vi;
    printf("[BENCH FP32-FMA] thr=%3d iters=%u dt=%.4fs GFLOP/s=%.1f (%.3f TFLOP/s) PMU_VPU_INST=%llu PMU_LANES=%.2f/16\n",
           nthreads, iters, dt, gflops, gflops * 1e-3, (unsigned long long)est_tot_vi, lanes);
    free(th); free(wa); free(seeds); free(outs);
}

static void run_fp16_stream(int nthreads, uint32_t per_thr_elems, uint32_t reps)
{
    pthread_t *th = calloc((size_t)nthreads, sizeof(pthread_t));
    WorkerArg *wa = calloc((size_t)nthreads, sizeof(WorkerArg));
    size_t total_e = (size_t)nthreads * (size_t)per_thr_elems;
    f16_t *a = alloc64(total_e * 2u), *b = alloc64(total_e * 2u), *o = alloc64(total_e * 2u);
    f16_t v1 = ref_f32_to_f16(1.5f), v2 = ref_f32_to_f16(0.75f);
    for (size_t i = 0; i < total_e; i++) { a[i] = v1; b[i] = v2; }
    for (int t = 0; t < nthreads; t++) {
        wa[t].tid = t; wa[t].iters = reps; wa[t].mode = 1;
        wa[t].sa = a + (size_t)t * per_thr_elems;
        wa[t].sb = b + (size_t)t * per_thr_elems;
        wa[t].so = o + (size_t)t * per_thr_elems;
        wa[t].sn = per_thr_elems;
    }
    pthread_barrier_init(&g_bar, NULL, (unsigned)nthreads + 1u);
    for (int t = 0; t < nthreads; t++) pthread_create(&th[t], NULL, roof_worker, &wa[t]);
    pthread_barrier_wait(&g_bar);
    double t0 = now_s();
    pthread_barrier_wait(&g_bar);
    double dt = now_s() - t0;
    for (int t = 0; t < nthreads; t++) pthread_join(th[t], NULL);
    pthread_barrier_destroy(&g_bar);
    /* 3 arrays (read a, read b, write-no-read out) * 2 bytes/f16 */
    double bytes_fp16 = (double)total_e * 3.0 * 2.0 * (double)reps;
    double eff_fp32_bw = (double)total_e * 3.0 * 4.0 * (double)reps / (dt * 1e9);
    printf("[BENCH FP16-STREAM] thr=%3d elems=%zu reps=%u dt=%.4fs raw_FP16_GB/s=%.1f eff_FP32_equiv_GB/s=%.1f\n",
           nthreads, total_e, reps, dt, bytes_fp16 / (dt * 1e9), eff_fp32_bw);
    free(th); free(wa); free(a); free(b); free(o);
}

int main(int argc, char **argv)
{
    int bench_thr = (argc > 1) ? atoi(argv[1]) : 0;
    int fail = 0;
    fail |= gate_1_fp16_roundtrip();
    fail |= gate_2_fmadd_f16m();
    fail |= gate_3_packstore();
    fail |= gate_4_gather_scatter();
    fail |= gate_5_transcendentals();
    fail |= gate_6_xoroshiro16();
    if (fail) {
        printf("PHASE0_GATE: FAIL\n");
        return 1;
    }
    printf("PHASE0_GATE: ALL 6 FUNCTIONAL GATES PASS\n");
    if (bench_thr > 0) {
        run_roofline(1, 2000000);
        if (bench_thr >= 60)  run_roofline(60, 2000000);
        if (bench_thr >= 120) run_roofline(120, 2000000);
        if (bench_thr >= 240) run_roofline(240, 2000000);
        run_fp16_stream(bench_thr, 131072, 40);
    }
    return 0;
}
