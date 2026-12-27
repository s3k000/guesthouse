# SPDX-License-Identifier: MIT
"""Compile DXIL typed buffer operations that differ in width from the view."""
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
    for token in ['air.read_texture_buffer_1d', 'air.write_texture_buffer_1d', *expected]:
        assert token in text, (name, token)
    assert 'fptrunc half' not in text, name

check('half-to-float', 8, 9, 'float', 'f32', ['fpext '])
check('float-to-half', 9, 8, 'float', 'f32', ['fptrunc '])
check('short-to-int', 2, 4, 'i32', 'i32', ['sext '])
check('ushort-to-uint', 3, 5, 'i32', 'i32', ['zext '])
check('int-to-short', 4, 2, 'i32', 'i32', ['trunc '])
check('native-half', 8, 8, 'half', 'f16', ['v4f16'])
