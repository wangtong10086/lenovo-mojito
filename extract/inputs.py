# SPDX-License-Identifier: Apache-2.0
"""Convert extracted factory files to a versioned, hash-locked local build input."""
import hashlib
import os
import shutil
from pathlib import Path
from fixups import BlobFixup
from rules import FIXUPS

HERE = Path(__file__).resolve().parent
VENDOR = "vendor/lenovo/mojito/proprietary/"
KERNEL = "device/lenovo/mojito-kernel/"


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def blob_list():
    for line in (HERE / "proprietary-files.txt").read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        pair, *options = line.split(";")
        paths = pair.split(":")
        yield paths[0], VENDOR + paths[-1], options


def transform(src, dst, name, options):
    """Copy only admitted files from the factory staging area, then perform the ABI fixups."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    if not src.is_file() or src.is_symlink() or dst.exists() or dst.is_symlink():
        raise ValueError(f"Unexpected source or destination for {name}")
    shutil.copyfile(src, dst)
    dst.chmod(0o644)
    if name.startswith(VENDOR):
        if "FIX_SONAME" in options:
            BlobFixup().elf("--set-soname", dst.name).run(dst)
        handler = FIXUPS.get(name[len(VENDOR):])
        if handler:
            handler.run(dst)
    if name in (KERNEL + "system_dlkm/modules.dep", KERNEL + "vendor_dlkm/modules.dep"):
        dst.write_bytes(b"".join(line for line in dst.read_bytes().splitlines(True)
                                  if not line.startswith(b"/system/lib/modules/tls.ko:")))
    if name == KERNEL + "vendor_dlkm/modules.load":
        with dst.open("ab") as stream:
            stream.write(b"mojito_video_busy.ko\n")


def populate(dump, root, manifest):
    for item in manifest:
        name = item["destination"]
        path = dump / item["source"]
        dst = root / name
        if not path.resolve().is_relative_to(dump) or not dst.resolve().is_relative_to(root):
            raise ValueError("Invalid input path")
        if sha(path) != item["sha256"]:
            raise ValueError("Factory input hash mismatch for " + name)
        transform(path, dst, name, item.get("options", ()))
        if sha(dst) != item["output_sha256"]:
            raise ValueError("Transformed input mismatch for " + name +
                             ". Check the documented patchelf version.")
