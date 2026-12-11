; SPDX-License-Identifier: MIT
; Keep the cast and forwarding cell in the input bitcode, as in the PreG13 AIR.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define void @generic_private(ptr addrspace(1) %out) {
entry:
  %table = alloca [2 x i32], align 4
  %ref = alloca ptr addrspace(8), align 8
  %next = getelementptr [2 x i32], ptr %table, i32 0, i32 1
  store i32 19, ptr %table, align 4
  store i32 23, ptr %next, align 4
  %generic = addrspacecast ptr %table to ptr addrspace(8)
  store ptr addrspace(8) %generic, ptr %ref, align 8
  %base = load ptr addrspace(8), ptr %ref, align 8
  %index = load i32, ptr addrspace(1) %out, align 4
  %bounded = and i32 %index, 1
  %slot = getelementptr i32, ptr addrspace(8) %base, i32 %bounded
  %value = load i32, ptr addrspace(8) %slot, align 4
  %result = getelementptr i32, ptr addrspace(1) %out, i32 1
  store i32 %value, ptr addrspace(1) %result, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @generic_private, !3, !4}
!3 = !{}
!4 = !{!5}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
