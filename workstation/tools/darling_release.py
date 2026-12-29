#!/usr/bin/python3
# SPDX-License-Identifier: Apache-2.0
"""Stable metadata for the same runtime inside the ROM and on an existing disk."""
import argparse
import json
from pathlib import Path
import re

FEX = "libexec/darling/lib/libdarling-fexcore.so"


def offline(root, version):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}", version):
        raise ValueError("invalid release version")
    library = root / FEX
    if not library.is_file() or library.resolve() != library or library.stat().st_size == 0:
        raise ValueError("missing regular FEXCore library")
    emulators = ["fexcore"]
    for arch in ("ppc", "m68k"):
        path = library.with_name(f"libdarling-{arch}.so")
        if path.is_symlink():
            raise ValueError("emulator library must be a regular file")
        if path.exists():
            if not path.is_file() or path.stat().st_size == 0:
                raise ValueError("empty or invalid emulator library")
            emulators.append(arch)
    info = dict(version=version, install_prefix="/opt/darling", launch_mode="nonroot",
                overlay_backend="vchroot-nonroot", fexcore_path=FEX, emulators=emulators)
    return json.dumps(info, separators=(",", ":")) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("version")
    args = parser.parse_args()
    print(offline(args.root.resolve(strict=True), args.version), end="")
