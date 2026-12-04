# mvex_fp16.S: out-of-line 16-lane KNC MVEX gather/scatter helpers with hardware
# float16 and uint8 up/down-conversions (Intel 327364-001).
# Out of line because KNC gather/scatter loops loop until %k1 clears and phiclang
# inline asm cannot reliably preserve caller-saved zmm/k clobbers.
#
# Calling convention (SysV AMD64):
#   void mc_gather16_f16(float *out, const uint16_t *table, const int32_t *idx)
#   void mc_scatter16_f16(uint16_t *table, const int32_t *idx, const float *in)
#   void mc_gather16_u8(int32_t *out, const uint8_t *table, const int32_t *idx)
#   void mc_scatter16_i32(int32_t *table, const int32_t *idx, const int32_t *in)
#   void mc_gather16_f16_pf0(const uint16_t *table, const int32_t *idx)
# All vector pointers (out, in, idx) must be 64-byte aligned.

    .text

    .globl mc_gather16_f16
    .type mc_gather16_f16, @function
mc_gather16_f16:
    vmovdqa32 (%rdx), %zmm1
    kxnor %k1, %k1
1:
    vgatherdps (%rsi,%zmm1,2){float16}, %zmm0{%k1}
    kortest %k1, %k1
    jnz 1b
    vmovaps %zmm0, (%rdi)
    ret
    .size mc_gather16_f16, .-mc_gather16_f16

    .globl mc_scatter16_f16
    .type mc_scatter16_f16, @function
mc_scatter16_f16:
    vmovdqa32 (%rsi), %zmm1
    vmovaps (%rdx), %zmm0
    kxnor %k1, %k1
1:
    vscatterdps %zmm0{float16}, (%rdi,%zmm1,2){%k1}
    kortest %k1, %k1
    jnz 1b
    ret
    .size mc_scatter16_f16, .-mc_scatter16_f16

    .globl mc_gather16_u8
    .type mc_gather16_u8, @function
mc_gather16_u8:
    vmovdqa32 (%rdx), %zmm1
    kxnor %k1, %k1
1:
    vpgatherdd (%rsi,%zmm1,1){uint8}, %zmm0{%k1}
    kortest %k1, %k1
    jnz 1b
    vmovdqa32 %zmm0, (%rdi)
    ret
    .size mc_gather16_u8, .-mc_gather16_u8

    .globl mc_scatter16_i32
    .type mc_scatter16_i32, @function
mc_scatter16_i32:
    vmovdqa32 (%rsi), %zmm1
    vmovdqa32 (%rdx), %zmm0
    kxnor %k1, %k1
1:
    vpscatterdd %zmm0, (%rdi,%zmm1,4){%k1}
    kortest %k1, %k1
    jnz 1b
    ret
    .size mc_scatter16_i32, .-mc_scatter16_i32

    .globl mc_gather16_f16_pf0
    .type mc_gather16_f16_pf0, @function
mc_gather16_f16_pf0:
    vmovdqa32 (%rsi), %zmm1
    kxnor %k1, %k1
1:
    vgatherpf0dps (%rdi,%zmm1,2){%k1}
    kortest %k1, %k1
    jnz 1b
    ret
    .size mc_gather16_f16_pf0, .-mc_gather16_f16_pf0

# Fused register-resident KNC MVEX Perlin column kernel (0 calls, 0 stack spills, 0 STL stalls,
# 4-cache-line uint8 perm[256] vpgatherdd {uint8}, register-pinned GX/GY/GZ in zmm16..18).
# void mc_perlin_col_u8_fma(const struct mc_col_args *a)
# void mc_perlin_col_u8_strict(const struct mc_col_args *a)
# struct mc_col_args layout:
#   +0  pu8 (ptr)      +8  yt (ptr)       +16 grads (ptr: GX,GY,GZ)  +24 out (ptr)
#   +32 syp (u32)      +36 p0 (i32)       +40 p1 (i32)               +44 kz (i32)
#   +48 fx (f32)       +52 sm_x (f32)     +56 fz (f32)               +60 sm_z (f32)
#   +64 amp_bits (u32)

.macro KNC_GATHER_U8 dst, idx
    kxnor %k1, %k1
.Lg\@:
    vpgatherdd (%rsi,\idx,1){uint8}, \dst{%k1}
    kortest %k1, %k1
    jnz .Lg\@
.endm

.macro KNC_CORNER dst, perm, kzreg, fxreg, fyreg, fzreg, use_fma
    vpaddd \kzreg, \perm, %zmm0
    vpandd %zmm31, %zmm0, %zmm0
    KNC_GATHER_U8 %zmm1, %zmm0
    vpermd %zmm16, %zmm1, %zmm6
    vpermd %zmm18, %zmm1, %zmm7
    vpermd %zmm17, %zmm1, %zmm0
    vmulps \fxreg, %zmm6, \dst
.if \use_fma
    vfmadd231ps \fzreg, %zmm7, \dst
    vfmadd231ps \fyreg, %zmm0, \dst
.else
    vmulps \fzreg, %zmm7, %zmm7
    vaddps %zmm7, \dst, \dst
    vmulps \fyreg, %zmm0, %zmm0
    vaddps %zmm0, \dst, \dst
.endif
.endm

# dst = b + a * (c - b), where dst holds b on entry
.macro KNC_LERP dst, areg, creg, use_fma
    vsubps \dst, \creg, %zmm0
.if \use_fma
    vfmadd231ps %zmm0, \areg, \dst
.else
    vmulps %zmm0, \areg, %zmm0
    vaddps %zmm0, \dst, \dst
.endif
.endm

.macro EMIT_PERLIN_COL name, use_fma
    .globl \name
    .type \name, @function
\name:
    movq 0(%rdi), %rsi                  # pu8 (256 B = 4 cache lines)
    movq 8(%rdi), %rax                  # yt_ky
    movq 16(%rdi), %r8                  # grads (GX, GY, GZ)
    movq 24(%rdi), %r9                  # out
    movl 32(%rdi), %ecx                 # syp
    movl %ecx, %edx
    shlq $2, %rdx                       # syp * 4 bytes
    leaq (%rax,%rdx), %r10              # yt_fy
    leaq (%r10,%rdx), %r11              # yt_smy
    shrl $4, %ecx                       # syp / 16 iterations
    testl %ecx, %ecx
    jz .Ldone\@

    vmovaps 0(%r8), %zmm16              # GX[0..15]
    vmovaps 64(%r8), %zmm17             # GY[0..15]
    vmovaps 128(%r8), %zmm18            # GZ[0..15]
    vpbroadcastd 36(%rdi), %zmm19       # p0
    vpbroadcastd 40(%rdi), %zmm20       # p1
    vpbroadcastd 44(%rdi), %zmm21       # kz
    vpbroadcastd .Lpc_onei(%rip), %zmm30 # 1 (int32)
    vpbroadcastd .Lpc_m255(%rip), %zmm31 # 255 (int32)
    vpaddd %zmm30, %zmm21, %zmm22       # kz + 1
    vbroadcastss .Lpc_onef(%rip), %zmm29 # 1.0f
    vbroadcastss 48(%rdi), %zmm23       # fx
    vsubps %zmm29, %zmm23, %zmm24       # fx - 1.0f
    vbroadcastss 52(%rdi), %zmm25       # sm_x
    vbroadcastss 56(%rdi), %zmm26       # fz
    vsubps %zmm29, %zmm26, %zmm27       # fz - 1.0f
    vbroadcastss 60(%rdi), %zmm28       # sm_z

.Lloop\@:
    vmovdqa32 (%rax), %zmm0             # ky
    vpaddd %zmm30, %zmm0, %zmm1         # ky + 1
    vmovaps (%r10), %zmm14              # fy
    vsubps %zmm29, %zmm14, %zmm15       # fy - 1.0f
    vmovaps (%r11), %zmm13              # sm_y

    # Gather a, b, c, d from 4-cache-line uint8 pu8
    vpaddd %zmm19, %zmm0, %zmm6
    vpandd %zmm31, %zmm6, %zmm6
    KNC_GATHER_U8 %zmm2, %zmm6          # a

    vpaddd %zmm19, %zmm1, %zmm6
    vpandd %zmm31, %zmm6, %zmm6
    KNC_GATHER_U8 %zmm3, %zmm6          # b

    vpaddd %zmm20, %zmm0, %zmm6
    vpandd %zmm31, %zmm6, %zmm6
    KNC_GATHER_U8 %zmm4, %zmm6          # c

    vpaddd %zmm20, %zmm1, %zmm6
    vpandd %zmm31, %zmm6, %zmm6
    KNC_GATHER_U8 %zmm5, %zmm6          # d

    # z0 slab -> lo in zmm12
    KNC_CORNER %zmm8,  %zmm2, %zmm21, %zmm23, %zmm14, %zmm26, \use_fma
    KNC_CORNER %zmm9,  %zmm4, %zmm21, %zmm24, %zmm14, %zmm26, \use_fma
    KNC_LERP   %zmm8,  %zmm25, %zmm9, \use_fma
    KNC_CORNER %zmm10, %zmm3, %zmm21, %zmm23, %zmm15, %zmm26, \use_fma
    KNC_CORNER %zmm11, %zmm5, %zmm21, %zmm24, %zmm15, %zmm26, \use_fma
    KNC_LERP   %zmm10, %zmm25, %zmm11, \use_fma
    KNC_LERP   %zmm8,  %zmm13, %zmm10, \use_fma
    vmovaps %zmm8, %zmm12

    # z1 slab -> hi in zmm8
    KNC_CORNER %zmm8,  %zmm2, %zmm22, %zmm23, %zmm14, %zmm27, \use_fma
    KNC_CORNER %zmm9,  %zmm4, %zmm22, %zmm24, %zmm14, %zmm27, \use_fma
    KNC_LERP   %zmm8,  %zmm25, %zmm9, \use_fma
    KNC_CORNER %zmm10, %zmm3, %zmm22, %zmm23, %zmm15, %zmm27, \use_fma
    KNC_CORNER %zmm11, %zmm5, %zmm22, %zmm24, %zmm15, %zmm27, \use_fma
    KNC_LERP   %zmm10, %zmm25, %zmm11, \use_fma
    KNC_LERP   %zmm8,  %zmm13, %zmm10, \use_fma

    # Final lerp + amp + store
    KNC_LERP   %zmm12, %zmm28, %zmm8, \use_fma
    vmulps 64(%rdi){1to16}, %zmm12, %zmm12
    vmovaps %zmm12, (%r9)

    addq $64, %rax
    addq $64, %r10
    addq $64, %r11
    addq $64, %r9
    decl %ecx
    jnz .Lloop\@
.Ldone\@:
    ret
    .size \name, .-\name
.endm

    EMIT_PERLIN_COL mc_perlin_col_u8_fma, 1
    EMIT_PERLIN_COL mc_perlin_col_u8_strict, 0

    .section .rodata
    .balign 4
.Lpc_onei: .long 1
.Lpc_m255: .long 255
.Lpc_onef: .long 0x3f800000

    .section .note.GNU-stack,"",@progbits
