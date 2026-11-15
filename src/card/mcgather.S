# mcgather.S: a 16-lane dword gather on the card's vector unit, out of line (the pattern of the
# Worldgen project's kncgather.S), and the two libc routines a freestanding object may still ask for.
#
# void mc_gather16(int32_t *out, const int32_t *table, const int32_t *idx)
#     out[i] = table[idx[i]] for i in 0..15; out and idx 64-byte aligned.
# vpgatherdd completes only the lanes that share a cache line per issue and clears their mask bits,
# so it loops until the mask is empty. Every zmm and k register is caller-saved.
    .text
    .globl mc_gather16
    .type mc_gather16, @function
mc_gather16:
    vmovdqa32 (%rdx), %zmm1
    kxnor %k1, %k1
1:
    vpgatherdd (%rsi,%zmm1,4), %zmm0{%k1}
    kortest %k1, %k1
    jnz 1b
    vmovdqa32 %zmm0, (%rdi)
    ret
    .size mc_gather16, .-mc_gather16
    .section .note.GNU-stack,"",@progbits
