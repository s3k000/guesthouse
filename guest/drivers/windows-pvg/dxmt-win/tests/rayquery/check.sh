#!/bin/sh
# SPDX-License-Identifier: MIT
# Usage: sh check.sh ROOT OUT after airconv-build.sh ROOT airconv_mac
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tools=$1/.tools
out=$2
mkdir -p "$out"
"$tools/llvm15-mac/bin/llvm-as" "$here/query.ll" -o "$out/query.bc"
python3 "$here/fixture.py" "$out"
for kind in root table; do
    "$tools/airconv-mac/bin/airconvtest" "$out/query.dxil" "$out/$kind.metallib" cs_main "$out/$kind.rts"
done
