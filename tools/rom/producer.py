# SPDX-License-Identifier: Apache-2.0
"""Create a reviewable target-files recipe. Only named, classified objects may enter delivery."""
from pathlib import Path, PurePosixPath
import collections
import hashlib
import os
import re
import stat
import shutil
import tempfile
import zipfile

import bundle
import signatures
from identity import canonical, digest, items, require, PRESIGNED, unique_json

PREFIX = bundle.VENDOR
K = bundle.KERNEL
APP_NAMES = signatures.PLATFORM_APKS
ALLOWED_APKS = {"ZuiCamera.apk", "ZuiCameraAssistant.apk", "ZuiGallery.apk",
                "XuiRecorder.apk", "aptxals.apk", "aptxui.apk", "aptxacu.apk"}
LOCAL_APEX = "com.google.android.widevine-14316467.apex"
RESTRICTED = re.compile(
    rb"-----BEGIN (?:[A-Z0-9 ]+ )?PRIVATE KEY-----|[/\\]home[/\\][^/\\\x00\n]+[/\\](?:\.local/share/mojito|lenovo-mojito|mojito-publish-work)"
    rb"|/mnt/[a-z]/lenovo-mojito/|(?:ghp_|github_pat_)[a-zA-Z0-9_]{30,}")
NO_DELIVERY = {"com.google.android.gmssystem.prodvic.apex", "PrebuiltGmsCore.apk",
               "GoogleServicesFramework.apk", "Phonesky.apk", "GooglePartnerSetup.apk",
               "GoogleSetupWizard.apk", "Velvet.apk", "GoogleFeedback.apk", "keybox.xml"}


def pem_literal(kind=b"", *, dex=False, newline=False):
    marker = b"-----BEGIN " + kind + b"PRIVATE KEY-----"
    # DEX string_data_item prefixes an ASCII string with its length. The ELF
    # literals below are bounded by zero bytes in the compiled string table.
    return (bytes([len(marker)]) if dex else b"\x00") + marker + (b"\n" if newline else b"") + b"\x00"


PARSER_LITERALS = {
    "PRODUCT/lib64/libssh.so": (pem_literal(b"OPENSSH ", newline=True),),
    "SYSTEM/bin/ot-cli-ftd": (pem_literal(), pem_literal(b"EC ")),
    "SYSTEM_EXT/priv-app/ThemePicker/ThemePicker.apk": (pem_literal(dex=True),),
    "VENDOR/bin/hw/wpa_supplicant": (pem_literal(b"TSS2 "),),
    "VENDOR/lib64/libpasn.so": (pem_literal(b"TSS2 "),),
}


def safety(data, path):
    # Account only for complete, NUL-terminated parser strings at the reviewed
    # paths. A header followed by encoded data still blocks publication.
    for literal in PARSER_LITERALS.get(path, ()):
        data = data.replace(literal, b"\x00")
    require(not RESTRICTED.search(data), "Unexpected credential marker or local build path in " + path)


def factory_paths(index):
    """Prefer a matching installation path over ambiguous duplicate file content."""
    direct = {}
    for local in index:
        if local.startswith(PREFIX):
            name = local[len(PREFIX):]
            part, rest = name.split("/", 1)
            direct[part.upper() + "/" + rest] = local
        if local.startswith(K):
            fields = local[len(K):].split("/")
            dest = {"vendor_ramdisk": "VENDOR_BOOT/RAMDISK", "system_dlkm": "SYSTEM_DLKM",
                    "vendor_dlkm": "VENDOR_DLKM"}.get(fields[0])
            if dest and len(fields) == 2:
                direct[dest + "/lib/modules/" + fields[1]] = local
    direct["VENDOR_BOOT/dtb"] = direct["RECOVERY/dtb"] = K + "dtbs/sun.dtb"
    direct[bundle.BOOT_DTBO] = K + "dtbo.img"
    return direct


def put_object(folder, file, sha):
    dest = folder / sha
    if dest.exists():
        require(not dest.is_symlink() and digest(dest) == sha, "Existing object does not match")
    else:
        file.rename(dest)


def copy_and_hash(archive, info, path, remote=True):
    hasher = hashlib.sha256()
    retained = b""
    with archive.open(info) as source, path.open("xb") as stream:
        while block := source.read(1 << 20):
            if remote:
                safety(retained + block, info.filename)
                retained = block[-192:]
            hasher.update(block)
            stream.write(block)
    require(path.stat().st_size == info.file_size, "Unexpected ZIP length")
    return hasher.hexdigest()


def clipped_certificates(data, keep):
    lines = []
    for original in data.decode().splitlines():
        if original.strip() and not original.startswith("#"):
            row, = items(original)
            if row["name"] in keep:
                lines.append(original)
    require({x["name"] for x in items("\n".join(lines))} == set(keep),
            "Missing certificates for an installed Android component")
    return ("\n".join(lines) + "\n").encode()


def eligible(obj, path, module, module_hash):
    """Fail on every unaccounted driver, factory module, firmware image or privileged prebuilt."""
    name = PurePosixPath(path).name
    require(name not in NO_DELIVERY and name not in APP_NAMES | ALLOWED_APKS | {LOCAL_APEX},
            "Unclassified proprietary component " + path)
    require(not any(x[0].startswith("vendor/lenovo/") for x in module),
            "Vendor module not covered by local recipe " + path)
    require(not name.endswith(".img") or path == "SYSTEM/etc/apexd/empty_erofs.img",
            "Unexpected prebuilt image " + path)
    if name.endswith(".ko"):
        require(path == "VENDOR_DLKM/lib/modules/mojito_video_busy.ko" and obj == module_hash,
                "Unexpected kernel module " + path)
    if path.startswith(("VENDOR/firmware/", "VENDOR/dsp/", "VENDOR/lib/rfsa/", "ODM/firmware/")):
        raise ValueError("Unclassified firmware " + path)
    if path.startswith(("VENDOR/lib64/", "VENDOR/bin/", "VENDOR/apex/", "VENDOR/lib/", "ODM/lib64/")):
        require(module and all(x[0] for x in module), "Unattributed native component " + path)
    if name.endswith((".apk", ".apex", ".capex", ".apk.gz")):
        require(module, "Unattributed Android package " + path)


def validate_plan(plan):
    signed_apps = {key for key, value in plan["packages"].items() if value == PRESIGNED}
    signed_apex = {key for key, value in plan["apex"].items() if value == PRESIGNED}
    require(signed_apps == ALLOWED_APKS, "Review all pre-signed APKs: " + repr(sorted(signed_apps)))
    require(signed_apex == {LOCAL_APEX, "com.android.apex.cts.shim.apex"},
            "Review all pre-signed APEXes: " + repr(sorted(signed_apex)))
    require(all(plan["packages"].get(name) == "platform" for name in APP_NAMES),
            "Changed platform signing policy")
    require(not NO_DELIVERY.intersection(plan["packages"]) and
            not NO_DELIVERY.intersection(plan["apex"]), "Unexpected Google package")


class Builder:
    def __init__(self, root, factory, plan, modules, build_inputs, resume=False):
        validate_plan(plan)
        self.plan, self.modules = plan, modules
        self.root = root.resolve(strict=True)
        self.objects = root / "objects"
        self.objects.mkdir(exist_ok=resume)
        self.local = bundle.verify_factory(factory)
        self.index = bundle.factory_index()
        self.direct = factory_paths(self.index)
        self.factory_hashes = collections.defaultdict(list)
        self.forbidden = set()
        for item in unique_json((bundle.REPO / "extract/inputs.json").read_bytes()):
            name = item["destination"]
            if (self.local / name).stat().st_size > 32:
                self.factory_hashes[item["output_sha256"]].append(name)
                self.forbidden.update([item["sha256"], item["output_sha256"]])
        self.module = digest(build_inputs / K / "vendor_dlkm/mojito_video_busy.ko")
        self.kernel = digest(build_inputs / K / "Image-pidns")
        self.desktop = digest(build_inputs / "vendor/mojito/workstation/offline/root_part.zst")
        require(self.kernel not in self.forbidden, "A custom kernel is required for publication")
        if resume:
            require((self.root / "keyplan.json").read_bytes() == canonical(plan), "Signing plan changed")
        else:
            (self.root / "keyplan.json").write_bytes(canonical(plan))

    def build(self, tf, variant, store=None, apk=None, descriptor=None):
        require(variant in ("self", "project"), "Bad signing mode")
        public = variant == "project"
        require(public == (store is not None and apk is not None), "Signing service mismatch")
        if public:
            require(descriptor is not None and descriptor.resolve(strict=True) == descriptor and
                    digest(descriptor) == self.index[bundle.FIRMWARE], "Unexpected signing descriptor")
        path = self.root / (variant + ".json")
        require(not path.exists(), "Use a new recipe")
        records, inventory = [], {}
        with tempfile.TemporaryDirectory(dir=self.root) as temp, zipfile.ZipFile(tf) as archive:
            for entry, info in bundle.regular_records(archive):
                name = entry["path"]
                records.append(entry)
                if not stat.S_ISREG(entry["mode"]):
                    continue
                module = self.modules.get(name, [])
                sample = Path(temp) / "sample"
                self.record(name, info, entry, archive, sample, module, store, apk, descriptor)
                if sample.exists():
                    sample.unlink()
                if "local" not in entry:
                    inventory[name] = module
        doc = {"device": "TB522FU", "build": bundle.RELEASE, "variant": variant, "schema": 1,
               "files": records}
        bundle.check_recipe(doc, variant)
        path.write_bytes(canonical(doc))
        return inventory

    def record(self, name, info, entry, archive, sample, module, store, apk, descriptor):
        key = self.direct.get(name)
        basename = PurePosixPath(name).name
        generated = None
        if name == bundle.BOOT_DTBO:
            entry.update(local=key, sha256=self.index[key], size=(self.local / key).stat().st_size)
            return
        if name == bundle.SD_DEP:
            raw = bundle.modules_dep((self.local / key).read_bytes())
            require(archive.read(info) == raw, "Kernel dependency ordering changed")
            entry.update(local=key, make="modules", sha256=hashlib.sha256(raw).hexdigest())
            return
        if basename in APP_NAMES:
            require(key and PurePosixPath(key).name == basename, "Unexpected platform app location")
            require(self.plan["packages"][basename] == "platform", "Unexpected APK signer")
            if store:
                sha = hashlib.sha256(archive.read(info)).hexdigest()
                apk.sign(self.local / key, sample, sha)
                entry.update(local=key, make="platform", sha256=sha)
            else:
                entry.update(local=key, sha256=self.index[key], size=(self.local / key).stat().st_size)
            return
        if name == "META/apkcerts.txt":
            generated = clipped_certificates(archive.read(info), self.plan["packages"])
        if store and name == "META/misc_info.txt":
            generated = signatures.public_misc(archive.read(info).decode(), store, descriptor).encode()
        if store and name in ("META/apexkeys.txt", "META/apkcerts.txt", "META/otakeys.txt"):
            # Only add_img_to_target_files consumes this metadata, never an APK signer.
            generated = (generated if generated is not None else archive.read(info)).replace(
                str(store).encode() + b"/", b"release-public/")
        if generated is not None:
            safety(generated, name)
            sample.write_bytes(generated)
            sha = hashlib.sha256(generated).hexdigest()
            entry["size"] = len(generated)
        else:
            sha = copy_and_hash(archive, info, sample, remote=key is None)
        entry["sha256"] = sha
        if key and self.index.get(key) == sha:
            entry["local"] = key
            return
        if sha in self.factory_hashes:
            entry["local"] = sorted(self.factory_hashes[sha])[0]
            return
        if key:
            # The AOSP CAS service supersedes its same-named factory prebuilt.
            require(name == "VENDOR/apex/com.android.hardware.cas.apex"
                    and any(m[0].startswith("hardware/interfaces/cas/") for m in module),
                    f"Unexpected factory transformation for {name}")
            safety(sample.read_bytes(), name)
        require(sha not in self.forbidden, "Found untransformed factory bytes in " + name)
        eligible(sha, name, module, self.module)
        if name == "BOOT/kernel":
            require(sha == self.kernel, "Not the source-built kernel")
        if name == "SYSTEM_EXT/share/mojito-linux/root_part.zst":
            require(sha == self.desktop, "Wrong offline workstation")
        put_object(self.objects, sample, sha)
