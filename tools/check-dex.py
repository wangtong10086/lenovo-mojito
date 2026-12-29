#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Read code from a trusted local TB522FU build and run the pinned ART DEX verifier."""
import argparse
from collections import Counter
import gzip
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent / "rom"))
import bundle
import runtime
from identity import require

DEX = re.compile(r"classes([0-9]*)\.dex")
PACKAGES = (".apk", ".apk.gz", ".jar")
APEX = (".apex", ".capex")
ART = "prebuilts/module_sdk/art/current/host-exports/x86_64/bin/dexdump"
TARGET = "target/product/mojito/obj/PACKAGING/target_files_intermediates/lineage_mojito-target_files.zip"


def dex_names(names):
    entries = [name for name in names if DEX.fullmatch(name)]
    expected = {"classes" + (str(i) if i > 1 else "") + ".dex" for i in range(1, len(entries) + 1)}
    require(expected == set(entries), "Repeated or non-contiguous DEX files")
    return entries


class Inspector:
    def __init__(self, android):
        self.android = android
        self.tool = android.top / ART
        self.counts = Counter()
        self.code = set()
        require(self.tool.is_file(), "Missing the Android ART host tools")

    def check(self, path, label):
        # Verify every DEX separately. Do not let a missing index hide later files.
        with zipfile.ZipFile(path) as z:
            names = dex_names(z.namelist())
            if not names:
                self.counts["no-dex"] += 1
                return
            for name in names:
                item = self.android.work / name
                require(0 < z.getinfo(name).file_size <= 1 << 30, "Invalid DEX size")
                with z.open(name) as inp, item.open("xb") as out:
                    shutil.copyfileobj(inp, out, length=1 << 20)
                result = subprocess.run([self.tool, "-c", item], cwd=self.android.work,
                                        env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=180)
                require(result.returncode == 0 and b"Checksum verified" in result.stdout,
                        "ART rejected " + label + "!" + name)
                item.unlink()
                self.counts["dex"] += 1
            self.code.add(label)
            self.counts[path.suffix] += 1
            if "!" in label:
                self.counts["inside-apex"] += 1

    def container(self, path, label):
        self.counts["apex"] += 1
        if path.suffix == ".capex":
            original = path.with_suffix(".apex")
            with zipfile.ZipFile(path) as z, z.open("original_apex") as src, original.open("xb") as out:
                shutil.copyfileobj(src, out, length=1 << 20)
            path = original
        bin_dir = self.android.host / "bin"
        root = path.parent / "content"
        self.android.run("deapexer", "--debugfs_path", bin_dir / "debugfs_static",
                         "--fsckerofs_path", bin_dir / "fsck.erofs", "extract", path, root,
                         cwd=path.parent, timeout=240)
        for p in sorted(root.rglob("*")):
            if not p.name.endswith(PACKAGES) or p.is_symlink():
                continue
            require(p.is_file() and p.resolve() == p, "Unexpected package inside APEX")
            self.package(p, label + "!" + p.relative_to(root).as_posix())

    def package(self, path, label):
        if path.suffix == ".gz":
            expanded = path.with_suffix("")
            with gzip.open(path) as src, expanded.open("xb") as out:
                shutil.copyfileobj(src, out, length=1 << 20)
            path = expanded
        self.check(path, label)

    def inspect(self, archive):
        with zipfile.ZipFile(archive) as z:
            seen = set()
            for row, info in bundle.regular_records(z):
                name = row["path"]
                if not name.endswith(PACKAGES + APEX) or not stat.S_ISREG(row["mode"]):
                    continue
                require(name not in seen, "Duplicate package path")
                seen.add(name)
                with tempfile.TemporaryDirectory(dir=self.android.work) as tmp:
                    path = Path(tmp) / Path(name).name
                    with z.open(info) as inp, path.open("xb") as out:
                        shutil.copyfileobj(inp, out, length=1 << 20)
                    try:
                        if name.endswith(APEX):
                            self.container(path, name)
                        else:
                            self.package(path, name)
                    except (OSError, ValueError, zipfile.BadZipFile) as e:
                        raise ValueError(f"Code check failed in {name}: {e}") from e
        require({"SYSTEM/framework/framework.jar", "SYSTEM_EXT/priv-app/Settings/Settings.apk",
                 "SYSTEM_EXT/priv-app/LenovoParts/LenovoParts.apk"} <= self.code
                and self.counts["inside-apex"], "Incomplete framework or app coverage")
        print("ART static verification passed", dict(sorted(self.counts.items())))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--checkout", type=Path, required=True, help="local Android source tree with host tools")
    p.add_argument("--target-files", type=Path, help="optional locally signed target-files archive")
    args = p.parse_args()
    os.umask(0o077)
    require(os.geteuid() != 0, "Use a normal Linux account")
    top = args.checkout.resolve(strict=True)
    base = top / "out/community"
    with tempfile.TemporaryDirectory(prefix="mojito-code-") as directory:
        android = runtime.Android(Path(directory).resolve(), base / "host/linux-x86", top)
        Inspector(android).inspect((args.target_files or base / TARGET).resolve(strict=True))


if __name__ == "__main__":
    main()
