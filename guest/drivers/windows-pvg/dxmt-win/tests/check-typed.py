# SPDX-License-Identifier: MIT
"""Check typed DXIL operations and mixed colour and depth views in one range."""
from pathlib import Path
import struct
import subprocess
import sys

tools = Path(sys.argv[1]) / '.tools'
out = Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
llvm = tools / 'llvm15-mac/bin'

def words(*v):
    return struct.pack('<%dI' % len(v), *v)

def chunk(tag, data):
    return b'DXBC' + bytes(16) + words(1, 44 + len(data), 1, 36) + tag + words(len(data)) + data

def compile_ir(name, source, root):
    data = subprocess.run([llvm / 'llvm-as', '-o', '-', '-'], input=source.encode(),
                          stdout=subprocess.PIPE, check=True).stdout
    program = words(0x50065, 6 + len(data) // 4) + b'DXIL' + words(0x105, 16, len(data)) + data
    shader = out / (name + '.dxil')
    shader.write_bytes(chunk(b'DXIL', program))
    lib = out / (name + '.metallib')
    subprocess.run([tools / 'airconv-mac/bin/airconvtest', shader, lib, 'cs_main', root], check=True)
    data = lib.read_bytes()
    start = data.index(b'BC\xc0\xde')
    length = struct.unpack_from('<I', data, start - 8)[0]
    ir = out / (name + '.ll')
    subprocess.run([llvm / 'llvm-dis', '-o', ir, '-'], input=data[start:start+length], check=True)
    text = ir.read_text()
    return text

# One descriptor table with an SRV at t0 and a UAV at u0.
root = out / 'typed.rts'
root.write_bytes(chunk(b'RTS0', words(1, 1, 24, 0, 84, 0, 0, 0, 36, 2, 44,
                                    0, 1, 0, 0, 0, 1, 1, 0, 0, 1)))

def check(name, src, dst, ty, kind, expected):
    # Resource metadata carries the sample type. The operation and ResRet
    # carry the shader type. Keep a real arithmetic use between load/store.
    op = 'fadd' if ty in ('half', 'float') else 'add'
    one = '1.0' if op == 'fadd' else '1'
    source = f'''target triple = "dxil-ms-dx"
%dx.types.Handle = type {{ i8* }}
%dx.types.ResRet.{kind} = type {{ {ty}, {ty}, {ty}, {ty}, i32 }}
declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)
declare %dx.types.ResRet.{kind} @dx.op.bufferLoad.{kind}(i32, %dx.types.Handle, i32, i32)
declare void @dx.op.bufferStore.{kind}(i32, %dx.types.Handle, i32, i32, {ty}, {ty}, {ty}, {ty}, i8)
define void @main() {{
  %t = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 0, i1 false)
  %u = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %r = call %dx.types.ResRet.{kind} @dx.op.bufferLoad.{kind}(i32 68, %dx.types.Handle %t, i32 0, i32 undef)
  %v = extractvalue %dx.types.ResRet.{kind} %r, 0
  %x = {op} {ty} %v, {one}
  call void @dx.op.bufferStore.{kind}(i32 69, %dx.types.Handle %u, i32 0, i32 undef, {ty} %x, {ty} undef, {ty} undef, {ty} undef, i8 1)
  ret void
}}
!dx.shaderModel = !{{!0}}
!dx.entryPoints = !{{!1}}
!dx.resources = !{{!2}}
!0 = !{{!"cs", i32 6, i32 5}}
!1 = !{{void ()* @main, !"main", null, !2, !9}}
!2 = !{{!3, !4, null, null}}
!3 = !{{!5}}
!4 = !{{!6}}
!5 = !{{i32 0, i8* undef, !"src", i32 0, i32 0, i32 1, i32 10, i32 0, !7}}
!6 = !{{i32 0, i8* undef, !"dst", i32 0, i32 0, i32 1, i32 10, i1 false, i1 false, i1 false, !8}}
!7 = !{{i32 0, i32 {src}}}
!8 = !{{i32 0, i32 {dst}}}
!9 = !{{i32 4, !10}}
!10 = !{{i32 1, i32 1, i32 1}}
'''
    text = compile_ir(name, source, root)
    for token in ['air.read_texture_buffer_1d', 'air.write_texture_buffer_1d', *expected]:
        assert token in text, (name, token)
    assert 'fptrunc half' not in text, name

check('half-to-float', 8, 9, 'float', 'f32', ['fpext '])
check('float-to-half', 9, 8, 'float', 'f32', ['fptrunc '])
check('short-to-int', 2, 4, 'i32', 'i32', ['sext '])
check('ushort-to-uint', 3, 5, 'i32', 'i32', ['zext '])
check('int-to-short', 4, 2, 'i32', 'i32', ['trunc '])
check('native-half', 8, 8, 'half', 'f16', ['v4f16'])

# The same unbounded SRV range holds a colour texture and a shadow map.
# Use the green and blue lanes in the result. A depth read loses both.
mixed_root = out / 'mixed.rts'
mixed_root.write_bytes(chunk(b'RTS0', words(
    1, 2, 24, 0, 124, 0, 0, 0, 48, 0, 0, 96,
    2, 56, 1, 1, 0, 0, 0, 0, 0xffffffff, 0, 24, 1,
    1, 104, 3, 2, 0, 0, 0)))

def mixed(name, cmp_op, cmp_opcode, cmp_offsets, component):
    source = f'''target triple = "dxil-ms-dx"
%dx.types.Handle = type {{ i8* }}
%dx.types.ResRet.f32 = type {{ float, float, float, float, i32 }}
declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)
declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)
declare %dx.types.ResRet.f32 @dx.op.{cmp_op}.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)
declare void @dx.op.bufferStore.f32(i32, %dx.types.Handle, i32, i32, float, float, float, float, i8)
define void @main() {{
  %t = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 1, i1 false)
  %d = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 0, i32 3, i1 false)
  %s = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 0, i32 0, i1 false)
  %c = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 1, i32 1, i1 false)
  %u = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 0, i32 0, i1 false)
  %tex = call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, %dx.types.Handle %t, %dx.types.Handle %s, float 0.5, float 0.5, float undef, float undef, i32 0, i32 0, i32 undef, float 0.0)
  %shadow = call %dx.types.ResRet.f32 @dx.op.{cmp_op}.f32(i32 {cmp_opcode}, %dx.types.Handle %d, %dx.types.Handle %c, float 0.5, float 0.5, float undef, float undef, i32 0, i32 0, i32 {cmp_offsets}, float 0.5)
  %g = extractvalue %dx.types.ResRet.f32 %tex, 1
  %b = extractvalue %dx.types.ResRet.f32 %tex, 2
  %v = extractvalue %dx.types.ResRet.f32 %shadow, 0
  call void @dx.op.bufferStore.f32(i32 69, %dx.types.Handle %u, i32 0, i32 undef, float %g, float %b, float %v, float 1.0, i8 15)
  ret void
}}
!dx.shaderModel = !{{!0}}
!dx.entryPoints = !{{!1}}
!dx.resources = !{{!2}}
!0 = !{{!"cs", i32 6, i32 5}}
!1 = !{{void ()* @main, !"main", null, !2, !9}}
!2 = !{{!3, !4, null, !11}}
!3 = !{{!5}}
!4 = !{{!6}}
!5 = !{{i32 0, i8* undef, !"textures", i32 24, i32 0, i32 -1, i32 2, i32 0, !7}}
!6 = !{{i32 0, i8* undef, !"out", i32 0, i32 0, i32 1, i32 10, i1 false, i1 false, i1 false, !8}}
!7 = !{{i32 0, i32 {component}}}
!8 = !{{i32 0, i32 9}}
!9 = !{{i32 4, !10}}
!10 = !{{i32 1, i32 1, i32 1}}
!11 = !{{!12, !13}}
!12 = !{{i32 0, i8* undef, !"linear", i32 0, i32 0, i32 1, i32 0, null}}
!13 = !{{i32 1, i8* undef, !"shadow", i32 0, i32 1, i32 1, i32 1, null}}
'''
    text = compile_ir(name, source, mixed_root)
    colour = 'v4f16' if component == 8 else 'v4f32'
    compare = 'gather' if cmp_opcode == 74 else 'sample'
    assert '@air.sample_texture_2d.' + colour in text, name
    assert '@air.' + compare + '_compare_depth_2d.' in text, name
    assert '@air.sample_depth_2d.' not in text, name

mixed('colour-shadow', 'sampleCmpLevelZero', 65, 'undef', 8)
mixed('colour-gather', 'textureGatherCmp', 74, '0', 9)
