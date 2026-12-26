# SPDX-License-Identifier: MIT
"""Pack helper libraries for winemetal, keeping one copy per Metal source."""
import re
import sys
from pathlib import Path


def source(path):
    text = path.read_text()
    # The host compiler cannot see the build tree. Inline DXMT's shared constants.
    return re.sub(r'^#include "(dxmt_command_constants.hpp)"',
                  lambda m: (path.parent / m[1]).read_text().replace('#pragma once', ''),
                  text, flags=re.MULTILINE)


def pack(output, inputs):
    lines = ["/* winemetal helper libraries */"]
    functions = {}
    blobs = []
    skip = {"tile_barrier", "gs_draw_arguments_marshal", "ts_draw_arguments_marshal"}
    for path in inputs:
        msl = path.suffix == ".metal"
        if msl:
            text = source(path)
            names = re.findall(r"^\[\[(?:kernel|vertex|fragment)\]\]\s+\w+\s+(\w+)\s*\(",
                               text, flags=re.MULTILINE)
            if not names:
                raise ValueError(f"No functions in {path}")
            data = text.encode()
        else:
            names = [path.stem]
            data = path.read_bytes()
        lib = len(blobs)
        blobs.append(msl)
        for name in names:
            if name not in skip:
                functions.setdefault(name, lib)
        lines.append(f"static const unsigned char helper_{lib}[] = {{")
        for i in range(0, len(data), 32):
            lines.append(",".join(map(str, data[i:i+32])) + ",")
        lines.append("};")
    lines += [f"#define HELPER_COUNT {len(functions)}", f"#define HELPER_LIBS {len(blobs)}"]
    for typ, name, items in [
        ("char *const", "names", (f'"{n}"' for n in functions)),
        ("unsigned", "library", map(str, functions.values())),
        ("unsigned char *const", "bytes", (f"helper_{i}" for i in range(len(blobs)))),
        ("unsigned long", "sizes", (f"sizeof(helper_{i})" for i in range(len(blobs)))),
        ("unsigned char", "msl", ("1" if msl else "0" for msl in blobs)),
    ]:
        lines.append(f"static const {typ} helper_{name}[] = {{" + ",".join(items) + "};")
    output.write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    pack(Path(sys.argv[1]), list(map(Path, sys.argv[2:])))
