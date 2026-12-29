#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""AOSP avbtool external signing helper for the four pre-signed project manifests."""
from pathlib import Path
import re
import sys

if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] != "SHA256_RSA4096":
        raise SystemExit("Unexpected AVB algorithm")
    public = Path(sys.argv[2])
    if (not re.fullmatch(r"avb-(?:boot|recovery|vbmeta|vbmeta_system)\.pub", public.name)
            or not public.is_file() or public.is_symlink()):
        raise SystemExit("Unknown AVB certificate")
    request = sys.stdin.buffer.read(513)
    signature = public.with_suffix(".sig")
    expected = public.with_suffix(".sha256").read_text().strip()
    if (len(request) != 512 or not expected or signature.is_symlink()
            or signature.stat().st_size != 512 or request[-32:].hex() != expected):
        raise SystemExit("The assembled descriptors do not match the project release for " + public.stem)
    # Verification is mandatory on both sides of assembly. This process has no secret key.
    sys.stdout.buffer.write(signature.read_bytes())
