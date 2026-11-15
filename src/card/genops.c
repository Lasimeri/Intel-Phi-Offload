/* genops.c: the four generic float32 vector operations the compiler now selects for the card
 * (Intel-Phi-LLVM X86InstrKNCGeneric.td), written with the language's own operators. No builtin
 * names an instruction here: what reaches the vector unit is the compiler's choice. */
typedef float v16f __attribute__((vector_size(64), aligned(64)));

void gen_add(const float *a, const float *b, float *o, long n)
{
    for (long i = 0; i < n; i += 16) *(v16f *)(o + i) = *(const v16f *)(a + i) + *(const v16f *)(b + i);
}
void gen_sub(const float *a, const float *b, float *o, long n)
{
    for (long i = 0; i < n; i += 16) *(v16f *)(o + i) = *(const v16f *)(a + i) - *(const v16f *)(b + i);
}
void gen_mul(const float *a, const float *b, float *o, long n)
{
    for (long i = 0; i < n; i += 16) *(v16f *)(o + i) = *(const v16f *)(a + i) * *(const v16f *)(b + i);
}
void gen_fma(const float *a, const float *b, const float *c, float *o, long n)
{
    for (long i = 0; i < n; i += 16)
        *(v16f *)(o + i) = __builtin_elementwise_fma(*(const v16f *)(a + i), *(const v16f *)(b + i), *(const v16f *)(c + i));
}
