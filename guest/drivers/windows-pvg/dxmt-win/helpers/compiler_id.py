# SPDX-License-Identifier: MIT
"""Identify the linked airconv archives independent of their installation path."""
import hashlib
from pathlib import Path
import sys


def compiler_id(archives):
    digest = hashlib.sha256()
    for path in archives:
        with path.open('rb') as archive:
            digest.update(hashlib.sha256(archive.read()).digest())
    return digest.hexdigest()


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit('expected one or more airconv libraries')
    print(f'#define WM_AIR_COMPILER_ID "{compiler_id(map(Path, sys.argv[1:]))}"')
