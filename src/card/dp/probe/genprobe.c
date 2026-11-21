/* genprobe.c: what the card compiler does with PLAIN vector code (no builtin names an instruction).
 * Each g_ function is one operation on 512-bit values written with the language's own operators or
 * its generic elementwise builtins. kncprobe classify reads the assembly: "vector" means the body is
 * vector instructions only; X87, CALL or scalar mean the compiler fell off the vector unit, and that
 * form must not be used in a kernel. Compiled for the card only; never linked. */
typedef float v16f __attribute__((vector_size(64)));
typedef int v16i __attribute__((vector_size(64)));
typedef unsigned v16u __attribute__((vector_size(64)));
typedef double v8d __attribute__((vector_size(64)));
typedef long long v8q __attribute__((vector_size(64)));

#define P __attribute__((noinline))
P v16f g_f_add(v16f a, v16f b) { return a + b; }
P v16f g_f_sub(v16f a, v16f b) { return a - b; }
P v16f g_f_mul(v16f a, v16f b) { return a * b; }
P v16f g_f_div(v16f a, v16f b) { return a / b; }
P v16f g_f_neg(v16f a) { return -a; }
P v16f g_f_fma(v16f a, v16f b, v16f c) { return __builtin_elementwise_fma(a, b, c); }
P v16f g_f_min(v16f a, v16f b) { return __builtin_elementwise_minnum(a, b); }
P v16f g_f_max(v16f a, v16f b) { return __builtin_elementwise_maxnum(a, b); }
P v16f g_f_abs(v16f a) { return __builtin_elementwise_abs(a); }
P v16f g_f_sqrt(v16f a) { return __builtin_elementwise_sqrt(a); }
P v16f g_f_floor(v16f a) { return __builtin_elementwise_floor(a); }
P v16f g_f_trunc(v16f a) { return __builtin_elementwise_trunc(a); }
P v16i g_f_lt(v16f a, v16f b) { return a < b; }
P v16i g_f_le(v16f a, v16f b) { return a <= b; }
P v16i g_f_eq(v16f a, v16f b) { return a == b; }
P v16f g_f_select(v16i m, v16f a, v16f b) { return (v16f)(((v16i)a & m) | ((v16i)b & ~m)); }
P v16f g_f_select_lt(v16f x, v16f y, v16f a, v16f b) { v16i m = x < y; return (v16f)(((v16i)a & m) | ((v16i)b & ~m)); }
P v16i g_f_to_i(v16f a) { return __builtin_convertvector(a, v16i); }
P v16f g_i_to_f(v16i a) { return __builtin_convertvector(a, v16f); }
P v16i g_f_bits(v16f a) { return (v16i)a; }
P v16f g_f_load(const float *p) { return *(const v16f *)p; }
P void g_f_store(float *p, v16f a) { *(v16f *)p = a; }
P v16f g_f_splat_mem(const float *p) { float s = *p; return (v16f){ s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s }; }

P v16i g_i_add(v16i a, v16i b) { return a + b; }
P v16i g_i_sub(v16i a, v16i b) { return a - b; }
P v16i g_i_mul(v16i a, v16i b) { return a * b; }
P v16i g_i_and(v16i a, v16i b) { return a & b; }
P v16i g_i_or(v16i a, v16i b) { return a | b; }
P v16i g_i_xor(v16i a, v16i b) { return a ^ b; }
P v16i g_i_not(v16i a) { return ~a; }
P v16i g_i_shl(v16i a) { return a << 3; }
P v16i g_i_sar(v16i a) { return a >> 3; }
P v16u g_u_shr(v16u a) { return a >> 3; }
P v16i g_i_shlv(v16i a, v16i b) { return a << b; }
P v16i g_i_lt(v16i a, v16i b) { return a < b; }
P v16i g_i_eq(v16i a, v16i b) { return a == b; }
P v16i g_i_select(v16i m, v16i a, v16i b) { return (a & m) | (b & ~m); }
P v16i g_i_min(v16i a, v16i b) { return __builtin_elementwise_min(a, b); }
P v16i g_i_max(v16i a, v16i b) { return __builtin_elementwise_max(a, b); }
P v16i g_i_splat(int s) { return (v16i){ s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s }; }

P v8d g_d_add(v8d a, v8d b) { return a + b; }
P v8d g_d_sub(v8d a, v8d b) { return a - b; }
P v8d g_d_mul(v8d a, v8d b) { return a * b; }
P v8d g_d_div(v8d a, v8d b) { return a / b; }
P v8d g_d_fma(v8d a, v8d b, v8d c) { return __builtin_elementwise_fma(a, b, c); }
P v8d g_d_floor(v8d a) { return __builtin_elementwise_floor(a); }
P v8q g_d_lt(v8d a, v8d b) { return a < b; }
P v8q g_q_add(v8q a, v8q b) { return a + b; }
P v8q g_q_mul(v8q a, v8q b) { return a * b; }
P v8q g_q_xor(v8q a, v8q b) { return a ^ b; }
P v8q g_q_shl(v8q a) { return a << 17; }
P v8q g_q_rotl(v8q a) { return (a << 49) | (v8q)((__typeof__((unsigned long long)0) __attribute__((vector_size(64))))a >> 15); }
