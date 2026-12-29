#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the Linux libraries behind Darling's optional loaders, independently of app startup."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import subprocess

PACKAGE = "libfmt10_10.1.1+ds1-4_arm64.deb"
DEB_SIZE = 121252
DEB_SHA = "e10e3f745fb3cb517f67c76fe4ed8476e6efb4ab28a8e8640e4e6d634bdb8ae0"
LIB_SHA = "d68ff102acad198a5831ae65e834518c83002e84dbe0ae732b834bd136b8af6f"
ABI = Path("/usr/lib/aarch64-linux-gnu")
REAL = "libfmt.so.10.1.0"
LINK = "libfmt.so.10"
BACKENDS = ("fexcore", "heif", "m68k", "ppc", "svg")
PPC_SHA = "54de5f33b091008408328f60af9010eae81047b57b05db975c5e3e6356a879d6"
STATE = "install ok installed"
VERSION = "10.1.1+ds1-4"


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def package(directory):
    path = directory / PACKAGE
    st = path.lstat()
    require(stat.S_ISREG(st.st_mode) and st.st_size == DEB_SIZE, "expected a regular arm64 package")
    data = path.read_bytes()
    require(digest(data) == DEB_SHA, "unexpected Debian package")
    return data


def installed_library(root):
    directory = root / ABI.relative_to("/")
    require(directory.resolve(strict=True) == directory and
            (directory / LINK).readlink() == Path(REAL), "unexpected SONAME link")
    obj = directory / REAL
    require(stat.S_ISREG(obj.lstat().st_mode) and digest(obj.read_bytes()) == LIB_SHA,
            "unexpected libfmt payload")


def check_image(root):
    """Only inspect arm64 binaries. Never run guest code or follow links into the build host."""
    root = root.resolve(strict=True)
    installed_library(root)
    db = root / "var/lib/dpkg/status"
    require(db.resolve(strict=True) == db, "unexpected dpkg database path")
    records = db.read_text().split("\n\n")
    fmt = [r for r in records if r.startswith("Package: libfmt10\n")]
    require(len(fmt) == 1 and {"Architecture: arm64", "Status: " + STATE, "Version: " + VERSION}
            <= set(fmt[0].splitlines()), "missing arm64 libfmt10 package record")
    # All of these native helpers currently use the ordinary Debian library path.
    # Check their direct dependencies in addition to the Mach-O slice checks.
    stage = root / "opt/mojito-darling/incoming/libexec/darling/lib"
    require(stage.resolve(strict=True) == stage, "unexpected staging directory")
    for name in BACKENDS:
        path = stage / ("libdarling-" + name + ".so")
        require(stat.S_ISREG(path.lstat().st_mode), "missing regular backend " + name)
        with path.open("rb") as f:
            header = f.read(20)
        require(header[:6] == b"\x7fELF\x02\x01" and header[16:20] == b"\x03\0\xb7\0",
                "expected AArch64 shared library " + name)
        info = subprocess.check_output(["readelf", "-W", "-d", path], text=True,
                                       env={**os.environ, "LC_ALL": "C"})
        needed = re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", info)
        require(needed and len(needed) == info.count("(NEEDED)"), "missing dependency list")
        for soname in needed:
            require("/" not in soname and soname not in (".", ".."), "invalid SONAME")
            entry = root / ABI.relative_to("/") / soname
            if entry.is_symlink():
                target = entry.readlink()
                require(len(target.parts) == 1 and not target.is_absolute(), "non-local link " + soname)
                entry = entry.parent / target
            require(stat.S_ISREG(entry.lstat().st_mode) and entry.stat().st_size > 0,
                    "invalid library " + soname)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--package", type=Path, metavar="DEBS", help="verify package for image build")
    group.add_argument("--check-image", type=Path, metavar="ROOT", help="check unpacked build tree")
    args = parser.parse_args()
    if args.package:
        package(args.package)
        print(args.package / PACKAGE)
    elif args.check_image:
        check_image(args.check_image)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        raise SystemExit(str(exc)) from None
