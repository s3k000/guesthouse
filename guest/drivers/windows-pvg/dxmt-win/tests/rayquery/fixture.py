# SPDX-License-Identifier: MIT
"""Wrap a unit test LLVM module for airconv and make D3D12 root signatures."""
from pathlib import Path
import struct
import sys

def words(*v):
    return struct.pack('<%dI' % len(v), *v)

def chunk(tag, data):
    return b'DXBC' + bytes(16) + words(1, 44 + len(data), 1, 36) + tag + words(len(data)) + data

out = Path(sys.argv[1])
code = (out / 'query.bc').read_bytes()
program = words(0x50065, 6 + len(code) // 4) + b'DXIL' + words(0x105, 16, len(code)) + code
(out / 'query.dxil').write_bytes(chunk(b'DXIL', program))
for table in (False, True):
    # t0 at byte zero, u0 at byte eight. A table holds one AS SRV.
    srv = words(1, 56, 0, 1, 0, 0, 0) if table else words(0, 0)
    sig = words(1, 2, 24, 0, 56 + len(srv), 0)
    sig += words(0 if table else 3, 0, 48, 4, 0, 48 + len(srv)) + srv + words(0, 0)
    (out / ('table.rts' if table else 'root.rts')).write_bytes(chunk(b'RTS0', sig))
