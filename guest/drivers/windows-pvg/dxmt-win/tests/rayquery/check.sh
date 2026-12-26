#!/bin/sh
# SPDX-License-Identifier: MIT
# Usage: sh check.sh ROOT OUT after airconv-build.sh ROOT airconv_mac
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tools=$1/.tools
out=$2
mkdir -p "$out"
python3 "$here/fixture.py" "$out" "$tools/llvm15-mac/bin/llvm-as"
for kind in root table; do
    "$tools/airconv-mac/bin/airconvtest" "$out/query.dxil" "$out/$kind.metallib" cs_main "$out/$kind.rts"
    "$tools/airconv-mac/bin/airconvtest" "$out/pixel.dxil" "$out/ps-$kind.metallib" ps_main "$out/$kind.rts"
done
for kind in pipeline descriptors ranges; do
    "$tools/airconv-mac/bin/airconvtest" "$out/$kind.rt" "$out/$kind.metallib" cs_main "$out/root.rts"
done
if "$tools/airconv-mac/bin/airconvtest" "$out/invalid.rt" "$out/invalid.metallib" cs_main "$out/root.rts" 2>"$out/invalid.log"; then
    echo "truncated library was accepted" >&2
    exit 1
fi
grep -q 'truncated library' "$out/invalid.log"
# The default only checks conversion. Opt in to the bounded GPU test on an RT-capable Mac.
if [ "${RUN_GPU:-0}" = 1 ]; then
    /usr/bin/clang -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework Metal "$here/run.m" -o "$out/run"
    "$out/run" "$out/root.metallib" "$out/table.metallib" "$out/ps-root.metallib" "$out/ps-table.metallib" "$out/pipeline.metallib" \
        "$out/descriptors.metallib" "$out/ranges.metallib"
fi
