#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract the selected CN factory components on an unprivileged Linux host."""
import argparse
import getpass
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from inputs import HERE, populate, sha

SIZE = 13_654_993_187
DIGEST = "0e7c1d17cbbeb2c1305ea2113d03fb2917cbcd9151a324d13d46ad8d32a2aa8b"
PREFIX = "TB522_ZUXOS_2.5.10.076_Tool/image/"
# These chunks are complete, unsparsed filesystems in this exact Lenovo release.
PARTS = {2: "odm", 4: "system", 5: "system_dlkm", 6: "system_ext", 7: "vendor", 8: "vendor_dlkm"}
FILES = ["boot.img", "vendor_boot.img", "dtbo.img", "pvmfw.img"]
FILES.extend(f"super_{i}.img" for i in PARTS)


def checked_tool(*names):
    for name in names:
        value = shutil.which(name)
        if value:
            return value
    raise RuntimeError("Missing dependency: " + " or ".join(names))


def verify_archive(archive):
    if archive.stat().st_size != SIZE or sha(archive) != DIGEST:
        raise ValueError("Expected the complete TB522FU CN 2.5.10.076 Tool.7z archive")


def ask_password(stdin=False):
    if stdin:
        password = sys.stdin.buffer.readline(4097).rstrip(b"\r\n")
    else:
        if not sys.stdin.isatty():
            raise ValueError("An interactive terminal is required for local extraction")
        password = getpass.getpass("Factory archive password (local use only): ").encode()
    if not password or len(password) > 4096 or b"\0" in password:
        raise ValueError("Empty or invalid input")
    return password + b"\n"


def unpack(archive, temp, password):
    args = [checked_tool("7zz", "7z"), "e", "-bd", "-bb0", "-bsp0", "-y", "-spd",
            str(archive), *(PREFIX + f for f in FILES)]
    # Pass the archive password directly to 7-Zip. Never expose it in argv or the environment.
    result = subprocess.run(args, cwd=temp, input=password, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    if result.returncode or any(not (temp / f).is_file() for f in FILES):
        raise ValueError("7-Zip could not extract the selected files. Check your local password.")


def ramdisk(image, output, entries):
    if image[:8] != b"VNDRBOOT":
        raise ValueError("Bad vendor boot header")
    version, page, _, _, size = struct.unpack_from("<5I", image, 8)
    header_size, dtb_size = struct.unpack_from("<II", image, 2096)
    dtb_offset = page + (size + page - 1) // page * page
    if (version, page, header_size, dtb_size) != (4, 4096, 2128, 6475919):
        raise ValueError("Unexpected vendor boot layout")
    (output / "dtb").write_bytes(image[dtb_offset:dtb_offset + dtb_size])
    data = subprocess.check_output([checked_tool("lz4"), "-dc"], input=image[page:page + size])
    # Never unpack arbitrary CPIO entries, devices, symlinks or paths.
    wanted = {x["source"] for x in entries if x["source"].startswith("ramdisk/")}
    pos = 0
    while pos + 110 <= len(data):
        if data[pos:pos + 6] not in (b"070701", b"070702"):
            raise ValueError("Invalid vendor ramdisk")
        fields = [int(data[x:x+8], 16) for x in range(pos + 6, pos + 110, 8)]
        pos += 110
        length = fields[11]
        path = data[pos:pos + length]
        if not path.endswith(b"\0"):
            raise ValueError("Invalid CPIO name")
        name = path[:-1].decode()
        pos = (pos + length + 3) & ~3
        if name == "TRAILER!!!":
            break
        target = "ramdisk/" + name
        if target in wanted:
            if fields[1] & 0o170000 != 0o100000 or pos + fields[6] > len(data):
                raise ValueError("Invalid ramdisk module")
            dest = output / target
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data[pos:pos + fields[6]])
            wanted.remove(target)
        pos = (pos + fields[6] + 3) & ~3
    if wanted:
        raise ValueError("Vendor ramdisk missing modules")


def unpack_files(temp, dump, entries):
    names = {x["source"] for x in entries}
    if any(not re.fullmatch("[A-Za-z0-9_@+.,:/-]+", n) or
           any(c in ("", ".", "..") for c in n.split("/")) for n in names):
        raise ValueError("Untrusted factory member")
    for i, part in PARTS.items():
        commands = []
        for path in sorted(n for n in names if n.startswith(part + "/")):
            name = path if part == "system" else path.split("/", 1)[1]
            (dump / path).parent.mkdir(exist_ok=True, parents=True)
            commands.append(f"dump /{name} {path}\n")
        image = temp / f"super_{i}.img"
        subprocess.run([checked_tool("debugfs", "/usr/sbin/debugfs"), "-f", "-", image],
                       input="".join(commands), text=True, stdout=subprocess.DEVNULL, cwd=dump,
                       check=True)
        image.unlink()
    boot = (temp / "boot.img").read_bytes()
    if boot[:8] != b"ANDROID!" or struct.unpack_from("<I", boot, 8)[0] != 36936192:
        raise ValueError("Unexpected boot image")
    (dump / "Image").write_bytes(boot[4096:4096 + 36936192])
    (dump / "dtbo.img").write_bytes((temp / "dtbo.img").read_bytes()[:25000022])
    shutil.copyfile(temp / "pvmfw.img", dump / "pvmfw.img")
    ramdisk((temp / "vendor_boot.img").read_bytes(), dump, entries)


def extract(archive, destination, stdin=False):
    archive = archive.expanduser().resolve(strict=True)
    destination = destination.expanduser().absolute()
    if destination.is_symlink() or destination.exists():
        raise ValueError("A new destination directory is required")
    print("Checking CN firmware digest…", flush=True)
    verify_archive(archive)
    entries = json.loads((HERE / "inputs.json").read_text())
    if len(entries) != 2983 or len({x["destination"] for x in entries}) != len(entries):
        raise ValueError("Incomplete factory input manifest")
    destination.parent.mkdir(parents=True, exist_ok=True)
    if shutil.disk_usage(destination.parent).free < 24 << 30:
        raise OSError("Factory extraction requires 24 GiB free")
    with tempfile.TemporaryDirectory(prefix=".factory-", dir=destination.parent) as folder:
        temp = Path(folder)
        dump, made = temp / "dump", temp / "output"
        dump.mkdir()
        made.mkdir()
        unpack(archive, temp, ask_password(stdin))
        unpack_files(temp, dump, entries)
        populate(dump, made, entries)
        if destination.exists():
            raise FileExistsError(destination)
        made.rename(destination)
    print(f"Verified {len(entries)} local inputs", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--password-stdin", action="store_true", help="Read one line from a protected pipe")
    args = parser.parse_args()
    os.umask(0o077)
    extract(args.stock, args.out, args.password_stdin)


if __name__ == "__main__":
    main()
