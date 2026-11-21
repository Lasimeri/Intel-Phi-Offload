#!/usr/bin/env bash
# patch-wrapper-kind49.sh: adds request kind 49 (K_MC_DP, the density program: src/card/dpworker.h) to
# the project's copy of the wrapper's worker (wrapper/card/vpu), on top of kind 48. It inserts: the
# kind's number in proto.inc and vpu_proto.h; in worker.S the job context and slice count, the
# dispatch, and the branch .Lreq_dp, which is .Lreq_mc with a third buffer (the slices' scratch,
# n bytes) and the slice count given to the check. Idempotent: a tree that has the kind is left alone.
# The result is exported as patches/wrapper-kind49.patch by `git -C wrapper diff -- card/vpu`.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
vpu="$here/../../wrapper/card/vpu"
if grep -q 'K_MC_DP' "$vpu/proto.inc"; then echo "patch-wrapper-kind49.sh: kind 49 is already there"; exit 0; fi
grep -q 'K_MC_PERLIN' "$vpu/worker.S" || { echo "patch-wrapper-kind49.sh: kind 48 is missing: apply patches/wrapper-kind48.patch first" >&2; exit 1; }
frag=$(mktemp)
cat > "$frag" <<'ASM'
.Lreq_dp:
	# the Minecraft mod's density programs (K_MC_DP, the Offload project's src/card/dpworker.h):
	# aux = the request block, in_off = the output's bytes, n = the scratch bytes of all slices,
	# out_off = where the output goes
	movq rq+RQ_N(%rip), %rax
	testq %rax, %rax
	jle .Lbad_request
	movq rq+RQ_OUT_OFF(%rip), %rax
	orq rq+RQ_AUX_OFF(%rip), %rax
	testq $VPU_BLOCK - 1, %rax
	jnz .Lbad_request
	movq rq+RQ_AUX_LEN(%rip), %rsi
	testq %rsi, %rsi
	jle .Lbad_request
	leaq coef_buf(%rip), %rdi
	call reserve
	testl %eax, %eax
	jnz .Lno_alloc
	movq rq+RQ_IN_OFF(%rip), %rsi
	testq %rsi, %rsi
	jle .Lbad_request
	leaq out_buf(%rip), %rdi
	call reserve
	testl %eax, %eax
	jnz .Lno_alloc
	movq rq+RQ_N(%rip), %rsi
	leaq in_buf(%rip), %rdi
	call reserve
	testl %eax, %eax
	jnz .Lno_alloc
	# pull the request block
	call now_ns
	movq %rax, %r13
	movq coef_buf+BUF_P(%rip), %rdi
	movq rq+RQ_AUX_LEN(%rip), %rsi
	movq rq+RQ_AUX_OFF(%rip), %rdx
	call vpu_pull
	testl %eax, %eax
	jnz .Lpull_fail
	call now_ns
	subq %r13, %rax
	movq %rax, cur_pull(%rip)
	# the slices this request runs on: what vpu_pool_map will make of the threads asked for
	call vpu_pool_threads
	incl %eax
	movl rq+RQ_THREADS(%rip), %edx
	cmpl %eax, %edx
	jle .Ldp_clamped
	movl %eax, %edx
.Ldp_clamped:
	cmpl $1, %edx
	jge .Ldp_slices
	movl $1, %edx
.Ldp_slices:
	movl %edx, dp_nslices(%rip)
	# check the block before any thread follows its offsets
	movq coef_buf+BUF_P(%rip), %rdi
	movq rq+RQ_AUX_LEN(%rip), %rsi
	movq rq+RQ_IN_OFF(%rip), %rdx
	movq rq+RQ_N(%rip), %rcx
	movl dp_nslices(%rip), %r8d
	call dpw_check
	testl %eax, %eax
	jnz .Lbad_request
	# compute: job i on slice i mod nslices
	call now_ns
	movq %rax, %r13
	movq coef_buf+BUF_P(%rip), %rax
	movq %rax, dp_job(%rip)
	movq out_buf+BUF_P(%rip), %rax
	movq %rax, dp_job+8(%rip)
	movq in_buf+BUF_P(%rip), %rax
	movq %rax, dp_job+16(%rip)
	movq rq+RQ_N(%rip), %rax
	movq %rax, dp_job+24(%rip)
	leaq dpw_slice(%rip), %rdi
	leaq dp_job(%rip), %rsi
	movl dp_nslices(%rip), %edx
	call vpu_pool_map
	movslq %eax, %rax
	movq %rax, cur_live(%rip)
	call now_ns
	subq %r13, %rax
	movq %rax, cur_compute(%rip)
	# push the output
	call now_ns
	movq %rax, %r13
	movq out_buf+BUF_P(%rip), %rdi
	movq rq+RQ_IN_OFF(%rip), %rsi
	movq rq+RQ_OUT_OFF(%rip), %rdx
	call vpu_push
	testl %eax, %eax
	jnz .Lpush_fail
	call now_ns
	subq %r13, %rax
	movq %rax, cur_push(%rip)
	jmp .Lreply
ASM
sed -i 's|^\t\.set K_MC_PERLIN, 48\t.*$|&\n\t.set K_MC_DP, 49\t\t\t# the Minecraft mod'"'"'s density programs (Offload project, src/card/dpworker.h)|' "$vpu/proto.inc"
sed -i 's|^#define VPU_K_MC_PERLIN 48 .*$|&\n#define VPU_K_MC_DP 49 /* Minecraft 26.3 density programs: aux = the request block (dpworker.h), in_off = output bytes, n = scratch bytes of all slices */|' "$vpu/vpu_proto.h"
awk -v frag="$frag" '
    /^mc_job:/ { print; print "dp_job:\t.skip 32\t\t\t# K_MC_DP: the request block, the output buffer, the scratch and its bytes, for dpw_slice"; print "dp_nslices:\t.skip 8\t\t\t# K_MC_DP: the slices the request runs on"; next }
    /^\tje \.Lreq_mc$/ { print; print "\tcmpl $K_MC_DP, %eax"; print "\tje .Lreq_dp"; next }
    /^\.Lbad_request:$/ { while ((getline line < frag) > 0) print line; close(frag) }
    { print }' "$vpu/worker.S" > "$vpu/worker.S.new"
mv -f "$vpu/worker.S.new" "$vpu/worker.S"
for want in 'K_MC_DP, 49' 'VPU_K_MC_DP 49' '^dp_job:' '^dp_nslices:' 'je .Lreq_dp' '^.Lreq_dp:' 'call dpw_check' 'leaq dpw_slice'; do
    grep -q -e "$want" "$vpu/proto.inc" "$vpu/vpu_proto.h" "$vpu/worker.S" || { echo "patch-wrapper-kind49.sh: missing after the edit: $want" >&2; exit 1; }
done
echo "patch-wrapper-kind49.sh: kind 49 added ($(grep -c . "$frag") lines of branch)"
