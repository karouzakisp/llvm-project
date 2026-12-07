; RUN: opt -mtriple=riscv64 -mattr=+m,+a,+c,+zbb -passes=wia -verify-each -S < %s | FileCheck %s

declare i8 @llvm.abs.i8(i8, i1 immarg)
declare i8 @llvm.ctpop.i8(i8)
declare i8 @llvm.cttz.i8(i8, i1 immarg)
declare i8 @llvm.ctlz.i8(i8, i1 immarg)
declare void @llvm.assume(i1)


; Its sign-extension is -128, so a widened abs returning 128 is invalid.
define i64 @abs_min_sext() {
; CHECK-LABEL: define i64 @abs_min_sext(
; CHECK:       [[ABS:%.*]] = call i8 @llvm.abs.i8(i8 -128, i1 false)
; CHECK-NEXT:  [[EXT:%.*]] = sext i8 [[ABS]] to i64
; CHECK-NEXT:  ret i64 [[EXT]]
entry:
  %abs = call i8 @llvm.abs.i8(i8 -128, i1 false)
  %ext = sext i8 %abs to i64
  ret i64 %ext
}

; A defined zero input must still produce 8, not the promoted width.
define i64 @cttz_maybe_zero(ptr %p) {
; CHECK-LABEL: define i64 @cttz_maybe_zero(
; CHECK:       [[X:%.*]] = load i8, ptr %p
; CHECK-NEXT:  [[COUNT:%.*]] = call i8 @llvm.cttz.i8(i8 [[X]], i1 false)
; CHECK-NEXT:  [[EXT:%.*]] = zext i8 [[COUNT]] to i64
; CHECK-NEXT:  ret i64 [[EXT]]
entry:
  %x = load i8, ptr %p
  %count = call i8 @llvm.cttz.i8(i8 %x, i1 false)
  %ext = zext i8 %count to i64
  ret i64 %ext
}

; Nonnegative is insufficient: masking the sign bit still permits zero.
define i64 @cttz_nonnegative_maybe_zero(ptr %p) {
; CHECK-LABEL: define i64 @cttz_nonnegative_maybe_zero(
; CHECK:       [[X:%.*]] = load i8, ptr %p
; CHECK-NEXT:  [[NONNEG:%.*]] = and i8 [[X]], 127
; CHECK-NEXT:  [[COUNT:%.*]] = call i8 @llvm.cttz.i8(i8 [[NONNEG]], i1 false)
; CHECK-NEXT:  [[EXT:%.*]] = zext i8 [[COUNT]] to i64
; CHECK-NEXT:  ret i64 [[EXT]]
entry:
  %x = load i8, ptr %p
  %nonnegative = and i8 %x, 127
  %count = call i8 @llvm.cttz.i8(i8 %nonnegative, i1 false)
  %ext = zext i8 %count to i64
  ret i64 %ext
}

define i64 @cttz_zero() {
; CHECK-LABEL: define i64 @cttz_zero(
; CHECK:       [[COUNT:%.*]] = call i8 @llvm.cttz.i8(i8 0, i1 false)
; CHECK-NEXT:  [[EXT:%.*]] = zext i8 [[COUNT]] to i64
; CHECK-NEXT:  ret i64 [[EXT]]
entry:
  %count = call i8 @llvm.cttz.i8(i8 0, i1 false)
  %ext = zext i8 %count to i64
  ret i64 %ext
}

; ctlz needs a result correction when widened and remains unsupported.
define i64 @ctlz_not_promoted(ptr %p) {
; CHECK-LABEL: define i64 @ctlz_not_promoted(
; CHECK:       [[X:%.*]] = load i8, ptr %p
; CHECK-NEXT:  [[COUNT:%.*]] = call i8 @llvm.ctlz.i8(i8 [[X]], i1 false)
; CHECK-NEXT:  [[EXT:%.*]] = zext i8 [[COUNT]] to i64
; CHECK-NEXT:  ret i64 [[EXT]]
entry:
  %x = load i8, ptr %p
  %count = call i8 @llvm.ctlz.i8(i8 %x, i1 false)
  %ext = zext i8 %count to i64
  ret i64 %ext
}
