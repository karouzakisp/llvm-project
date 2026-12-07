; REQUIRES: riscv-registered-target
; RUN: %clang --target=riscv64-unknown-elf -march=rv64imac -mabi=lp64 -Oz -S -x ir \
; RUN:   -mllvm -disable-wia=true %s -o - \
; RUN:   | FileCheck %s --check-prefix=WIA-OFF
; RUN: %clang --target=riscv64-unknown-elf -march=rv64imac -mabi=lp64 -Oz -S -x ir \
; RUN:   -mllvm -disable-wia=false %s -o - \
; RUN:   | FileCheck %s --check-prefix=WIA-ON

; Reuse test41_multiuse_constants_cancel from Transforms/InstCombine/add.ll.
; Widening the no-wrap addition avoids normalizing its result separately.
; At -Oz, WIA reduces this RV64IMAC function from 16 to 8 bytes.

target datalayout = "e-m:e-p:64:64-i64:64-i128:128-n32:64-S128"
target triple = "riscv64-unknown-unknown-elf"

define i64 @test41_multiuse_constants_cancel(i32 %a) #0 {
; WIA-OFF-LABEL: test41_multiuse_constants_cancel:
; WIA-OFF-NEXT:  # %bb.0:
; WIA-OFF-NEXT:  addi a1, a0, 1
; WIA-OFF-NEXT:  slli a1, a1, 32
; WIA-OFF-NEXT:  slli a0, a0, 32
; WIA-OFF-NEXT:  srli a1, a1, 32
; WIA-OFF-NEXT:  srli a0, a0, 32
; WIA-OFF-NEXT:  add a0, a0, a1
; WIA-OFF-NEXT:  ret
; WIA-OFF-NEXT:  .Lfunc_end0:
;
; WIA-ON-LABEL: test41_multiuse_constants_cancel:
; WIA-ON-NEXT:  # %bb.0:
; WIA-ON-NEXT:  slli a0, a0, 32
; WIA-ON-NEXT:  srli a0, a0, 31
; WIA-ON-NEXT:  addi a0, a0, 1
; WIA-ON-NEXT:  ret
; WIA-ON-NEXT:  .Lfunc_end0:
  %add = add nuw i32 %a, 1
  %zext = zext i32 %add to i64
  %sub = add i64 %zext, -1
  %extrause = add i64 %zext, %sub
  ret i64 %extrause
}

; Widening the loop PHIs moves the extension to the zeroext call result,
; where it is free. The argument no longer needs a shift pair on each call.
; At -Oz, WIA reduces this RV64IMAC function from 28 to 24 bytes.
define i32 @check_zext_phi_call_arg() #0 {
; WIA-OFF-LABEL: check_zext_phi_call_arg:
; WIA-OFF:       [[OFF_LOOP:\.LBB[0-9]+_[0-9]+]]:
; WIA-OFF:       beqz a1, [[OFF_LOOP]]
; WIA-OFF:       slli a0, a1, 48
; WIA-OFF-NEXT:  srli a0, a0, 48
; WIA-OFF-NEXT:  call f
; WIA-OFF-NEXT:  j [[OFF_LOOP]]
; WIA-OFF-NEXT:  .Lfunc_end1:
;
; WIA-ON-LABEL: check_zext_phi_call_arg:
; WIA-ON:       [[ON_LOOP:\.LBB[0-9]+_[0-9]+]]:
; WIA-ON:       beqz a1, [[ON_LOOP]]
; WIA-ON-NOT:   slli
; WIA-ON-NOT:   srli
; WIA-ON:       mv a0, a1
; WIA-ON-NEXT:  call f
; WIA-ON-NEXT:  j [[ON_LOOP]]
; WIA-ON-NEXT:  .Lfunc_end1:
entry:
  br label %for.cond

for.cond:
  %d.sroa.0.0 = phi i16 [ 30, %entry ], [ %d.sroa.0.0.be, %for.cond.backedge ]
  %tobool = icmp eq i16 %d.sroa.0.0, 0
  br i1 %tobool, label %for.cond.backedge, label %if.then

for.cond.backedge:
  %d.sroa.0.0.be = phi i16 [ %call, %if.then ], [ 0, %for.cond ]
  br label %for.cond

if.then:
  %d.sroa.0.0.insert.ext = zext i16 %d.sroa.0.0 to i32
  %call = tail call zeroext i16 @f(i32 %d.sroa.0.0.insert.ext)
  br label %for.cond.backedge
}

declare dso_local zeroext i16 @f(...) local_unnamed_addr

attributes #0 = { minsize optsize }
