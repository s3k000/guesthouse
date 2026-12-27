#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack compiled DXIL .cso blobs for d3d12wicked into C header chunks (<900 lines each)."""

import os
import sys

SHADERS = [
    "wk_uav_store_f4_60",
    "wk_uav_store_h4_60",
    "wk_uav_store_h4_66_16",
    "wk_uav_rmw_60",
    "wk_uav_rmw_66_16",
    "wk_uav_pack_r32",
    "wk_srv_readback_60",
    "wk_srv_readback_66_16",
    "wk_tonemap_60",
    "wk_tonemap_66_16",
    "wk_mip_write",
    "wk_array_write",
    "wk_vol3d_write",
    "wk_mip_comp",
    "wk_sky_trans",
    "wk_sky_view",
    "wk_vs_sky_fs",
    "wk_ps_sky_dyn",
    "wk_vs_pull",
    "wk_ps_pull",
    "wk_cs_root_pack",
    "wk_cs_gen_indirect",
    "wk_cs_ind_worker",
    "wk_cs_append",
    "wk_cs_consume",
    "wk_cs_meshlet_cnt",
    "wk_vs_quad_z",
    "wk_vs_tri_z",
    "wk_ps_id_only",
    "wk_ps_color_only",
    "wk_ps_mrt4",
    "wk_cs_comp_pass",
    "wk_cs_fill_alias",
    "wk_cs_wave_ops",
    "wk_vs_fs_tri",
    "wk_vs_fs_tri_66",
    "wk_ps_h4_ctrl",
    "wk_ps_h4_cmp_mix_60",
    "wk_ps_h4_cmp_mix_66",
    "wk_cs_h4_cmp_mix_60",
    "wk_vs_pull_256m",
    "wk_ps_pull_256m",
    "wk_ps_pull_256m_id",
    "wk_cs_probe_256m",
    "wk_cs_alias_root_read",
    "wk_cs_alias_root_write",
    "wk_cs_alias_desc_srv",
    "wk_cs_alias_desc_uav",
    "wk_cs_alias_ind_disp",
    "wk_cs_alias_bl_srv",
    "wk_cs_alias_bl_uav",
    "wk_vs_alias_vb",
    "wk_ps_alias_vb",
    "wk_vs_wk_exact_fwd",
    "wk_ps_wk_exact_fwd",
    "wk_vs_wk_exact_pre",
    "wk_ps_wk_exact_pre",
    "wk_cs_wk_exact_vis",
    "wk_vs_bc_fs",
    "wk_ps_bc_grid",
    "wk_cs_bc_probe",
    "wk_cs_alias_tex_fill",
    "wk_ps_alias_tex_sample",
    "wk_ps_cube_face_fill",
    "wk_cs_rgb32_ord",
    "wk_cs_rgb32_bl",
    "wk_cs_rgb32_sm66",
    "wk_vs_rgb32_pull",
    "wk_ps_rgb32_pull",
]

BYTES_PER_LINE = 16
MAX_LINES_PER_CHUNK = 700


def write_shader(cso_dir: str, out_dir: str, name: str) -> list[str]:
    path = os.path.join(cso_dir, name + ".cso")
    data = open(path, "rb").read()
    assert data[:4] == b"DXBC", f"{path}: missing DXBC container header"

    rows = []
    for off in range(0, len(data), BYTES_PER_LINE):
        chunk = data[off : off + BYTES_PER_LINE]
        rows.append("  " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")

    if len(rows) <= MAX_LINES_PER_CHUNK:
        hdr = f"wk_shader_{name}.h"
        with open(os.path.join(out_dir, hdr), "w", encoding="utf-8") as f:
            f.write("/* SPDX-License-Identifier: MIT */\n")
            f.write(f"/* Made by wicked/make.sh with DXC ({len(data)} bytes); do not edit. */\n")
            f.write(f"static const unsigned char {name}[] = {{\n")
            f.write("\n".join(rows) + "\n};\n")
        return [hdr]

    part_files = []
    for idx in range(0, len(rows), MAX_LINES_PER_CHUNK):
        part_num = idx // MAX_LINES_PER_CHUNK
        part_name = f"wk_shader_{name}_p{part_num}.inc"
        with open(os.path.join(out_dir, part_name), "w", encoding="utf-8") as f:
            f.write("/* SPDX-License-Identifier: MIT */\n")
            f.write("\n".join(rows[idx : idx + MAX_LINES_PER_CHUNK]) + "\n")
        part_files.append(part_name)

    hdr = f"wk_shader_{name}.h"
    with open(os.path.join(out_dir, hdr), "w", encoding="utf-8") as f:
        f.write("/* SPDX-License-Identifier: MIT */\n")
        f.write(f"/* Made by wicked/make.sh with DXC ({len(data)} bytes); do not edit. */\n")
        f.write(f"static const unsigned char {name}[] = {{\n")
        for p in part_files:
            f.write(f'#include "{p}"\n')
        f.write("};\n")
    return [hdr]


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("usage: pack_headers.py CSO_DIR OUT_DIR\n")
        return 2
    cso_dir, out_dir = sys.argv[1], sys.argv[2]
    headers = []
    for name in SHADERS:
        headers.extend(write_shader(cso_dir, out_dir, name))
    umbrella = os.path.join(out_dir, "wicked_shaders.h")
    with open(umbrella, "w", encoding="utf-8") as f:
        f.write("/* SPDX-License-Identifier: MIT */\n")
        f.write("/* Made by wicked/make.sh with DXC; do not edit. */\n")
        f.write("#ifndef WICKED_SHADERS_H\n#define WICKED_SHADERS_H\n")
        for h in headers:
            f.write(f'#include "{h}"\n')
        f.write("#endif\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
