#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare d3d12rt PPM images against WARP reference pictures.

Allowed differences (documented and reported separately from exact diffs):
  1. Rounding tolerance (--tol-lsb, default 2): up to +/-2 per 8-bit channel
     from fp32/fp16/snorm barycentric or rsqrt/normalize rounding differences.
  2. Edge tie-breaking (--allow-edge, enabled by default): a pixel on a
     geometric boundary (where the 3x3 reference neighborhood is non-uniform
     and contains a color within tol_lsb of the test pixel) may differ due to
     sub-pixel edge tie-breaking rules, capped at --max-edge-pct (default 2.0%).

Any interior pixel exceeding --tol-lsb is an unconditional FAIL.

Usage:
  compare.py REF.ppm TEST.ppm [--tol-lsb 2] [--max-edge-pct 2.0]
  compare.py --dir REF_DIR TEST_DIR [--tol-lsb 2] [--max-edge-pct 2.0]
"""

import argparse
import math
import os
import sys


def load_ppm(path: str) -> tuple[int, int, bytes]:
    with open(path, "rb") as f:
        data = f.read()
    pos = 0
    tokens = []
    while len(tokens) < 4:
        while pos < len(data) and data[pos] in b" \t\r\n":
            pos += 1
        if pos < len(data) and data[pos] == ord("#"):
            while pos < len(data) and data[pos] != ord("\n"):
                pos += 1
            continue
        start = pos
        while pos < len(data) and data[pos] not in b" \t\r\n":
            pos += 1
        tokens.append(data[start:pos].decode("ascii"))
    if tokens[0] != "P6":
        raise ValueError(f"{path}: expected P6 PPM, got {tokens[0]}")
    w, h, maxv = int(tokens[1]), int(tokens[2]), int(tokens[3])
    if maxv != 255:
        raise ValueError(f"{path}: expected maxval 255, got {maxv}")
    # Exactly one whitespace byte separates header from binary pixel data.
    pos += 1
    pixels = data[pos : pos + w * h * 3]
    if len(pixels) != w * h * 3:
        raise ValueError(f"{path}: truncated pixel data ({len(pixels)} != {w * h * 3})")
    return w, h, pixels


def px_rgb(buf: bytes, w: int, x: int, y: int) -> tuple[int, int, int]:
    o = (y * w + x) * 3
    return buf[o], buf[o + 1], buf[o + 2]


def max_chan_diff(a: tuple[int, int, int], b: tuple[int, int, int]) -> int:
    return max(abs(a[0] - b[0]), abs(a[1] - b[1]), abs(a[2] - b[2]))


def is_ref_edge_match(
    ref: bytes, w: int, h: int, x: int, y: int, test_c: tuple[int, int, int], tol: int
) -> bool:
    center = px_rgb(ref, w, x, y)
    non_uniform = False
    has_match = False
    for dy in (-1, 0, 1):
        ny = y + dy
        if ny < 0 or ny >= h:
            continue
        for dx in (-1, 0, 1):
            nx = x + dx
            if nx < 0 or nx >= w or (dx == 0 and dy == 0):
                continue
            nc = px_rgb(ref, w, nx, ny)
            if max_chan_diff(nc, center) > tol:
                non_uniform = True
            if max_chan_diff(nc, test_c) <= tol:
                has_match = True
    return non_uniform and has_match


def compare_pair(
    ref_path: str, test_path: str, tol_lsb: int, max_edge_pct: float, allow_edge: bool
) -> dict:
    rw, rh, rbuf = load_ppm(ref_path)
    tw, th, tbuf = load_ppm(test_path)
    if (rw, rh) != (tw, th):
        return {
            "ok": False,
            "reason": f"size mismatch {tw}x{th} vs ref {rw}x{rh}",
            "total": rw * rh,
        }
    total = rw * rh
    exact_diff = 0
    over_tol = 0
    edge_diff = 0
    interior_diff = 0
    max_diff = 0
    max_interior_diff = 0
    sq_err = 0.0
    worst = []

    for y in range(rh):
        for x in range(rw):
            rc = px_rgb(rbuf, rw, x, y)
            tc = px_rgb(tbuf, rw, x, y)
            d = max_chan_diff(rc, tc)
            if d > 0:
                exact_diff += 1
                if d > max_diff:
                    max_diff = d
                sq_err += (
                    (rc[0] - tc[0]) ** 2 + (rc[1] - tc[1]) ** 2 + (rc[2] - tc[2]) ** 2
                )
            if d > tol_lsb:
                over_tol += 1
                if allow_edge and is_ref_edge_match(rbuf, rw, rh, x, y, tc, tol_lsb):
                    edge_diff += 1
                else:
                    interior_diff += 1
                    if d > max_interior_diff:
                        max_interior_diff = d
                    if len(worst) < 8:
                        worst.append((x, y, rc, tc, d))

    rmse = math.sqrt(sq_err / (total * 3))
    edge_pct = 100.0 * edge_diff / total
    ok = (interior_diff == 0) and (edge_pct <= max_edge_pct)
    reason = "ok"
    if interior_diff > 0:
        reason = f"{interior_diff} interior pixels exceed +/-{tol_lsb} LSB (max_interior={max_interior_diff})"
    elif edge_pct > max_edge_pct:
        reason = f"edge diff {edge_pct:.2f}% exceeds {max_edge_pct:.2f}%"
    return {
        "ok": ok,
        "reason": reason,
        "width": rw,
        "height": rh,
        "total": total,
        "exact_diff": exact_diff,
        "over_tol": over_tol,
        "edge_diff": edge_diff,
        "edge_pct": edge_pct,
        "interior_diff": interior_diff,
        "max_diff": max_diff,
        "max_interior_diff": max_interior_diff,
        "rmse": rmse,
        "worst": worst,
    }


def print_result(name: str, res: dict) -> None:
    status = "PASS" if res["ok"] else "FAIL"
    if "width" not in res:
        print(f"{name}: {status} ({res['reason']})")
        return
    print(
        f"{name}: {status} ({res['width']}x{res['height']}) "
        f"diff_px={res['exact_diff']}/{res['total']} "
        f"over_tol={res['over_tol']} (edge={res['edge_diff']} [{res['edge_pct']:.2f}%], "
        f"interior={res['interior_diff']}) max_diff={res['max_diff']} "
        f"max_interior={res['max_interior_diff']} rmse={res['rmse']:.3f}"
    )
    if not res["ok"]:
        print(f"  reason: {res['reason']}")
        for x, y, rc, tc, d in res["worst"]:
            print(f"  px({x},{y}): ref={rc} test={tc} diff={d}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare d3d12rt PPM outputs against WARP reference.")
    ap.add_argument("ref", help="Reference PPM file or directory (with --dir)")
    ap.add_argument("test", help="Test PPM file or directory (with --dir)")
    ap.add_argument("--dir", action="store_true", help="Compare matching .ppm files across two directories")
    ap.add_argument("--tol-lsb", type=int, default=2, help="Allowed per-channel rounding difference (default: 2)")
    ap.add_argument("--max-edge-pct", type=float, default=2.0, help="Max allowed edge pixel %% (default: 2.0)")
    ap.add_argument("--no-edge", action="store_true", help="Disallow geometric boundary edge tolerance")
    args = ap.parse_args()

    allow_edge = not args.no_edge
    if not args.dir:
        res = compare_pair(args.ref, args.test, args.tol_lsb, args.max_edge_pct, allow_edge)
        print_result(os.path.basename(args.test), res)
        return 0 if res["ok"] else 1

    ref_files = sorted(f for f in os.listdir(args.ref) if f.endswith(".ppm"))
    if not ref_files:
        sys.stderr.write(f"No .ppm files found in {args.ref}\n")
        return 2
    failed = 0
    for fn in ref_files:
        rp = os.path.join(args.ref, fn)
        tp = os.path.join(args.test, fn)
        if not os.path.exists(tp):
            print(f"{fn}: FAIL (missing in {args.test})")
            failed += 1
            continue
        res = compare_pair(rp, tp, args.tol_lsb, args.max_edge_pct, allow_edge)
        print_result(fn, res)
        if not res["ok"]:
            failed += 1
    print(f"summary: {len(ref_files) - failed}/{len(ref_files)} passed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
