; A precompiled kernel with 21D61-style AIR specialization. Do not optimize
; away the switches when assembling the fixture. The device sees only the
; selected result and the buffer slot computed by the static initializer.
target triple = "spir64"
@selector = addrspace(2) global i32 0
@index = addrspace(2) global i32 0
@location = internal addrspace(2) global i32 -1
@result = internal addrspace(2) global i32 0
@other = internal addrspace(2) global i32 0
@flag = internal addrspace(2) global float 0.0
@signed = internal addrspace(2) global float 0.0
@enabled = internal addrspace(2) global i8 0
@unused = internal addrspace(2) global i32 -1
@llvm.global_ctors = appending global [1 x {i32, ptr, ptr}] [{i32, ptr, ptr} {i32 65535, ptr @init, ptr null}]

declare float @air.convert.f.f32.u.i1(i1)
declare float @air.convert.f.f32.s.i8(i8)

define internal void @init() {
entry:
  %x = load i32, ptr addrspace(2) @selector
  %s = load i32, ptr addrspace(2) @index
  %loc = add i32 %s, 1
  store i32 %loc, ptr addrspace(2) @location
  %small = trunc i32 %x to i8
  %neg = icmp slt i8 %small, 0
  %bit = call float @air.convert.f.f32.u.i1(i1 %neg)
  store float %bit, ptr addrspace(2) @flag
  %value = call float @air.convert.f.f32.s.i8(i8 %small)
  store float %value, ptr addrspace(2) @signed
  switch i8 %small, label %merge [i8 -1, label %minus
                                 i8 0, label %zero
                                 i8 -128, label %low]
minus:
  br label %merge
zero:
  br label %merge
low:
  br label %merge
merge:
  %a = phi i32 [17, %entry], [31, %minus], [47, %zero], [59, %low]
  store i32 %a, ptr addrspace(2) @result
  %wide = zext i32 %x to i64
  %key = shl i64 %wide, 32
  switch i64 %key, label %end [i64 -4294967296, label %high
                               i64 4294967296, label %one
                               i64 0, label %empty]
high:
  br label %end
one:
  br label %end
empty:
  br label %end
end:
  %b = phi i32 [71, %merge], [83, %high], [97, %one], [103, %empty]
  store i32 %b, ptr addrspace(2) @other
  ret void
}

; A loop with one live and one inactive stream, as in specialized MPS
; convolutions. The inactive pointer must stay null across the back edge.
define void @choose(ptr addrspace(1) %output, ptr addrspace(1) %absent,
                    ptr addrspace(3) %disabledScratch, ptr addrspace(3) %unusedScratch) {
entry:
  br label %loop
loop:
  %off = phi ptr addrspace(2) [null, %entry], [%off, %loop]
  %dst = phi ptr addrspace(1) [%output, %entry], [%next, %loop]
  %i = phi i32 [0, %entry], [%inc, %loop]
  %next = getelementptr i32, ptr addrspace(1) %dst, i32 1
  %inc = add i32 %i, 1
  %again = icmp ult i32 %inc, 3
  br i1 %again, label %loop, label %done
done:
  %a = load i32, ptr addrspace(2) @result
  %b = load i32, ptr addrspace(2) @other
  %c = load float, ptr addrspace(2) @flag
  %d = load float, ptr addrspace(2) @signed
  %p = getelementptr i32, ptr addrspace(1) %output, i32 1
  %q = getelementptr i32, ptr addrspace(1) %output, i32 2
  store i32 %a, ptr addrspace(1) %output
  store i32 %b, ptr addrspace(1) %p
  store float %c, ptr addrspace(1) %q
  store float %d, ptr addrspace(1) %next
  ret void
}

!air.kernel = !{!0}
!air.function_constants = !{!5, !6}
!air.version = !{!8}
!0 = !{ptr @choose, !1, !2}
!1 = !{}
!2 = !{!3, !4, !9, !10}
!3 = !{i32 0, !"air.buffer", !"air.location_index", ptr addrspace(2) @location, i32 1, !"air.read_write", !"air.arg_type_name", !"uint4"}
!4 = !{i32 1, !"air.function_constant", !7, !"air.buffer", !"air.location_index", ptr addrspace(2) @unused, i32 1, !"air.read", !"air.arg_type_name", !"uint4"}
!5 = !{ptr addrspace(2) @selector, !"int", !"selector", i32 0, i1 true}
!6 = !{ptr addrspace(2) @index, !"int", !"index", i32 1, i1 true}
!7 = !{ptr addrspace(2) @enabled, !"bool", !"enabled"}
!8 = !{i32 2, i32 5, i32 0}
!9 = !{i32 2, !"air.function_constant", !7, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_name", !"float"}
!10 = !{i32 3, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_name", !"float4", !"air.arg_unused"}
