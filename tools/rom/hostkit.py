# SPDX-License-Identifier: Apache-2.0
"""Curate the Ubuntu x86-64 tools used by the two local assembly modes."""
from pathlib import Path
import re
import shutil
import stat
import subprocess
import zipfile

import identity
from identity import require, digest

TOOLS = frozenset("""
aapt2 add_img_to_target_files apex_compression_tool apexd_host apexer apksigner
avb_openssl avbtool care_map_generator check_target_files_vintf checkvintf
deapexer debugfs_static e2fsck e2fsdroid fec fsck.erofs fsverity
fsverity_manifest_generator fsverity_metadata_generator initrd_bootconfig lpmake lz4
mkbootfs mkbootimg mke2fs mkfs.erofs mkuserimg_mke2fs resize2fs
sefcontext_compile sepolicy-analyze sign_target_files_apks sign_virt_apex simg2img
soong_zip tune2fs unpack_bootimg zip2zip
""".split())
SYSTEM = frozenset("""
ld-linux-x86-64.so.2 libc.so.6 libdl.so.2 libgcc_s.so.1 libm.so.6
libpthread.so.0 librt.so.1 libresolv.so.2 libutil.so.1 libstdc++.so.6 libz.so.1
""".split())
JARS = ("signapk.jar", "apksigner.jar")
JNI = ("libconscrypt_openjdk_jni.so",)
PEM = re.compile(br"-----BEGIN (?:[A-Z0-9 ]+ )?PRIVATE KEY-----\s+[a-zA-Z0-9+/=]{30,}")
CERT = re.compile(br"\s*-----BEGIN CERTIFICATE-----\s+[A-Za-z0-9+/=\s]+-----END CERTIFICATE-----\s*")


def libraries(binary):
    with binary.open("rb") as f:
        if f.read(4) != b"\x7fELF":
            return []
    output = subprocess.check_output(["readelf", "-d", binary], text=True,
                                     env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
    names = re.findall(r"\(NEEDED\).*?\[([^]]+)\]", output)
    require(all(re.fullmatch(r"[\w+.-]+\.so(?:\.[\d.]+)?", n) for n in names), "Unexpected DT_NEEDED")
    return names


def check_artifact(path, checkout):
    prefix = str(checkout.resolve(strict=True)).encode() + b"/"

    def check(data, name):
        require(not PEM.search(data), "Unexpected private material in " + name)
        require(prefix not in data, "Local checkout path in " + name)

    check(path.read_bytes(), path.name)
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            for entry in z.infolist():
                n = entry.filename
                require(not n.endswith((".pk8", ".pfx", ".jks", ".keystore", ".key")),
                        "Unexpected credential in " + path.name + "!" + n)
                check(z.read(entry), path.name + "!" + n)


def stage(host, top, directory, plan):
    """Copy exactly the named files and the required DSO closure. Never export an Android out/ tree."""
    dest, checkout = directory / "host", directory / "top"
    dest.mkdir()
    checkout.mkdir()
    inventory = {}
    needed = ({"bin/" + tool for tool in TOOLS} | {"framework/" + jar for jar in JARS} |
              {"lib64/" + so for so in JNI})
    while needed:
        item = min(needed)
        needed.remove(item)
        if item in inventory:
            continue
        path = host / item
        require(path.is_file() and path.resolve().is_relative_to(host), "Build host tool " + item)
        check_artifact(path, top)
        out = dest / item
        out.parent.mkdir(exist_ok=True)
        shutil.copyfile(path, out)
        out.chmod(0o755 if item.startswith("bin/") else 0o644)
        inventory[item] = digest(out)
        for lib in libraries(path):
            if lib not in SYSTEM:
                needed.add("lib64/" + lib)

    # AOSP replaces Android's original public certificate hashes in policy XML.
    # Never copy the private development keys located next to those certificates.
    for name in sorted(set(plan["custom"]) |
                       {identity.SECURITY + k + ".x509.pem" for k in ("testkey", *identity.PLATFORM)
                        if k != "releasekey"}):
        identity.check_path(name)
        pem = top / name
        require(pem.resolve().is_relative_to(top) and CERT.fullmatch(pem.read_bytes()),
                "Not a public X.509 certificate " + name)
        out = checkout / name
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(pem, out)
        out.chmod(0o644)
        inventory["cert:" + name] = digest(out)
    return inventory
