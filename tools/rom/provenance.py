# SPDX-License-Identifier: Apache-2.0
"""Map installed Android paths to Soong modules, without serializing build-host paths."""
from pathlib import Path
import re

from identity import require

# These two packages and their v4 signature files are produced directly by
# build/make/core/Makefile, outside Soong. Both are checked again by verify.py.
MANIFESTS = {"SYSTEM": "SYSTEM/etc/security/fsverity/BuildManifest.apk",
             "SYSTEM_EXT": "SYSTEM_EXT/etc/security/fsverity/BuildManifestSystemExt.apk"}


def soong(file, prefix="out/community/target/product/mojito/"):
    """Read the product Make bridge and attribute the two Make-generated APKs."""
    mapping = {}
    module = kind = project = ""
    with file.open(encoding="utf-8") as f:
        for line in f:
            if line.startswith("include $(CLEAR_VARS)"):
                found = re.search(r"# type: ([^,]+)", line)
                module = project = ""
                kind = found[1] if found else ""
            elif line.startswith("LOCAL_MODULE := "):
                module = line.strip().split(" := ", 1)[-1]
            elif line.startswith("LOCAL_PATH := "):
                project = line.strip().split(" := ", 1)[-1]
            elif line.startswith(("LOCAL_SOONG_INSTALLED_MODULE := ", "LOCAL_SOONG_INSTALL_PAIRS ")):
                for pair in line.split()[2:]:
                    dst = pair.split(":")[-1]
                    if not dst.startswith(prefix):
                        continue
                    part, _, tail = dst[len(prefix):].partition("/")
                    if part not in ("vendor", "system", "system_ext", "product", "odm",
                                    "system_dlkm", "vendor_dlkm", "root", "recovery", "ramdisk",
                                    "vendor_ramdisk"):
                        continue
                    require(not project.startswith("/") and ".." not in Path(project).parts,
                            "Non-portable module source path")
                    part = {"ramdisk": "BOOT/RAMDISK", "vendor_ramdisk": "VENDOR_BOOT/RAMDISK",
                            "recovery": "RECOVERY"}.get(part, part.upper())
                    path = f"{part}/{tail}"
                    entry = (project, module, kind)
                    if entry not in mapping.setdefault(path, []):
                        mapping[path].append(entry)
    for name in MANIFESTS.values():
        for path in (name, name + ".idsig"):
            require(path not in mapping, "Review new fs-verity package source " + path)
            mapping[path] = [("build/make/core", "fsverity-generate-and-install-manifest-apk",
                              "make_generated")]
    return mapping
