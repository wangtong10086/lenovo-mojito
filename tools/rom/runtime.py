# SPDX-License-Identifier: Apache-2.0
"""An isolated host workspace for the pinned AOSP releasetools."""
import os
import hashlib
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

import bundle
import identity
from identity import require

DESCRIPTOR = "stock-descriptor.img"


def linux_path(path):
    require(path.is_absolute() and re.fullmatch(r"[/A-Za-z0-9_+.-]+", str(path)),
            "Use a simple absolute Linux path without spaces for the build workspace")
    return path


def java_home():
    exe = shutil.which("javac", path="/usr/bin:/bin")
    require(exe, "Install OpenJDK 21 JDK")
    home = Path(exe).resolve().parents[1]
    version = subprocess.check_output([home / "bin/javac", "-version"], text=True,
                                      env={"PATH": "/usr/bin:/bin"}, stderr=subprocess.STDOUT)
    require(re.search(r"\bjavac 21(?:\.|\s)", version), "Select OpenJDK 21 for javac")
    return home


class Android:
    def __init__(self, directory, host, top, java=None):
        self.host = linux_path(host.resolve(strict=True))
        self.top = linux_path(top.resolve(strict=True))
        self.work = linux_path(directory.resolve(strict=True))
        java = java or java_home()
        temp = directory / "tmp"
        temp.mkdir(mode=0o700, exist_ok=True)
        self.temp = temp
        self.env = {
            "HOME": str(directory), "PATH": f"{self.host}/bin:{java}/bin:/usr/bin:/bin",
            "JAVA_HOME": str(java), "LD_LIBRARY_PATH": str(self.host / "lib64"),
            "ANDROID_BUILD_TOP": str(self.top), "OUT_DIR": str(directory / "out"),
            "ANDROID_HOST_OUT": str(self.host), "ANDROID_PRODUCT_OUT": str(directory / "product"),
            "TMPDIR": str(temp), "LC_ALL": "C.UTF-8", "TZ": "UTC",
            "PYTHONDONTWRITEBYTECODE": "1", "ZIPOPT": "-0",
            "JAVA_TOOL_OPTIONS": "-XX:ActiveProcessorCount=3 -Xmx1536m",
        }

    def run(self, name, *args, cwd=None, log=None, **kw):
        cmd = [self.host / "bin" / name, *args]
        if log is not None:
            with log.open("ab") as f:
                r = subprocess.run(cmd, cwd=cwd or self.top, env=self.env, stdin=subprocess.DEVNULL,
                                   stdout=f, stderr=subprocess.STDOUT, **kw)
            if r.returncode:
                raise RuntimeError(f"{name} exited with {r.returncode}. Inspect {log}")
            return ""
        r = subprocess.run(cmd, cwd=cwd or self.top, env=self.env, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
        if r.returncode:
            raise RuntimeError(f"{name} exited with {r.returncode}\n{r.stdout[-1800:]}")
        return r.stdout

    def sign(self, source, output, plan, store, firmware, log):
        require(not output.exists() and not output.is_symlink(), "Refusing to overwrite signed build")
        require(identity.digest(firmware) == bundle.factory_index()[bundle.FIRMWARE], "Wrong CN firmware")
        linux_path(store)
        # The AVB tool expects a single, space-free token in its descriptor option.
        descriptor = self.work / DESCRIPTOR
        shutil.copyfile(firmware, descriptor)
        firmware = linux_path(descriptor)
        args = identity.args(plan, store, firmware)
        self.run("sign_target_files_apks", "-p", self.host, "--threads", "3", *args,
                 source, output, log=log)
        require(output.is_file(), "No signed output")

    def rebuild(self, tree, log):
        require(not (tree / "IMAGES").exists(), "Never reuse existing images")
        # sign_target_files_apks.RegenerateKernelPartitions creates DTBO before
        # reloading misc_info, so that one descriptor uses SHA256(input fingerprint)
        # as salt but the final fingerprint as its property. Reproduce this order.
        # The signed parent vbmeta and the image hash are independently checked.
        fp = fingerprint(tree)
        salt = hashlib.sha256(fp.removesuffix("release-keys").encode() + b"test-keys").hexdigest()
        expected = "com.android.build.dtbo.fingerprint:" + fp
        metadata = (tree / "META/misc_info.txt").read_text().splitlines()
        require("dtbo_size=33554432" in metadata and
                "avb_dtbo_add_hash_footer_args=--prop " + expected in metadata, "Unexpected DTBO settings")
        raw = tree / bundle.BOOT_DTBO
        require(identity.digest(raw) == bundle.factory_index()[bundle.KERNEL + "dtbo.img"],
                "Expected unpadded CN DTBO")
        dest = tree / "IMAGES/dtbo.img"
        dest.parent.mkdir()
        shutil.copyfile(raw, dest)
        self.run("avbtool", "add_hash_footer", "--image", dest, "--partition_size", "33554432",
                 "--partition_name", "dtbo", "--salt", salt, "--prop", expected, log=log)
        self.run("add_img_to_target_files", "-p", self.host, "--is_signing", "--add_missing",
                 tree, log=log)

    def vintf(self, source, log):
        self.run("check_target_files_vintf", "-p", self.host, source, log=log)


def signed_images(archive, result):
    result.mkdir()
    with zipfile.ZipFile(archive) as z:
        declared = z.read("META/ab_partitions.txt").decode().splitlines()
        require(sorted(declared) == sorted(bundle.PARTITIONS), "Unexpected partition set")
        require(not any(Path(f).name == "pvmfw.img" for f in z.namelist()), "Bundled firmware")
        for name in bundle.PARTITIONS:
            with z.open(f"IMAGES/{name}.img") as src, (result / (name + ".img")).open("xb") as dst:
                shutil.copyfileobj(src, dst, length=4 << 20)


def fingerprint(path):
    if path.is_file():
        with zipfile.ZipFile(path) as z:
            data = z.read("SYSTEM/build.prop").decode()
    else:
        data = (path / "SYSTEM/build.prop").read_text()
    values = re.findall(r"^ro\.build\.fingerprint=(.+)$", data, re.M)
    require(len(values) == 1 and re.fullmatch(
        r"Lenovo/lineage_mojito/mojito:17/[A-Z0-9.]+/[0-9]{10}:userdebug/release-keys", values[0]),
        "Expected a signed TB522FU Android 17 userdebug build")
    return values[0]
