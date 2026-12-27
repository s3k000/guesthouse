#!/bin/sh
# SPDX-License-Identifier: MIT
# Compiles the HLSL shaders of d3d12wicked with official DXC and packs them
# into C header chunks under wicked/.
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
	# uav_formats: SM 6.0 default AND SM 6.6 -enable-16bit-types
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_uav_store_f4    -Fo "$cso_dir/wk_uav_store_f4_60.cso"    "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_uav_store_h4    -Fo "$cso_dir/wk_uav_store_h4_60.cso"    "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_6 -enable-16bit-types -E cs_uav_store_h4 -Fo "$cso_dir/wk_uav_store_h4_66_16.cso" "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_uav_rmw_partial -Fo "$cso_dir/wk_uav_rmw_60.cso"         "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_6 -enable-16bit-types -E cs_uav_rmw_partial -Fo "$cso_dir/wk_uav_rmw_66_16.cso" "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_uav_pack_r32    -Fo "$cso_dir/wk_uav_pack_r32.cso"      "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_srv_readback    -Fo "$cso_dir/wk_srv_readback_60.cso"   "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_6 -enable-16bit-types -E cs_srv_readback -Fo "$cso_dir/wk_srv_readback_66_16.cso" "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_tonemap_aces    -Fo "$cso_dir/wk_tonemap_60.cso"        "$here/uav_formats.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_6 -enable-16bit-types -E cs_tonemap_aces -Fo "$cso_dir/wk_tonemap_66_16.cso" "$here/uav_formats.hlsl" > /dev/null

	# mip_sky
	"$dxc" -T cs_6_0 -E cs_mip_write           -Fo "$cso_dir/wk_mip_write.cso"    "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_array_write         -Fo "$cso_dir/wk_array_write.cso"  "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_vol3d_write         -Fo "$cso_dir/wk_vol3d_write.cso"  "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_mip_array_composite -Fo "$cso_dir/wk_mip_comp.cso"     "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_sky_trans           -Fo "$cso_dir/wk_sky_trans.cso"    "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_sky_view            -Fo "$cso_dir/wk_sky_view.cso"     "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T vs_6_0 -E vs_sky_fs              -Fo "$cso_dir/wk_vs_sky_fs.cso"    "$here/mip_sky.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_sky_dyn             -Fo "$cso_dir/wk_ps_sky_dyn.cso"   "$here/mip_sky.hlsl" > /dev/null

	# bindless_pull + indirect + append/counter + root_pack
	"$dxc" -T vs_6_0 -E vs_pull            -Fo "$cso_dir/wk_vs_pull.cso"          "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_pull            -Fo "$cso_dir/wk_ps_pull.cso"          "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_root_pack       -Fo "$cso_dir/wk_cs_root_pack.cso"     "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_gen_indirect    -Fo "$cso_dir/wk_cs_gen_indirect.cso"  "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_ind_worker      -Fo "$cso_dir/wk_cs_ind_worker.cso"    "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_append_items    -Fo "$cso_dir/wk_cs_append.cso"        "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_consume_items   -Fo "$cso_dir/wk_cs_consume.cso"       "$here/bindless_pull.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_meshlet_counter -Fo "$cso_dir/wk_cs_meshlet_cnt.cso"   "$here/bindless_pull.hlsl" > /dev/null

	# depth/MRT/resolve + wave ops
	"$dxc" -T vs_6_0 -E vs_quad_z          -Fo "$cso_dir/wk_vs_quad_z.cso"        "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T vs_6_0 -E vs_tri_z           -Fo "$cso_dir/wk_vs_tri_z.cso"         "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_id_only         -Fo "$cso_dir/wk_ps_id_only.cso"       "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_color_only      -Fo "$cso_dir/wk_ps_color_only.cso"    "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T ps_6_0 -E ps_mrt4            -Fo "$cso_dir/wk_ps_mrt4.cso"          "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_composite_pass  -Fo "$cso_dir/wk_cs_comp_pass.cso"     "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_fill_alias      -Fo "$cso_dir/wk_cs_fill_alias.cso"    "$here/pass_wave.hlsl" > /dev/null
	"$dxc" -T cs_6_0 -E cs_wave_ops        -Fo "$cso_dir/wk_cs_wave_ops.cso"      "$here/pass_wave.hlsl" > /dev/null

	# surgical scene repros (red sky/clouds cmp_mix + 256 MiB Copy queue pull)
	"$dxc" -Wno-conversion -T vs_6_0 -E vs_fs_tri              -Fo "$cso_dir/wk_vs_fs_tri.cso"        "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T vs_6_6 -E vs_fs_tri              -Fo "$cso_dir/wk_vs_fs_tri_66.cso"     "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_bindless_h4_ctrl    -Fo "$cso_dir/wk_ps_h4_ctrl.cso"       "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_bindless_h4_cmp_mix -Fo "$cso_dir/wk_ps_h4_cmp_mix_60.cso" "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_6 -E ps_bindless_h4_cmp_mix -Fo "$cso_dir/wk_ps_h4_cmp_mix_66.cso" "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_bindless_h4_cmp_mix -Fo "$cso_dir/wk_cs_h4_cmp_mix_60.cso" "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T vs_6_0 -E vs_pull_256m           -Fo "$cso_dir/wk_vs_pull_256m.cso"     "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_pull_256m           -Fo "$cso_dir/wk_ps_pull_256m.cso"     "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_pull_256m_id        -Fo "$cso_dir/wk_ps_pull_256m_id.cso"  "$here/repro_scene.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_probe_256m          -Fo "$cso_dir/wk_cs_probe_256m.cso"    "$here/repro_scene.hlsl" > /dev/null

	# round 2: 256 MiB placed alias matrix, exact vertex pulling, bindless BC/cube/placed tex
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_root_read     -Fo "$cso_dir/wk_cs_alias_root_read.cso"  "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_root_write    -Fo "$cso_dir/wk_cs_alias_root_write.cso" "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_desc_srv      -Fo "$cso_dir/wk_cs_alias_desc_srv.cso"   "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_desc_uav      -Fo "$cso_dir/wk_cs_alias_desc_uav.cso"   "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_ind_dispatch  -Fo "$cso_dir/wk_cs_alias_ind_disp.cso"   "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_bindless_srv  -Fo "$cso_dir/wk_cs_alias_bl_srv.cso"     "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_bindless_uav  -Fo "$cso_dir/wk_cs_alias_bl_uav.cso"     "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T vs_6_0 -E vs_alias_vb            -Fo "$cso_dir/wk_vs_alias_vb.cso"         "$here/alias_256m.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_alias_vb            -Fo "$cso_dir/wk_ps_alias_vb.cso"         "$here/alias_256m.hlsl" > /dev/null

	"$dxc" -Wno-conversion -T vs_6_0 -E vs_wk_exact_fwd        -Fo "$cso_dir/wk_vs_wk_exact_fwd.cso"     "$here/vertex_pull_exact.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_wk_exact_fwd        -Fo "$cso_dir/wk_ps_wk_exact_fwd.cso"     "$here/vertex_pull_exact.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T vs_6_0 -E vs_wk_exact_prepass    -Fo "$cso_dir/wk_vs_wk_exact_pre.cso"     "$here/vertex_pull_exact.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_wk_exact_prepass    -Fo "$cso_dir/wk_ps_wk_exact_pre.cso"     "$here/vertex_pull_exact.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_wk_exact_vis        -Fo "$cso_dir/wk_cs_wk_exact_vis.cso"     "$here/vertex_pull_exact.hlsl" > /dev/null

	"$dxc" -Wno-conversion -T vs_6_0 -E vs_bc_fs               -Fo "$cso_dir/wk_vs_bc_fs.cso"            "$here/bindless_bc_cube.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_bc_grid             -Fo "$cso_dir/wk_ps_bc_grid.cso"          "$here/bindless_bc_cube.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_bc_probe            -Fo "$cso_dir/wk_cs_bc_probe.cso"         "$here/bindless_bc_cube.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_alias_tex_fill      -Fo "$cso_dir/wk_cs_alias_tex_fill.cso"   "$here/bindless_bc_cube.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_alias_tex_sample    -Fo "$cso_dir/wk_ps_alias_tex_sample.cso" "$here/bindless_bc_cube.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_cube_face_fill      -Fo "$cso_dir/wk_ps_cube_face_fill.cso"   "$here/bindless_bc_cube.hlsl" > /dev/null

	"$dxc" -Wno-conversion -T cs_6_0 -E cs_rgb32_ord           -Fo "$cso_dir/wk_cs_rgb32_ord.cso"        "$here/rgb32_tbuffer.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_0 -E cs_rgb32_bl            -Fo "$cso_dir/wk_cs_rgb32_bl.cso"         "$here/rgb32_tbuffer.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T cs_6_6 -E cs_rgb32_sm66          -Fo "$cso_dir/wk_cs_rgb32_sm66.cso"       "$here/rgb32_tbuffer.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T vs_6_0 -E vs_rgb32_pull          -Fo "$cso_dir/wk_vs_rgb32_pull.cso"       "$here/rgb32_tbuffer.hlsl" > /dev/null
	"$dxc" -Wno-conversion -T ps_6_0 -E ps_rgb32_pull          -Fo "$cso_dir/wk_ps_rgb32_pull.cso"       "$here/rgb32_tbuffer.hlsl" > /dev/null
fi

python3 "$here/pack_headers.py" "$cso_dir" "$here"
echo "wicked/make.sh: generated wicked_shaders.h from $cso_dir"
