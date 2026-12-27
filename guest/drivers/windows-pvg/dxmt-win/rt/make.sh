#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Compiles the DXR HLSL shaders of d3d12rt with official DXC and writes them
# as C byte arrays in headers under rt/ (split to stay under 1000 lines per
# file), plus optionally keeps the raw .cso blobs in CSO_OUT.
#
# Usage:
#   DXC=/path/to/dxc sh rt/make.sh
#   CSO_DIR=/path/to/precompiled_cso sh rt/make.sh --from-cso
set -eu

here=$(cd "$(dirname "$0")" && pwd)

if [ "${1:-}" = "--from-cso" ]; then
	cso_dir=${CSO_DIR:?set CSO_DIR to the folder of .cso files}
else
	dxc=${DXC:-dxc}
	cso_dir=${CSO_OUT:-$(mktemp -d)}
	if [ -z "${CSO_OUT:-}" ]; then
		trap 'rm -rf "$cso_dir"' EXIT
	else
		mkdir -p "$cso_dir"
	fi
	"$dxc" -T cs_6_5 -E cs_rq_root  -Fo "$cso_dir/rt_cs_rq_root.cso"  "$here/rayquery.hlsl" > /dev/null
	"$dxc" -T cs_6_5 -E cs_rq_table -DRQ_TABLE -Fo "$cso_dir/rt_cs_rq_table.cso" "$here/rayquery.hlsl" > /dev/null
	"$dxc" -T vs_6_5 -E vs_rq_fs    -Fo "$cso_dir/rt_vs_rq_fs.cso"    "$here/rayquery.hlsl" > /dev/null
	"$dxc" -T ps_6_5 -E ps_rq_root  -Fo "$cso_dir/rt_ps_rq_root.cso"  "$here/rayquery.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_basic.cso"     "$here/rt_basic.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_features.cso"  "$here/rt_features.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_recursion.cso" "$here/rt_recursion.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_bench.cso"     "$here/rt_bench.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_main -Fo "$cso_dir/rt_ps_tonemap.cso" "$here/rt_tonemap.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_tex.cso"       "$here/rt_tex.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_stress.cso"    "$here/rt_stress.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_engine.cso"    "$here/rt_engine.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_bigheap.cso"   "$here/rt_bigheap.hlsl" > /dev/null
	"$dxc" -T vs_6_5 -E vs_gbuf    -Fo "$cso_dir/rt_vs_gbuf.cso"    "$here/rt_hybrid_gbuf.hlsl" > /dev/null
	"$dxc" -T ps_6_5 -E ps_gbuf    -Fo "$cso_dir/rt_ps_gbuf.cso"    "$here/rt_hybrid_gbuf.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_hybrid.cso"    "$here/rt_hybrid_rt.hlsl" > /dev/null
	"$dxc" -T cs_6_5 -E cs_denoise -Fo "$cso_dir/rt_cs_denoise.cso" "$here/rt_hybrid_denoise.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_loops.cso"   "$here/rt_loops.hlsl" > /dev/null
	"$dxc" -T lib_6_6 -Fo "$cso_dir/rt_lib_sm66.cso"    "$here/rt_sm66.hlsl" > /dev/null
	"$dxc" -T lib_6_5 -Fo "$cso_dir/rt_lib_sm65.cso"    "$here/rt_sm65.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_review.cso"  "$here/rt_review_misc.hlsl" > /dev/null
	"$dxc" -T cs_6_5 -E cs_ind_gen1 -Fo "$cso_dir/rt_cs_ind_gen1.cso" "$here/rt_ind_gen.hlsl" > /dev/null
	"$dxc" -T cs_6_5 -E cs_ind_gen2 -Fo "$cso_dir/rt_cs_ind_gen2.cso" "$here/rt_ind_gen.hlsl" > /dev/null
	"$dxc" -T lib_6_3 -Fo "$cso_dir/rt_lib_null_as.cso" "$here/rt_null_as.hlsl" > /dev/null
	"$dxc" -T cs_6_5 -E cs_rq_null -DNULL_AS_CS -Fo "$cso_dir/rt_cs_rq_null.cso" "$here/rt_null_as.hlsl" > /dev/null
fi

python3 "$here/pack_headers.py" "$cso_dir" "$here"
echo "rt/make.sh: generated rt_shaders*.h from $cso_dir"
