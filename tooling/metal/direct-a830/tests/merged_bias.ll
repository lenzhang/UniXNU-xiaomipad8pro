; SPDX-License-Identifier: MIT
; The bias read of a convolution kernel, written from scratch in the shape LLVM leaves it in
; (W-223): the function constant `wide` says whether the buffer holds float4 or half4, and both
; reads are one `load <4 x float>, align 16` before the choice. The half4 side steps by 8 bytes and
; uses the first 8 of the 16; the float4 side steps by 16. In MSL:
;   constant half *p = bias + ushort(i * (wide ? 8 : 4));
;   out[i] = wide ? *(constant float4 *)p : float4(*(constant half4 *)p);
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

@wide.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

define void @merged_bias(ptr addrspace(2) %bias, ptr addrspace(1) %out, i32 %i) {
entry:
  %flag = load i8, ptr addrspace(2) @wide.MTL_FC_INIT_0, align 1, !range !9
  %narrow = icmp eq i8 %flag, 0
  %step = select i1 %narrow, i32 4, i32 8
  %halves = mul i32 %i, %step
  %index = and i32 %halves, 65532
  %offset = zext i32 %index to i64
  %p = getelementptr inbounds half, ptr addrspace(2) %bias, i64 %offset
  %both = load <4 x float>, ptr addrspace(2) %p, align 16
  br i1 %narrow, label %half4, label %done

half4:
  %low = shufflevector <4 x float> %both, <4 x float> poison, <2 x i32> <i32 0, i32 1>
  %bits = bitcast <2 x float> %low to <4 x half>
  %converted = call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %bits)
  br label %done

done:
  %value = phi <4 x float> [ %both, %entry ], [ %converted, %half4 ]
  %element = zext i32 %i to i64
  %q = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %element
  store <4 x float> %value, ptr addrspace(1) %q, align 16
  ret void
}

declare <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half>)

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.function_constants = !{!8}
!0 = !{i32 2, i32 8, i32 0}
!1 = !{!"Metal", i32 3, i32 1, i32 0}
!2 = !{ptr @merged_bias, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 28, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"bias"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!8 = !{ptr addrspace(2) @wide.MTL_FC_INIT_0, !"bool", !"wide", i32 0}
!9 = !{i8 0, i8 2}
