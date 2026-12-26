; SPDX-License-Identifier: MIT
; Authored AIR test inputs. These are interpreter cases only.
target datalayout = "e-p:64:64-i64:64-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

; Keep a before-buffer pointer alive through a choice. No inbounds promise on
; either GEP. Odd and even lanes ultimately read input[t+1] and input[t].
define void @window(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %t) {
  %first = getelementptr float, ptr addrspace(1) %in, i64 -3
  %next = getelementptr float, ptr addrspace(1) %in, i64 -2
  %odd = trunc i32 %t to i1
  %base = select i1 %odd, ptr addrspace(1) %next, ptr addrspace(1) %first
  %offset = add i32 %t, 3
  %at = getelementptr float, ptr addrspace(1) %base, i32 %offset
  %x = load float, ptr addrspace(1) %at, align 4
  %dst = getelementptr float, ptr addrspace(1) %out, i32 %t
  store float %x, ptr addrspace(1) %dst, align 4
  ret void
}

; W-223 narrow path after specialization. Only the first two words of
; the merged read are consumed, including at the final half4.
define void @bias(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %t) {
  %i = shl i32 %t, 2
  %at = getelementptr half, ptr addrspace(1) %in, i32 %i
  %both = load <4 x float>, ptr addrspace(1) %at, align 16
  %first = shufflevector <4 x float> %both, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %h = bitcast <2 x float> %first to <4 x half>
  %bias = fpext <4 x half> %h to <4 x float>
  %dst = getelementptr <4 x float>, ptr addrspace(1) %out, i32 %t
  store <4 x float> %bias, ptr addrspace(1) %dst, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2, !3}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 4, i32 0, i32 0}
!2 = !{ptr @window, !4, !5}
!3 = !{ptr @bias, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
