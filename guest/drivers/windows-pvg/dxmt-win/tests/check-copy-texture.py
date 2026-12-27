# SPDX-License-Identifier: MIT
"""Run winemetal's encoding of a whole texture's copy (CopyResource) on the CPU.

python3 check-copy-texture.py DXMT OUT: DXMT as build.sh patches it (ROOT/build/dxmt-win/src)."""
from pathlib import Path
import os
import subprocess
import sys

dxmt, out = map(Path, sys.argv[1:3])
here = Path(__file__).resolve().parent
out.mkdir(parents=True, exist_ok=True)
# The blit half of the encoder. The rest of the file needs the whole of winemetal.
text = (here.parent / 'wm_kosm_enc_bc.c').read_text()
start = text.index('static void emit_copy_buf_tex(')
(out / 'blit.inc').write_text(text[start:text.index('\n}\n', text.index('*handle_blit_cmd(')) + 3])
subprocess.run([os.environ.get('HOST_CC', '/usr/bin/clang'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused', '-Wno-unused-parameter', '-Wno-unknown-pragmas', '-fsanitize=address,undefined',
                '-I', here.parent, '-I', here.parent.parent / 'ruxnwddm', '-I', dxmt / 'src/winemetal', '-I', out,
                here / 'copy_texture_wire_test.c', '-o', out / 'copy-texture'], check=True)
sys.exit(subprocess.run([(out / 'copy-texture').resolve()], timeout=60).returncode)
