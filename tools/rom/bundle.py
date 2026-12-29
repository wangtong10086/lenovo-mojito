# SPDX-License-Identifier: Apache-2.0
"""A file-level target-files recipe. Untrusted paths are never extracted as a tar or ZIP tree."""
import contextlib
import hashlib
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import tempfile
import zipfile

from identity import canonical, digest, require, unique_json
from signatures import PLATFORM_APKS

REPO = Path(__file__).resolve().parents[2]
RELEASE = "v0.1.0-preview.1"
PARTITIONS = ("boot", "dtbo", "init_boot", "odm", "product", "recovery", "system",
              "system_dlkm", "system_ext", "vbmeta", "vbmeta_system", "vendor",
              "vendor_boot", "vendor_dlkm")
DIRECTORIES = {x.upper() for x in PARTITIONS} | {"ROOT", "META", "OTA", "PREBUILT_IMAGES", "INSTALL"}
KERNEL = "device/lenovo/mojito-kernel/"
VENDOR = "vendor/lenovo/mojito/proprietary/"
FIRMWARE = "oem/pvmfw.img"
SD_DEP = "VENDOR_DLKM/lib/modules/modules.dep"
SHA = re.compile(r"[a-f0-9]{64}")
APP_NAMES = frozenset(PLATFORM_APKS)
BOOT_DTBO = "PREBUILT_IMAGES/dtbo.img"


def safe_relative(name):
    require(isinstance(name, str) and name and len(name) <= 2048
            and all(c.isprintable() and c != "\\" for c in name)
            and all(p not in ("", ".", "..") and len(os.fsencode(p)) <= 255 for p in name.split("/")),
            "Invalid bundle path")
    return name


def target_path(name):
    safe_relative(name)
    require(name.split("/")[0] in DIRECTORIES, "Unexpected Android tree")
    require(PurePosixPath(name).name.lower() not in {"keybox.xml", "authorized_keys"}
            and not name.lower().endswith((".pk8", ".pfx", ".p12", ".jks", ".key", ".keystore")),
            "Unexpected credential file")
    return name


def check_layout(entries):
    names = {}
    for row in entries:
        name, mode = target_path(row["path"]), row["mode"]
        require(name not in names, f"Duplicate target {name}")
        require(mode in (0o40755, 0o100600, 0o100644, 0o100755, 0o120777), f"Bad Android mode for {name}")
        if PurePosixPath(name).name == "adb_keys":
            require(name in ("RECOVERY/RAMDISK/adb_keys", "ROOT/adb_keys") and stat.S_ISLNK(mode)
                    and row.get("link") == "/product/etc/security/adb_keys", "Pre-authorized debug host")
        names[name] = mode
        if stat.S_ISLNK(mode):
            require(isinstance(row["link"], str) and 0 < len(row["link"]) <= 2048
                    and all(x.isprintable() for x in row["link"]), "Bad link target")
        if stat.S_ISREG(mode):
            require(SHA.fullmatch(row["sha256"]) and 0 <= row["size"] <= 4 << 30,
                    "Invalid Android file size or digest")
            if "local" in row:
                safe_relative(row["local"])
                require(row.get("make") in (None, "platform", "modules"), "Unknown factory transform")
            else:
                require("make" not in row, "Missing local input")
    for name in names:
        for parent in PurePosixPath(name).parents:
            require(names.get(str(parent), 0o40755) == 0o40755, f"Target has a non-directory parent: {name}")
    return names


def check_recipe(recipe, variant):
    require(recipe["schema"] == 1 and recipe["device"] == "TB522FU"
            and recipe["build"] == RELEASE and recipe["variant"] == variant, "Wrong release")
    entries = recipe["files"]
    require(1000 < len(entries) < 100000, "Incomplete target manifest")
    names = check_layout(entries)
    for name in ("META/misc_info.txt", "META/ab_partitions.txt", BOOT_DTBO,
                 "BOOT/kernel", "VENDOR_BOOT/dtb", "RECOVERY/dtb",
                 "SYSTEM_EXT/share/mojito-linux/root_part.zst"):
        require(stat.S_ISREG(names.get(name, 0)), "Missing required file " + name)
    require([r.get("local") for r in entries if r["path"] == BOOT_DTBO] == [KERNEL + "dtbo.img"],
            "Wrong factory DTBO")
    platform = [r for r in entries if r.get("make") == "platform"]
    expected = APP_NAMES if variant == "project" else set()
    require(len(platform) == len(expected)
            and {PurePosixPath(r["path"]).name for r in platform} == expected, "Wrong platform apps")
    require(sum("local" in e for e in entries) >= 2850, "Missing OEM references")


def factory_index():
    records = unique_json((REPO / "extract/inputs.json").read_bytes())
    result = {safe_relative(row["destination"]): row["output_sha256"] for row in records}
    require(len(records) == len(result) == 2983 and FIRMWARE in result, "Wrong factory index")
    return result


def verify_factory(root):
    root = root.resolve(strict=True)
    for name, expected in factory_index().items():
        path = root / name
        require(path.resolve(strict=True) == path and path.is_file() and digest(path) == expected,
                "Missing or modified factory input " + name)
    return root


def modules_dep(content):
    before = b"/system/lib/modules/hid-uclogic-test.ko: /system/lib/modules/kunit.ko\n"
    add = b"/vendor/lib/modules/mojito_video_busy.ko:\n"
    require(content.count(before) == 1 and add not in content, "Unexpected kernel dependencies")
    return content.replace(before, before + add)


def add_zip_entry(archive, entry, source=None):
    name, mode = entry["path"], entry["mode"]
    if stat.S_ISDIR(mode):
        name += "/"
    item = zipfile.ZipInfo(name, (2009, 1, 1, 0, 0, 0))
    item.create_system = 3
    item.external_attr = mode << 16
    if stat.S_ISDIR(mode):
        item.external_attr |= 0x10
        archive.writestr(item, b"")
    elif stat.S_ISLNK(mode):
        archive.writestr(item, entry["link"].encode())
    else:
        item.file_size = entry["size"]
        with source.open("rb") as src, archive.open(item, "w") as dest:
            shutil.copyfileobj(src, dest, length=1 << 20)


def regular_records(archive):
    for info in archive.infolist():
        name = info.filename
        if name.startswith("IMAGES/") or name.startswith("OTA/") and name.endswith(".img"):
            continue
        name = target_path(name.removesuffix("/"))
        mode = info.external_attr >> 16
        if not stat.S_IFMT(mode):
            mode = (0o40755 if info.is_dir() else 0o100644)
        row = {"path": name, "mode": mode}
        if stat.S_ISLNK(mode):
            require(info.file_size <= 2048, "Oversized ZIP link")
            row["link"] = archive.read(info).decode()
        elif not stat.S_ISDIR(mode):
            require(stat.S_ISREG(mode) and info.file_size <= 4 << 30, "Unexpected ZIP entry")
            row["size"] = info.file_size
        yield row, info


def checked_object(objects, sha, length):
    require(SHA.fullmatch(sha), "Invalid object ID")
    path = objects / sha
    require(path.is_file() and path.resolve() == path and path.stat().st_size == length,
            "Missing or truncated object " + sha)
    return path


class Recipe:
    def __init__(self, root, local, variant):
        require(variant in ("project", "self"), "Unsupported signature mode")
        self.root = root.resolve(strict=True)
        self.local = verify_factory(local)
        self.data = unique_json((self.root / (variant + ".json")).read_bytes())
        check_recipe(self.data, variant)
        self.variant = variant
        self.verified = set()
        self.factory = factory_index()

    def _get(self, entry, generated, service=None):
        sha, size = entry["sha256"], entry["size"]
        if "local" not in entry:
            p = checked_object(self.root / "objects", sha, size)
            if sha not in self.verified:
                require(digest(p) == sha, "Damaged object " + sha)
                self.verified.add(sha)
            return p
        name = entry["local"]
        require(name in self.factory, "Undeclared OEM path")
        p = self.local / name
        method = entry.get("make")
        if method == "platform":
            require(service is not None and p.name == PurePosixPath(entry["path"]).name,
                    "Unexpected APK signer")
            dest = generated / p.name
            service.sign(p, dest, sha)
            p = dest
        elif method == "modules":
            require(entry["path"] == SD_DEP and name == KERNEL + "vendor_dlkm/modules.dep",
                    "Unexpected module update")
            result = generated / "modules.dep"
            result.write_bytes(modules_dep(p.read_bytes()))
            p = result
        else:
            require(self.factory[name] == sha, "Wrong OEM file " + name)
        require(p.stat().st_size == size and digest(p) == sha, "Factory output mismatch for " + name)
        return p

    def unsigned(self, output):
        require(self.variant == "self", "Use the self-signing bundle")
        with tempfile.TemporaryDirectory(dir=output.parent) as temp, zipfile.ZipFile(
                output, "x", allowZip64=True) as archive:
            for row in self.data["files"]:
                src = self._get(row, Path(temp)) if "sha256" in row else None
                add_zip_entry(archive, row, src)

    def project(self, tree, service):
        require(self.variant == "project", "Use the publisher bundle")
        tree.mkdir(mode=0o700)
        links = {}
        with tempfile.TemporaryDirectory(dir=tree.parent) as temp:
            for entry in self.data["files"]:
                dest = tree / entry["path"]
                mode = entry["mode"]
                dest.parent.mkdir(exist_ok=True, parents=True)
                if stat.S_ISDIR(mode):
                    dest.mkdir(exist_ok=True)
                elif stat.S_ISLNK(mode):
                    links[dest] = entry["link"]
                else:
                    source = self._get(entry, Path(temp), service)
                    with dest.open("xb") as out, source.open("rb") as inp:
                        shutil.copyfileobj(inp, out, length=1 << 20)
                    dest.chmod(mode & 0o777)
        # Absolute Android links exist only in this private temporary image root.
        # Create them last. No writes ever traverse them.
        for path, value in links.items():
            path.symlink_to(value)
