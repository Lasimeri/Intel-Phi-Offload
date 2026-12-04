/* mvex_audit.c: strict KNC MVEX FP32/INT32 purity gate for .s assembly files.
 * Enforces: 0 x87, 0 FP64 (*pd), 0 host SIMD (SSE/AVX/MMX/CMOV/MFENCE).
 * Reports exact MVEX ALU, FP16 conversion, mask, and scalar control counts. */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t total_insns;
    uint64_t mvex_insns;
    uint64_t mvex_fp16_ops;
    uint64_t mask_insns;
    uint64_t scalar_ctrl;
    uint64_t scalar_alu_warn;
    uint64_t err_x87;
    uint64_t err_fp64;
    uint64_t err_host_simd;
} AuditStats;

static int starts_with(const char *s, const char *p) {
    return strncmp(s, p, strlen(p)) == 0;
}

static int ends_with(const char *s, const char *p) {
    size_t ls = strlen(s), lp = strlen(p);
    return ls >= lp && memcmp(s + ls - lp, p, lp) == 0;
}

static int is_x87(const char *m) {
    static const char *const X87[] = {
        "fld", "fst", "fnst", "fadd", "fsub", "fmul", "fdiv", "fild", "fist",
        "fxch", "fchs", "fabs", "fcom", "fucom", "fsqrt", "frndint", "fprem",
        "fscale", "fxam", "ftst", "finit", "fninit", "fwait", "fclex", "fnclex",
        "fcmov", "ficom", "fiadd", "fisub", "fimul", "fidiv", "fpatan", "fptan",
        "fsin", "fcos", "fsincos", "f2xm1", "fyl2x", "fyl2xp1", NULL
    };
    for (int i = 0; X87[i]; i++) {
        if (starts_with(m, X87[i])) return 1;
    }
    return 0;
}

static int is_fp64_mvex(const char *m) {
    if (m[0] != 'v') return 0;
    /* vpcmpd is 16-lane INT32 compare (not packed double FP64) */
    if (strcmp(m, "vpcmpd") == 0) return 0;
    if (ends_with(m, "pd") || strstr(m, "pd2") || strstr(m, "2pd")) return 1;
    if (strcmp(m, "vbroadcastsd") == 0) return 1;
    return 0;
}

static int is_host_simd(const char *m, const char *rest) {
    if (strstr(rest, "%xmm") || strstr(rest, "%ymm") || strstr(rest, "%mm")) return 1;
    if (starts_with(m, "cmov") || strcmp(m, "mfence") == 0 ||
        strcmp(m, "lfence") == 0 || strcmp(m, "sfence") == 0) return 1;
    static const char *const SSE[] = {
        "movss", "movsd", "addss", "addsd", "subss", "subsd", "mulss", "mulsd",
        "divss", "divsd", "sqrtss", "sqrtsd", "ucomiss", "ucomisd", "comiss",
        "comisd", "cvtss2", "cvtsd2", "cvtsi2ss", "cvtsi2sd", "movaps", "movups",
        "movapd", "movupd", "movdqa", "movdqu", "pxor", "pand", "por", NULL
    };
    for (int i = 0; SSE[i]; i++) {
        if (strcmp(m, SSE[i]) == 0) return 1;
    }
    return 0;
}

static int is_k_mask(const char *m) {
    static const char *const KM[] = {
        "kand", "kor", "knot", "kxor", "kxnor", "kmov", "kortest",
        "kshift", "kmerge", "kconc", NULL
    };
    for (int i = 0; KM[i]; i++) {
        if (starts_with(m, KM[i])) return 1;
    }
    return 0;
}

static int audit_file(const char *path, AuditStats *tot) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 2; }
    AuditStats st;
    memset(&st, 0, sizeof(st));
    char line[2048];
    int ln = 0;
    int in_text = 1;
    while (fgets(line, sizeof(line), f)) {
        ln++;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '\n' || *p == '\r' || *p == '#' || *p == '/') continue;
        if (*p == '.') {
            if (starts_with(p, ".section")) {
                in_text = (strstr(p, ".text") != NULL);
            } else if (starts_with(p, ".text")) {
                in_text = 1;
            } else if (starts_with(p, ".rodata") || starts_with(p, ".data") || starts_with(p, ".bss")) {
                in_text = 0;
            }
            continue;
        }
        if (!in_text) continue;
        /* Skip labels */
        char *colon = strchr(p, ':');
        if (colon) {
            int is_label = 1;
            for (char *q = p; q < colon; q++) {
                if (*q == ' ' || *q == '\t') { is_label = 0; break; }
            }
            if (is_label) continue;
        }
        char mnem[64];
        size_t mi = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && mi + 1 < sizeof(mnem)) {
            mnem[mi++] = (char)tolower((unsigned char)*p++);
        }
        mnem[mi] = '\0';
        if (mi == 0) continue;
        st.total_insns++;

        if (is_x87(mnem)) {
            st.err_x87++;
            fprintf(stderr, "FAIL [x87] %s:%d: %s\n", path, ln, mnem);
        } else if (is_fp64_mvex(mnem)) {
            st.err_fp64++;
            fprintf(stderr, "FAIL [fp64] %s:%d: %s\n", path, ln, mnem);
        } else if (is_host_simd(mnem, p)) {
            st.err_host_simd++;
            fprintf(stderr, "FAIL [host_simd] %s:%d: %s %s", path, ln, mnem, p);
        } else if (mnem[0] == 'v') {
            st.mvex_insns++;
            if (strstr(p, "{float16}") || strstr(p, "CV_F16")) st.mvex_fp16_ops++;
        } else if (is_k_mask(mnem)) {
            st.mask_insns++;
        } else {
            st.scalar_ctrl++;
            if (starts_with(mnem, "imul") || starts_with(mnem, "idiv") || starts_with(mnem, "div")) {
                st.scalar_alu_warn++;
            }
        }
    }
    fclose(f);

    double vpu_pct = st.total_insns ? 100.0 * (double)(st.mvex_insns + st.mask_insns) / (double)st.total_insns : 0.0;
    printf("%-48s tot=%5llu mvex=%5llu (fp16=%4llu) k=%4llu ctrl=%5llu vpu=%5.1f%% x87=%llu fp64=%llu host=%llu\n",
           path,
           (unsigned long long)st.total_insns,
           (unsigned long long)st.mvex_insns,
           (unsigned long long)st.mvex_fp16_ops,
           (unsigned long long)st.mask_insns,
           (unsigned long long)st.scalar_ctrl,
           vpu_pct,
           (unsigned long long)st.err_x87,
           (unsigned long long)st.err_fp64,
           (unsigned long long)st.err_host_simd);

    tot->total_insns += st.total_insns;
    tot->mvex_insns += st.mvex_insns;
    tot->mvex_fp16_ops += st.mvex_fp16_ops;
    tot->mask_insns += st.mask_insns;
    tot->scalar_ctrl += st.scalar_ctrl;
    tot->scalar_alu_warn += st.scalar_alu_warn;
    tot->err_x87 += st.err_x87;
    tot->err_fp64 += st.err_fp64;
    tot->err_host_simd += st.err_host_simd;
    return (st.err_x87 || st.err_fp64 || st.err_host_simd) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <file.s>...\n", argv[0]); return 2; }
    AuditStats tot;
    memset(&tot, 0, sizeof(tot));
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (audit_file(argv[i], &tot) != 0) rc = 1;
    }
    double pct = tot.total_insns ? 100.0 * (double)(tot.mvex_insns + tot.mask_insns) / (double)tot.total_insns : 0.0;
    printf("SUMMARY: tot=%llu mvex=%llu fp16=%llu k=%llu ctrl=%llu vpu=%.1f%% x87=%llu fp64=%llu host=%llu [%s]\n",
           (unsigned long long)tot.total_insns,
           (unsigned long long)tot.mvex_insns,
           (unsigned long long)tot.mvex_fp16_ops,
           (unsigned long long)tot.mask_insns,
           (unsigned long long)tot.scalar_ctrl,
           pct,
           (unsigned long long)tot.err_x87,
           (unsigned long long)tot.err_fp64,
           (unsigned long long)tot.err_host_simd,
           rc == 0 ? "MVEX_AUDIT PASS" : "MVEX_AUDIT FAIL");
    return rc;
}
