#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack compiled DXIL .cso blobs into C header chunks under 900 lines each."""

import os
import sys

SHADERS = [
    "rt_cs_rq_root",
    "rt_cs_rq_table",
    "rt_vs_rq_fs",
    "rt_ps_rq_root",
    "rt_lib_basic",
    "rt_lib_features",
    "rt_lib_recursion",
    "rt_lib_bench",
    "rt_ps_tonemap",
    "rt_lib_tex",
    "rt_lib_stress",
    "rt_lib_engine",
    "rt_lib_bigheap",
    "rt_vs_gbuf",
    "rt_ps_gbuf",
    "rt_lib_hybrid",
    "rt_cs_denoise",
    "rt_lib_loops",
    "rt_lib_sm66",
    "rt_lib_sm65",
    "rt_lib_review",
    "rt_cs_ind_gen1",
    "rt_cs_ind_gen2",
    "rt_lib_null_as",
    "rt_cs_rq_null",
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
        hdr = f"rt_shader_{name}.h"
        with open(os.path.join(out_dir, hdr), "w", encoding="utf-8") as f:
            f.write("/* SPDX-License-Identifier: MIT */\n")
            f.write(f"/* Made by rt/make.sh with DXC ({len(data)} bytes); do not edit. */\n")
            f.write(f"static const unsigned char {name}[] = {{\n")
            f.write("\n".join(rows) + "\n};\n")
        return [hdr]

    # Split large DXIL libraries across multiple included row fragments so every
    # header file stays well below the 1000-line repository limit.
    part_files = []
    for idx in range(0, len(rows), MAX_LINES_PER_CHUNK):
        part_num = idx // MAX_LINES_PER_CHUNK
        part_name = f"rt_shader_{name}_p{part_num}.inc"
        with open(os.path.join(out_dir, part_name), "w", encoding="utf-8") as f:
            f.write("/* SPDX-License-Identifier: MIT */\n")
            f.write("\n".join(rows[idx : idx + MAX_LINES_PER_CHUNK]) + "\n")
        part_files.append(part_name)

    hdr = f"rt_shader_{name}.h"
    with open(os.path.join(out_dir, hdr), "w", encoding="utf-8") as f:
        f.write("/* SPDX-License-Identifier: MIT */\n")
        f.write(f"/* Made by rt/make.sh with DXC ({len(data)} bytes); do not edit. */\n")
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
    umbrella = os.path.join(out_dir, "rt_shaders.h")
    with open(umbrella, "w", encoding="utf-8") as f:
        f.write("/* SPDX-License-Identifier: MIT */\n")
        f.write("/* Made by rt/make.sh with DXC; do not edit. */\n")
        f.write("#ifndef RT_SHADERS_H\n#define RT_SHADERS_H\n")
        for h in headers:
            f.write(f'#include "{h}"\n')
        f.write("#endif\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
