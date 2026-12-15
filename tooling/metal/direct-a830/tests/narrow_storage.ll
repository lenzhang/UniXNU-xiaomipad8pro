; SPDX-License-Identifier: MIT
; Copy a byte and a halfword per lane through independent Metal slots.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define void @narrow_copy(ptr addrspace(1) %src8, ptr addrspace(1) %src16,
                         ptr addrspace(1) %dst8, ptr addrspace(1) %dst16, i32 %lane) {
entry:
  %i = zext i32 %lane to i64
  %a = getelementptr i8, ptr addrspace(1) %src8, i64 %i
  %b = getelementptr i16, ptr addrspace(1) %src16, i64 %i
  %byte = load i8, ptr addrspace(1) %a, align 1
  %half = load i16, ptr addrspace(1) %b, align 2
  %c = getelementptr i8, ptr addrspace(1) %dst8, i64 %i
  %d = getelementptr i16, ptr addrspace(1) %dst16, i64 %i
  store i8 %byte, ptr addrspace(1) %c, align 1
  store i16 %half, ptr addrspace(1) %d, align 2
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @narrow_copy, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"src8"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"ushort", !"air.arg_name", !"src16"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"dst8"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 7, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"ushort", !"air.arg_name", !"dst16"}
!9 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"lane"}
