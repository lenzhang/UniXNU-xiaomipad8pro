; SPDX-License-Identifier: MIT
; The bias read of a convolution kernel, written from scratch in the shape LLVM leaves it in
; (W-223): the function constant `wide` says whether the buffer holds float4 or half4, and both
; reads are one `load <4 x float>, align 16` before the choice. The half4 side steps by 8 bytes and
; uses the first 8 of the 16; the float4 side steps by 16. In MSL:
;   constant half *p = bias + ushort(i * (wide ? 8 : 4));
;   out[i] = wide ? *(constant float4 *)p : float4(*(constant half4 *)p);
;
; `merged_widths` is the same read with five alternatives, as today's compiler merges them: `kind`
; picks a float4 (0), a half4 (1), a half2 (2), a half read into four lanes (3), or a packed half4
; that starts one half into the buffer (4). Each narrow one is lanes of the same float4 load as
; lanes of its own width, all before the choice. `merged_halves` has a half4 (0) or a half2 (1) in
; one half4 load: no width tells the two apart, only the 4 byte steps do.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

@wide.MTL_FC_INIT_0 = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@kind.MTL_FC_INIT_1 = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4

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

define void @merged_widths(ptr addrspace(2) %bias, ptr addrspace(1) %out, i32 %i) {
entry:
  %kind = load i32, ptr addrspace(2) @kind.MTL_FC_INIT_1, align 4
  %shift = icmp eq i32 %kind, 4
  %shifted = zext i1 %shift to i32
  %is2 = icmp eq i32 %kind, 2
  %is3 = icmp eq i32 %kind, 3
  %is0 = icmp eq i32 %kind, 0
  %step23 = select i1 %is2, i32 2, i32 1
  %is23 = or i1 %is2, %is3
  %step123 = select i1 %is23, i32 %step23, i32 4
  %step = select i1 %is0, i32 8, i32 %step123
  %halves = mul i32 %i, %step
  %index = add i32 %halves, %shifted
  %offset = zext i32 %index to i64
  %p = getelementptr inbounds half, ptr addrspace(2) %bias, i64 %offset
  %all = load <4 x float>, ptr addrspace(2) %p, align 16
  %longs = bitcast <4 x float> %all to <2 x i64>
  %long = extractelement <2 x i64> %longs, i64 0
  %h4 = bitcast i64 %long to <4 x half>
  %from4 = call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %h4)
  %words = bitcast <4 x float> %all to <4 x i32>
  %word = extractelement <4 x i32> %words, i64 0
  %h2 = bitcast i32 %word to <2 x half>
  %shorts = bitcast <4 x float> %all to <8 x half>
  switch i32 %kind, label %done [
    i32 0, label %float4
    i32 2, label %half2
    i32 3, label %half1
  ]

float4:
  br label %done

half2:
  %two = call fast <2 x float> @air.convert.f.v2f32.f.v2f16(<2 x half> %h2)
  %from2 = shufflevector <2 x float> %two, <2 x float> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  br label %done

half1:
  %splat = shufflevector <8 x half> %shorts, <8 x half> undef, <4 x i32> zeroinitializer
  %from1 = call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %splat)
  br label %done

done:
  %value = phi <4 x float> [ %from4, %entry ], [ %all, %float4 ], [ %from2, %half2 ], [ %from1, %half1 ]
  %element = zext i32 %i to i64
  %q = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %element
  store <4 x float> %value, ptr addrspace(1) %q, align 16
  ret void
}

define void @merged_halves(ptr addrspace(2) %bias, ptr addrspace(1) %out, i32 %i) {
entry:
  %kind = load i32, ptr addrspace(2) @kind.MTL_FC_INIT_1, align 4
  %whole = icmp eq i32 %kind, 0
  %step = select i1 %whole, i32 4, i32 2
  %halves = mul i32 %i, %step
  %offset = zext i32 %halves to i64
  %p = getelementptr inbounds half, ptr addrspace(2) %bias, i64 %offset
  %all = load <4 x half>, ptr addrspace(2) %p, align 8
  %from4 = call fast <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %all)
  br i1 %whole, label %done, label %half2

half2:
  %h2 = shufflevector <4 x half> %all, <4 x half> poison, <2 x i32> <i32 0, i32 1>
  %two = call fast <2 x float> @air.convert.f.v2f32.f.v2f16(<2 x half> %h2)
  %from2 = shufflevector <2 x float> %two, <2 x float> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  br label %done

done:
  %value = phi <4 x float> [ %from4, %entry ], [ %from2, %half2 ]
  %element = zext i32 %i to i64
  %q = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %element
  store <4 x float> %value, ptr addrspace(1) %q, align 16
  ret void
}

declare <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half>)
declare <2 x float> @air.convert.f.v2f32.f.v2f16(<2 x half>)

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2, !10, !11}
!air.function_constants = !{!8, !12}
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
!10 = !{ptr @merged_widths, !3, !4}
!11 = !{ptr @merged_halves, !3, !4}
!12 = !{ptr addrspace(2) @kind.MTL_FC_INIT_1, !"int", !"kind", i32 1}
