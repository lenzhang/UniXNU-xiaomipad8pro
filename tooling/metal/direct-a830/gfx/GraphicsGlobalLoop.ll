; SPDX-License-Identifier: MIT
; A read-only offset table, a uniform loop count, and separate data and atomic
; buffers. The three table entries are needed three times per iteration.
define <4 x float> @global_loop_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %table, ptr addrspace(1) noundef %count, ptr addrspace(1) noundef %stats, ptr addrspace(1) noundef %data) {
entry:
  %n = load i32, ptr addrspace(1) %count, align 4
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next_i, %loop ]
  %sum = phi float [ 0.000000e+00, %entry ], [ %next_sum, %loop ]
  %t0a = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0a32 = load i32, ptr addrspace(1) %t0a, align 4
  %t1a = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1a32 = load i32, ptr addrspace(1) %t1a, align 4
  %t2a = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2a32 = load i32, ptr addrspace(1) %t2a, align 4
  %o0a = zext i32 %o0a32 to i64
  %o1a = zext i32 %o1a32 to i64
  %o2a = zext i32 %o2a32 to i64
  %i64 = zext i32 %i to i64
  %a0i = add i64 %o0a, %i64
  %a1i = add i64 %o1a, %i64
  %a2i = add i64 %o2a, %i64
  %a0p = getelementptr float, ptr addrspace(1) %data, i64 %a0i
  %a0 = load float, ptr addrspace(1) %a0p, align 4
  %a1p = getelementptr float, ptr addrspace(1) %data, i64 %a1i
  %a1 = load float, ptr addrspace(1) %a1p, align 4
  %a2p = getelementptr float, ptr addrspace(1) %data, i64 %a2i
  %a2 = load float, ptr addrspace(1) %a2p, align 4
  %a01 = fadd float %a0, %a1
  %a = fadd float %a01, %a2
  %old0 = atomicrmw add ptr addrspace(1) %stats, i64 1 monotonic, align 8
  %i1 = add i32 %i, 1
  %i1_64 = zext i32 %i1 to i64
  %t0b = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0b32 = load i32, ptr addrspace(1) %t0b, align 4
  %t1b = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1b32 = load i32, ptr addrspace(1) %t1b, align 4
  %t2b = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2b32 = load i32, ptr addrspace(1) %t2b, align 4
  %o0b = zext i32 %o0b32 to i64
  %o1b = zext i32 %o1b32 to i64
  %o2b = zext i32 %o2b32 to i64
  %b0i = add i64 %o0b, %i1_64
  %b1i = add i64 %o1b, %i1_64
  %b2i = add i64 %o2b, %i1_64
  %b0p = getelementptr float, ptr addrspace(1) %data, i64 %b0i
  %b0 = load float, ptr addrspace(1) %b0p, align 4
  %b1p = getelementptr float, ptr addrspace(1) %data, i64 %b1i
  %b1 = load float, ptr addrspace(1) %b1p, align 4
  %b2p = getelementptr float, ptr addrspace(1) %data, i64 %b2i
  %b2 = load float, ptr addrspace(1) %b2p, align 4
  %b01 = fadd float %b0, %b1
  %b = fadd float %b01, %b2
  %old1 = atomicrmw or ptr addrspace(1) %stats, i64 2 monotonic, align 8
  %i2 = add i32 %i, 2
  %i2_64 = zext i32 %i2 to i64
  %t0c = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0c32 = load i32, ptr addrspace(1) %t0c, align 4
  %t1c = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1c32 = load i32, ptr addrspace(1) %t1c, align 4
  %t2c = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2c32 = load i32, ptr addrspace(1) %t2c, align 4
  %o0c = zext i32 %o0c32 to i64
  %o1c = zext i32 %o1c32 to i64
  %o2c = zext i32 %o2c32 to i64
  %c0i = add i64 %o0c, %i2_64
  %c1i = add i64 %o1c, %i2_64
  %c2i = add i64 %o2c, %i2_64
  %c0p = getelementptr float, ptr addrspace(1) %data, i64 %c0i
  %c0 = load float, ptr addrspace(1) %c0p, align 4
  %c1p = getelementptr float, ptr addrspace(1) %data, i64 %c1i
  %c1 = load float, ptr addrspace(1) %c1p, align 4
  %c2p = getelementptr float, ptr addrspace(1) %data, i64 %c2i
  %c2 = load float, ptr addrspace(1) %c2p, align 4
  %c01 = fadd float %c0, %c1
  %c = fadd float %c01, %c2
  %ab = fadd float %a, %b
  %abc = fadd float %ab, %c
  %next_sum = fadd float %sum, %abc
  %next_i = add i32 %i, 1
  %more = icmp ult i32 %next_i, %n
  br i1 %more, label %loop, label %exit

exit:
  %result = phi float [ 0.000000e+00, %entry ], [ %next_sum, %loop ]
  %o0 = insertelement <4 x float> zeroinitializer, float %result, i64 0
  ret <4 x float> %o0
}

define <4 x float> @global_atomic_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %table, ptr addrspace(1) noundef %count, ptr addrspace(1) noundef %stats, ptr addrspace(1) noundef %data) {
entry:
  %n = load i32, ptr addrspace(1) %count, align 4
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next_i, %loop ]
  %sum = phi float [ 0.000000e+00, %entry ], [ %next_sum, %loop ]
  %t0a = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0a32 = load i32, ptr addrspace(1) %t0a, align 4
  %t1a = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1a32 = load i32, ptr addrspace(1) %t1a, align 4
  %t2a = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2a32 = load i32, ptr addrspace(1) %t2a, align 4
  %o0a = zext i32 %o0a32 to i64
  %o1a = zext i32 %o1a32 to i64
  %o2a = zext i32 %o2a32 to i64
  %i64 = zext i32 %i to i64
  %a0i = add i64 %o0a, %i64
  %a1i = add i64 %o1a, %i64
  %a2i = add i64 %o2a, %i64
  %a0p = getelementptr float, ptr addrspace(1) %data, i64 %a0i
  %a0 = load float, ptr addrspace(1) %a0p, align 4
  %a1p = getelementptr float, ptr addrspace(1) %data, i64 %a1i
  %a1 = load float, ptr addrspace(1) %a1p, align 4
  %a2p = getelementptr float, ptr addrspace(1) %data, i64 %a2i
  %a2 = load float, ptr addrspace(1) %a2p, align 4
  %a01 = fadd float %a0, %a1
  %a = fadd float %a01, %a2
  %old0 = atomicrmw add ptr addrspace(1) %table, i64 1 monotonic, align 8
  %i1 = add i32 %i, 1
  %i1_64 = zext i32 %i1 to i64
  %t0b = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0b32 = load i32, ptr addrspace(1) %t0b, align 4
  %t1b = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1b32 = load i32, ptr addrspace(1) %t1b, align 4
  %t2b = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2b32 = load i32, ptr addrspace(1) %t2b, align 4
  %o0b = zext i32 %o0b32 to i64
  %o1b = zext i32 %o1b32 to i64
  %o2b = zext i32 %o2b32 to i64
  %b0i = add i64 %o0b, %i1_64
  %b1i = add i64 %o1b, %i1_64
  %b2i = add i64 %o2b, %i1_64
  %b0p = getelementptr float, ptr addrspace(1) %data, i64 %b0i
  %b0 = load float, ptr addrspace(1) %b0p, align 4
  %b1p = getelementptr float, ptr addrspace(1) %data, i64 %b1i
  %b1 = load float, ptr addrspace(1) %b1p, align 4
  %b2p = getelementptr float, ptr addrspace(1) %data, i64 %b2i
  %b2 = load float, ptr addrspace(1) %b2p, align 4
  %b01 = fadd float %b0, %b1
  %b = fadd float %b01, %b2
  %old1 = atomicrmw or ptr addrspace(1) %data, i64 2 monotonic, align 8
  %i2 = add i32 %i, 2
  %i2_64 = zext i32 %i2 to i64
  %t0c = getelementptr i8, ptr addrspace(1) %table, i64 0
  %o0c32 = load i32, ptr addrspace(1) %t0c, align 4
  %t1c = getelementptr i8, ptr addrspace(1) %table, i64 4
  %o1c32 = load i32, ptr addrspace(1) %t1c, align 4
  %t2c = getelementptr i8, ptr addrspace(1) %table, i64 8
  %o2c32 = load i32, ptr addrspace(1) %t2c, align 4
  %o0c = zext i32 %o0c32 to i64
  %o1c = zext i32 %o1c32 to i64
  %o2c = zext i32 %o2c32 to i64
  %c0i = add i64 %o0c, %i2_64
  %c1i = add i64 %o1c, %i2_64
  %c2i = add i64 %o2c, %i2_64
  %c0p = getelementptr float, ptr addrspace(1) %data, i64 %c0i
  %c0 = load float, ptr addrspace(1) %c0p, align 4
  %c1p = getelementptr float, ptr addrspace(1) %data, i64 %c1i
  %c1 = load float, ptr addrspace(1) %c1p, align 4
  %c2p = getelementptr float, ptr addrspace(1) %data, i64 %c2i
  %c2 = load float, ptr addrspace(1) %c2p, align 4
  %c01 = fadd float %c0, %c1
  %c = fadd float %c01, %c2
  %ab = fadd float %a, %b
  %abc = fadd float %ab, %c
  %next_sum = fadd float %sum, %abc
  %next_i = add i32 %i, 1
  %more = icmp ult i32 %next_i, %n
  br i1 %more, label %loop, label %exit

exit:
  %result = phi float [ 0.000000e+00, %entry ], [ %next_sum, %loop ]
  %o0 = insertelement <4 x float> zeroinitializer, float %result, i64 0
  ret <4 x float> %o0
}

define <4 x float> @global_dynamic_lsl_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 8
  %x = load float, ptr addrspace(1) %q, align 4
  store float 1.000000e+00, ptr addrspace(1) %q, align 4
  %y = load float, ptr addrspace(1) %q, align 4
  %sum = fadd float %x, %y
  %out = insertelement <4 x float> zeroinitializer, float %sum, i64 0
  ret <4 x float> %out
}

define <4 x float> @global_dynamic_stores_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 8
  store float 1.000000e+00, ptr addrspace(1) %q, align 4
  store float 2.000000e+00, ptr addrspace(1) %q, align 4
  store float 3.000000e+00, ptr addrspace(1) %q, align 4
  %v = load float, ptr addrspace(1) %q, align 4
  %out = insertelement <4 x float> zeroinitializer, float %v, i64 0
  ret <4 x float> %out
}

define <4 x float> @global_dynamic_atomic_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 4
  %x = load float, ptr addrspace(1) %q, align 4
  %old = atomicrmw add ptr addrspace(1) %q, i32 1 monotonic, align 4
  %y = load float, ptr addrspace(1) %q, align 4
  %sum = fadd float %x, %y
  %oldf = sitofp i32 %old to float
  %result = fadd float %sum, %oldf
  %out = insertelement <4 x float> zeroinitializer, float %result, i64 0
  ret <4 x float> %out
}

define <4 x float> @global_dynamic_volatile_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 8
  %x = load float, ptr addrspace(1) %q, align 4
  store volatile float 1.000000e+00, ptr addrspace(1) %q, align 4
  %y = load float, ptr addrspace(1) %q, align 4
  %sum = fadd float %x, %y
  %out = insertelement <4 x float> zeroinitializer, float %sum, i64 0
  ret <4 x float> %out
}

define <4 x float> @global_dynamic_coherent_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 8
  %x = load float, ptr addrspace(1) %q, align 4
  call void @air.store.device_coherent.f32.p1f32(float 1.000000e+00, ptr addrspace(1) %q)
  %y = load float, ptr addrspace(1) %q, align 4
  %sum = fadd float %x, %y
  %out = insertelement <4 x float> zeroinitializer, float %sum, i64 0
  ret <4 x float> %out
}

declare void @air.store.device_coherent.f32.p1f32(float, ptr addrspace(1))

define <4 x float> @global_alias_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs_a, ptr addrspace(1) noundef %ptrs_b) {
entry:
  %p = load ptr addrspace(1), ptr addrspace(1) %ptrs_a, align 8
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs_b, align 8
  %x = load float, ptr addrspace(1) %p, align 4
  store float 1.000000e+00, ptr addrspace(1) %q, align 4
  %y = load float, ptr addrspace(1) %p, align 4
  %sum = fadd float %x, %y
  %out = insertelement <4 x float> zeroinitializer, float %sum, i64 0
  ret <4 x float> %out
}

define <4 x float> @global_conditional_fs(<4 x float> noundef %pos, ptr addrspace(1) noundef %ptrs, ptr addrspace(1) noundef %count) {
entry:
  %q = load ptr addrspace(1), ptr addrspace(1) %ptrs, align 8
  %n = load i32, ptr addrspace(1) %count, align 4
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next_i, %skip ]
  %sum = phi float [ 0.000000e+00, %entry ], [ %next_sum, %skip ]
  %odd = and i32 %i, 1
  %take = icmp eq i32 %odd, 0
  br i1 %take, label %conditional_load, label %skip

conditional_load:
  %v = load float, ptr addrspace(1) %q, align 4
  br label %skip

skip:
  %selected = phi float [ 0.000000e+00, %loop ], [ %v, %conditional_load ]
  %next_sum = fadd float %sum, %selected
  %next_i = add i32 %i, 1
  %more = icmp ult i32 %next_i, %n
  br i1 %more, label %loop, label %exit

exit:
  %result = phi float [ 0.000000e+00, %entry ], [ %next_sum, %skip ]
  %out = insertelement <4 x float> zeroinitializer, float %result, i64 0
  ret <4 x float> %out
}

!air.fragment = !{!0, !17, !30, !31, !32, !33, !34, !35, !36}
!air.version = !{!9}
!air.language_version = !{!10}
!0 = !{ptr @global_loop_fs, !1, !2}
!17 = !{ptr @global_atomic_fs, !1, !2}
!30 = !{ptr @global_dynamic_lsl_fs, !1, !20}
!31 = !{ptr @global_dynamic_stores_fs, !1, !20}
!32 = !{ptr @global_dynamic_atomic_fs, !1, !20}
!33 = !{ptr @global_dynamic_volatile_fs, !1, !20}
!34 = !{ptr @global_dynamic_coherent_fs, !1, !20}
!35 = !{ptr @global_alias_fs, !1, !22}
!36 = !{ptr @global_conditional_fs, !1, !24}
!20 = !{!12, !21}
!21 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"device float *", !"air.arg_name", !"ptrs"}
!22 = !{!12, !21, !23}
!23 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"device float *", !"air.arg_name", !"ptrs_b"}
!24 = !{!12, !21, !14}
!1 = !{!11}
!11 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!12, !13, !14, !15, !16}
!12 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 12, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"GlobalTable", !"air.arg_name", !"table"}
!14 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!15 = !{i32 3, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"atomic_ulong", !"air.arg_name", !"stats"}
!16 = !{i32 4, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"data"}
!9 = !{i32 2, i32 8, i32 0}
!10 = !{!"Metal", i32 3, i32 1, i32 0}
