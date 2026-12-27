#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Write shapes.ll: AIR that Metal's optimizer makes and its source language cannot spell.

Integers of other widths, pointers that start before their buffer, private variables written through
another type. Every kernel is k(device const uint *x [[buffer(0)]], device uint *y [[buffer(1)]],
uint i [[thread_position_in_grid]]); cases.py has the answers.
"""
import sys

HEAD = '''target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"
'''
X, Y = 'i32 addrspace(1)*', 'i32 addrspace(1)*'
kernels = {}


def put(k, value, slot, ty='i32'):
    """Store VALUE at word SLOT of thread %i's words."""
    kind = '' if ty == 'i32' else f'  %pc{slot} = bitcast i32 addrspace(1)* %p{slot} to {ty} addrspace(1)*\n'
    return (f'  %a{slot} = add i32 %base, {slot}\n  %b{slot} = zext i32 %a{slot} to i64\n'
            f'  %p{slot} = getelementptr inbounds i32, i32 addrspace(1)* %y, i64 %b{slot}\n{kind}'
            f'  store {ty} {value}, {ty} addrspace(1)* %p{"" if ty == "i32" else "c"}{slot}, align 4\n')


INPUTS = '''  %base = shl i32 %i, 3
  %two = shl i32 %i, 1
  %at0 = zext i32 %two to i64
  %q0 = getelementptr inbounds i32, i32 addrspace(1)* %x, i64 %at0
  %x0 = load i32, i32 addrspace(1)* %q0, align 4
  %q1 = getelementptr inbounds i32, i32 addrspace(1)* %q0, i64 1
  %x1 = load i32, i32 addrspace(1)* %q1, align 4
'''


def arithmetic(width):
    """Every operator on iWIDTH: its zero and sign extension, and it compared with the second operand."""
    for op in ['add', 'sub', 'mul', 'udiv', 'urem', 'sdiv', 'srem', 'shl', 'lshr', 'ashr']:
        body = INPUTS + f'  %a = trunc i32 %x0 to i{width}\n  %b = trunc i32 %x1 to i{width}\n'
        n = '%b'
        if op in ('shl', 'lshr', 'ashr'):
            body += f'  %n = urem i{width} %b, {width}\n'
            n = '%n'
        body += (f'  %v = {op} i{width} %a, {n}\n  %r0 = zext i{width} %v to i32\n  %r1 = sext i{width} %v to i32\n'
                 f'  %c2 = icmp slt i{width} %v, %b\n  %r2 = zext i1 %c2 to i32\n'
                 f'  %c3 = icmp ult i{width} %v, %b\n  %r3 = zext i1 %c3 to i32\n'
                 f'  %r4 = sitofp i{width} %v to float\n  %r5 = uitofp i{width} %v to float\n'
                 f'  %m = select i1 %c2, i{width} %v, i{width} %b\n  %r6 = sext i{width} %m to i32\n')
        body += ''.join(put(kernels, f'%r{s}', s) for s in (0, 1, 2, 3))
        body += put(kernels, '%r4', 4, 'float') + put(kernels, '%r5', 5, 'float') + put(kernels, '%r6', 6)
        kernels[f'i{width}_{op}'] = body


CALLS = (('smin', 2), ('smax', 2), ('umin', 2), ('umax', 2), ('sadd.sat', 2), ('ssub.sat', 2), ('uadd.sat', 2), ('usub.sat', 2),
         ('abs', 1), ('ctlz', 1), ('cttz', 1), ('ctpop', 1), ('bitreverse', 1), ('fshl', 3), ('fshr', 3))
declared = []


def calls(width, lanes=1):
    """LLVM's own integer operations, which its optimizer overloads on the width it narrowed a value to."""
    ty = f'i{width}' if lanes == 1 else f'<{lanes} x i{width}>'
    over = f'i{width}' if lanes == 1 else f'v{lanes}i{width}'
    body = '  %base = shl i32 %i, 4\n' + INPUTS.split('\n', 1)[1]
    for n in 'ab':
        x = f'%x{"ab".index(n)}'
        # Wider than a word: the first word again above it.
        body += (f'  %{n}w = zext i32 {x} to i64\n  %{n}h = shl i64 %{n}w, 32\n  %{n}l = or i64 %{n}h, %{n}w\n'
                 f'  %{n}{"" if lanes == 1 else "s"} = trunc i64 %{n}l to i{width}\n')
        if lanes > 1:
            body += f'  %{n}v = insertelement {ty} undef, i{width} 1, i32 0\n  %{n} = insertelement {ty} %{n}v, i{width} %{n}s, i32 1\n'
    for slot, (op, count) in enumerate(CALLS):
        flag = [', i1 false', ', i1'] if op in ('abs', 'ctlz', 'cttz') else ['', '']
        given = [f'{ty} %a', f'{ty} %b', f'{ty} ' + (str(3) if lanes == 1 else f'<{", ".join([f"i{width} 3"] * lanes)}>')][:count]
        declared.append(f'declare {ty} @llvm.{op}.{over}({", ".join([ty] * count)}{flag[1]})')
        body += f'  %v{slot} = call {ty} @llvm.{op}.{over}({", ".join(given)}{flag[0]})\n'
        one = f'%v{slot}'
        if lanes > 1:
            one = f'%o{slot}'
            body += f'  {one} = extractelement {ty} %v{slot}, i32 1\n'
        # Folded to a word, high part first, so that every bit of a wide one counts.
        body += (f'  %z{slot} = zext i{width} {one} to i64\n  %y{slot} = lshr i64 %z{slot}, 32\n  %w{slot} = xor i64 %z{slot}, %y{slot}\n'
                 f'  %r{slot} = trunc i64 %w{slot} to i32\n') + put(0, f'%r{slot}', slot)
    kernels[f'i{width}_calls' + ('' if lanes == 1 else f'_{lanes}')] = body


def loops():
    # A counter of five bits that wraps, is read with its sign, and steps a product.
    kernels['i5_loop'] = INPUTS + '''  %s = trunc i32 %x0 to i5
  %k = trunc i32 %x1 to i5
  br label %loop
loop:
  %c = phi i5 [ %s, %0 ], [ %c2, %loop ]
  %n = phi i32 [ 0, %0 ], [ %n2, %loop ]
  %sum = phi i32 [ 0, %0 ], [ %sum2, %loop ]
  %neg = phi i32 [ 0, %0 ], [ %neg2, %loop ]
  %f = phi float [ 0.0, %0 ], [ %f2, %loop ]
  %w = sext i5 %c to i32
  %p = mul i5 %c, %k
  %pw = sext i5 %p to i32
  %t = mul i32 %w, 100
  %u = add i32 %t, %pw
  %sum2 = add i32 %sum, %u
  %isneg = icmp slt i5 %c, 0
  %one = zext i1 %isneg to i32
  %neg2 = add i32 %neg, %one
  %g = sitofp i5 %p to float
  %f2 = fadd float %f, %g
  %c2 = add i5 %c, %k
  %n2 = add nuw nsw i32 %n, 1
  %done = icmp eq i32 %n2, 37
  br i1 %done, label %out, label %loop
out:
  %last = zext i5 %c2 to i32
''' + put(0, '%sum2', 0) + put(0, '%neg2', 1) + put(0, '%last', 2) + put(0, '%f2', 3, 'float')
    # The exit test is the narrow counter's own, as LLVM leaves it: up through the sign to zero.
    kernels['i5_exit'] = INPUTS + '''  %s = trunc i32 %x0 to i5
  %start = or i5 %s, -16
  br label %loop
loop:
  %c = phi i5 [ %start, %0 ], [ %c2, %loop ]
  %sum = phi i32 [ 0, %0 ], [ %sum2, %loop ]
  %w = sext i5 %c to i32
  %sq = mul i32 %w, %w
  %sum2 = add i32 %sum, %sq
  %c2 = add i5 %c, 1
  %more = icmp slt i5 %c, -1
  br i1 %more, label %loop, label %out
out:
  %last = zext i5 %c2 to i32
''' + put(0, '%sum2', 0) + put(0, '%last', 1)


def pointers():
    # x[0] is how far before the words at x + 8 the pointer starts, negative.
    head = '''  %base = shl i32 %i, 3
  %d32 = load i32, i32 addrspace(1)* %x, align 4
  %i1 = sub i32 %d32, %i
  %d = sext i32 %i1 to i64
'''
    for name, start in {'before_loop': '  %before = getelementptr i32, i32 addrspace(1)* %x, i64 %d\n',
                        'before_records': '''  %rec = bitcast i32 addrspace(1)* %x to {i32, i32, i32} addrspace(1)*
  %rp = getelementptr {i32, i32, i32}, {i32, i32, i32} addrspace(1)* %rec, i64 %d, i32 1
  %before = bitcast i32 addrspace(1)* %rp to i32 addrspace(1)*
'''}.items():
        lanes = 'i64 1' if name == 'before_loop' else 'i64 3'
        first = 0 if name == 'before_loop' else 1
        scale = 1 if name == 'before_loop' else 3
        kernels[name] = head + start + f'''  %i3 = mul i32 %i1, {scale}
  %w0 = add i32 %i3, {first}
  br label %loop
loop:
  %n = phi i32 [ 0, %0 ], [ %m, %next ]
  %at = phi i32 [ %w0, %0 ], [ %at2, %next ]
  %p = phi i32 addrspace(1)* [ %before, %0 ], [ %q, %next ]
  %sum = phi i32 [ 0, %0 ], [ %total, %next ]
  %in = icmp sge i32 %at, 0
  br i1 %in, label %read, label %next
read:
  %v = load i32, i32 addrspace(1)* %p, align 4
  br label %next
next:
  %w = phi i32 [ 0, %loop ], [ %v, %read ]
  %s3 = mul i32 %sum, 3
  %total = add i32 %s3, %w
  %q = getelementptr i32, i32 addrspace(1)* %p, {lanes}
  %at2 = add i32 %at, {scale}
  %m = add i32 %n, 1
  %more = icmp slt i32 %m, 9
  br i1 %more, label %loop, label %out
out:
''' + put(0, '%total', 0)
    # A choice between two such pointers, brought back inside by the address of the load.
    kernels['before_choice'] = head + '''  %before = getelementptr i32, i32 addrspace(1)* %x, i64 %d
  %e = sub i64 %d, 5
  %far = getelementptr i32, i32 addrspace(1)* %x, i64 %e
  %odd = trunc i32 %i to i1
  %p = select i1 %odd, i32 addrspace(1)* %far, i32 addrspace(1)* %before
  %back = select i1 %odd, i64 25, i64 20
  %l = getelementptr i32, i32 addrspace(1)* %p, i64 %back
  %v = load i32, i32 addrspace(1)* %l, align 4
''' + put(0, '%v', 0)


def variables():
    # Floats written as integers, or as bfloat's bits, in a loop that asks to be unrolled.
    fill = '''  %v = alloca [4 x float], align 4
  br label %fill
fill:
  %k = phi i32 [ 0, %0 ], [ %k2, %fill ]
  %f0 = shl i32 %i, 2
  %f1 = add i32 %f0, %k
  %f2 = zext i32 %f1 to i64
  %f = getelementptr inbounds i32, i32 addrspace(1)* %x, i64 %f2
  %w = load i32, i32 addrspace(1)* %f, align 4
  %cut = and i32 %w, -65536
  %k64 = zext i32 %k to i64
  %to = getelementptr inbounds [4 x float], [4 x float]* %v, i64 0, i64 %k64
  %toi = bitcast float* %to to i32*
  store i32 %cut, i32* %toi, align 4
  %k2 = add nuw nsw i32 %k, 1
  %full = icmp eq i32 %k2, 4
  br i1 %full, label %sum, label %fill, !llvm.loop !90
'''
    kernels['ints_to_floats'] = '  %base = shl i32 %i, 3\n' + fill + '''sum:
  br label %each
each:
  %j = phi i32 [ 0, %sum ], [ %j2, %each ]
  %t = phi float [ 0.0, %sum ], [ %t2, %each ]
  %j64 = zext i32 %j to i64
  %from = getelementptr inbounds [4 x float], [4 x float]* %v, i64 0, i64 %j64
  %g = load float, float* %from, align 4
  %h = fmul float %t, 2.0
  %t2 = fadd float %h, %g
  %j2 = add nuw nsw i32 %j, 1
  %end = icmp eq i32 %j2, 4
  br i1 %end, label %out, label %each, !llvm.loop !90
out:
''' + put(0, '%t2', 0, 'float')
    # The scalars of an array of complex numbers, counted through as MLX adds up a tile.
    for name, loop in {'lanes_counted': '', 'lanes_unrolled': ', !llvm.loop !90'}.items():
        kernels[name] = '''  %base = shl i32 %i, 3
  %v = alloca [4 x <2 x float>], align 8
  br label %fill
fill:
  %k = phi i32 [ 0, %0 ], [ %k2, %fill ]
  %f0 = shl i32 %i, 2
  %f1 = add i32 %f0, %k
  %f2 = zext i32 %f1 to i64
  %xv = bitcast i32 addrspace(1)* %x to <2 x float> addrspace(1)*
  %f = getelementptr inbounds <2 x float>, <2 x float> addrspace(1)* %xv, i64 %f2
  %w = load <2 x float>, <2 x float> addrspace(1)* %f, align 8
  %k64 = zext i32 %k to i64
  %to = getelementptr inbounds [4 x <2 x float>], [4 x <2 x float>]* %v, i64 0, i64 %k64
  store <2 x float> %w, <2 x float>* %to, align 8
  %k2 = add nuw nsw i32 %k, 1
  %full = icmp eq i32 %k2, 4
  br i1 %full, label %sum, label %fillL
sum:
  br label %each
each:
  %j = phi i32 [ 0, %sum ], [ %j2, %each ]
  %t = phi float [ 0.0, %sum ], [ %t2, %each ]
  %j64 = zext i32 %j to i64
  %from = getelementptr inbounds [4 x <2 x float>], [4 x <2 x float>]* %v, i64 0, i64 0, i64 %j64
  %g = load float, float* %from, align 4
  %h = fmul float %t, 2.0
  %t2 = fadd float %h, %g
  %gg = fadd float %g, 1.0
  store float %gg, float* %from, align 4
  %j2 = add nuw nsw i32 %j, 1
  %end = icmp eq i32 %j2, 8
  br i1 %end, label %out, label %eachL
out:
  %h3 = getelementptr inbounds [4 x <2 x float>], [4 x <2 x float>]* %v, i64 0, i64 3
  %z = load <2 x float>, <2 x float>* %h3, align 8
  %zx = extractelement <2 x float> %z, i32 0
  %zy = extractelement <2 x float> %z, i32 1
'''.replace('L\n', loop + '\n') + put(0, '%t2', 0, 'float') + put(0, '%zx', 1, 'float') + put(0, '%zy', 2, 'float')


def main():
    for width in (5, 6, 24):
        arithmetic(width)
        calls(width)
    calls(6, 2), calls(40)
    loops(), pointers(), variables()
    text, names = HEAD, []
    for n, (name, body) in enumerate(kernels.items()):
        text += f'\ndefine void @{name}({X} noundef %x, {Y} noundef %y, i32 noundef %i) {{\n{body}  ret void\n}}\n'
        names.append(f'!{100 + n}')
    text += '\n' + '\n'.join(declared) + '\n'
    sig = f'void ({X}, {Y}, i32)*'
    text += f'\n!air.kernel = !{{{", ".join(names)}}}\n'
    for n, name in enumerate(kernels):
        text += f'!{100 + n} = !{{{sig} @{name}, !10, !11}}\n'
    text += '''!air.version = !{!19}
!air.language_version = !{!20}
!air.compile_options = !{!15, !16}
!llvm.module.flags = !{!3}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!10 = !{}
!11 = !{!12, !13, !14}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"x"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"y"}
!14 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!15 = !{!"air.compile.denorms_disable"}
!16 = !{!"air.compile.fast_math_disable"}
!19 = !{i32 2, i32 8, i32 0}
!20 = !{!"Metal", i32 4, i32 0, i32 0}
!90 = distinct !{!90, !91}
!91 = !{!"llvm.loop.unroll.full"}
'''
    open(sys.argv[1], 'w').write(text)


if __name__ == '__main__':
    main()
