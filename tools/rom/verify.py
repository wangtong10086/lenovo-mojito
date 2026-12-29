# SPDX-License-Identifier: Apache-2.0
"""Offline build checks for one CN TB522FU, independent of an attached tablet."""
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import ssl
import stat
import struct
import tempfile
import zipfile

import bundle
import identity
import runtime
from identity import digest, require, PRESIGNED
from provenance import MANIFESTS

CHAINS = {"boot": 3, "recovery": 1, "vbmeta_system": 2}
COVER = {"boot": {"boot"}, "recovery": {"recovery"},
         "vbmeta": {"dtbo", "vendor_boot", "odm", "system_dlkm", "vendor", "vendor_dlkm"},
         "vbmeta_system": {"init_boot", "product", "system", "system_ext", "pvmfw"}}
OEM = "qti/TB522FU/TB522FU:17/CQ2A.260712.001/10.076.261103C:user/release-keys"
PARTITIONS = frozenset(bundle.PARTITIONS)
SDK = 37


def descriptor_policy(name, text, fingerprint):
    """Check descriptor membership, flags, partitions and the independent OEM descriptor."""
    fields = {}
    for prop in ("Algorithm", "Flags", "Rollback Index", "Rollback Index Location"):
        found = re.findall(r"^" + prop + r": +(\S+) *$", text, re.M)
        require(len(found) == 1, "Missing or duplicated AVB property " + prop)
        fields[prop] = found[0]
    require(fields["Algorithm"] == "SHA256_RSA4096" and fields["Flags"] == "0" and
            fields["Rollback Index Location"] == "0", "Unexpected AVB header")
    expected = COVER[name]
    seen, chain = [], {}
    for descriptor in re.split(r"^    (?=\S)", text, flags=re.M):
        if not descriptor.startswith(("Hash descriptor:", "Hashtree descriptor:",
                                      "Chain Partition descriptor:")):
            continue
        parts = re.findall(r"^ +Partition Name: +(\w+)$", descriptor, re.M)
        require(len(parts) == 1 and re.findall(r"^ +Flags: +(\d+)$", descriptor, re.M) == ["0"],
                "Unexpected AVB descriptor flags or name")
        part, = parts
        if descriptor.startswith("Chain"):
            require(part not in chain, "Duplicate AVB chain target")
            index, = re.findall(r"^ +Rollback Index Location: +(\d+)$", descriptor, re.M)
            chain[part] = int(index)
        else:
            seen.append(part)
            require(re.findall(r"^ +Hash Algorithm: +(\S+)$", descriptor, re.M) == ["sha256"],
                    "Wrong AVB hash algorithm")
        if part == "pvmfw":
            require(descriptor.startswith("Hash descriptor:") and
                    re.search(r"^ +Image Size: +761856 bytes$", descriptor, re.M) and
                    re.search(r"^ +Digest: +108e571cc2b3570e40ac92d4cc73a865e9c5a700f7855c977a53eab4b38703b7$",
                              descriptor, re.M), "Unexpected factory pvmfw descriptor")
    require(sorted(seen) == sorted(expected) and chain == (CHAINS if name == "vbmeta" else {}),
            "Wrong AVB coverage in " + name)
    fp = re.findall(r"^ +Prop: com\.android\.build\.(\w+)\.fingerprint -> '([^']+)'$", text, re.M)
    require(sorted(fp) == sorted((p, OEM if p == "pvmfw" else fingerprint) for p in expected),
            "Inconsistent build identity in " + name)
    return int(fields["Rollback Index"])


LOGICAL = frozenset(("system", "system_ext", "product", "odm", "vendor", "system_dlkm", "vendor_dlkm"))
FIXED = {"boot": 96 << 20, "vendor_boot": 96 << 20, "init_boot": 8 << 20,
         "dtbo": 32 << 20, "recovery": 100 << 20}
GROUP_BYTES = 24691867648


def sparse_size(image):
    """Recognize and bound Android sparse v1 files produced by this ext4 build."""
    with image.open("rb") as f:
        header = f.read(28)
        if header[:4] != b"\x3a\xff\x26\xed":
            return None
        require(len(header) == 28, "Truncated sparse header")
        _, major, minor, base, chunk, block, count, chunks, crc = struct.unpack("<I4H4I", header)
        require((major, minor, base, chunk, block, crc) == (1, 0, 28, 12, 4096, 0) and
                0 < chunks <= count <= GROUP_BYTES // block, "Unsupported sparse layout")
        left = count
        for _ in range(chunks):
            info = f.read(chunk)
            require(len(info) == chunk, "Truncated sparse chunk")
            kind, reserved, blocks, length = struct.unpack("<2H2I", info)
            # Raw data, a repeated 32-bit fill, or a skipped (zero) range.
            size = {0xCAC1: blocks * block, 0xCAC2: 4, 0xCAC3: 0}.get(kind)
            require(reserved == 0 and 0 < blocks <= left and size is not None and
                    length == chunk + size, "Invalid sparse chunk")
            f.seek(size, os.SEEK_CUR)
            left -= blocks
        require(not left and f.tell() == image.stat().st_size, "Sparse image length mismatch")
        return count * block


def expand_logical(android, images):
    """Run only inside a new staging tree. Never rewrite user-supplied images during verify."""
    plan = {}
    total = 0
    for name in sorted(LOGICAL):
        image = images / (name + ".img")
        require(image.is_file() and image.resolve() == image, "Not a regular partition " + name)
        length = sparse_size(image)
        if length is not None:
            plan[image] = length
        total += length if length is not None else image.stat().st_size
    require(total <= GROUP_BYTES, "Logical images exceed the dynamic partition group capacity")
    with tempfile.TemporaryDirectory(dir=images) as folder:
        for src, length in plan.items():
            raw = Path(folder) / src.name
            android.run("simg2img", src, raw)
            require(raw.stat().st_size == length, "Bad expanded size " + src.name)
            with raw.open("rb") as f:
                head = f.read(2048)
                f.seek(-64, os.SEEK_END)
                image_header(src.stem, length, head, f.read(4))
        for src in plan:
            (Path(folder) / src.name).replace(src)


def image_header(part, size, head, footer):
    """Reject a mixed flashing set before invoking host AVB tools. All images are raw."""
    require(part in PARTITIONS and size > 0 and size % 4096 == 0 and len(head) == 2048,
            "Invalid raw partition length " + part)
    if part in ("vbmeta", "vbmeta_system"):
        require(head.startswith(b"AVB0") and size <= 65536, "Invalid vbmeta image " + part)
        return
    require(footer == b"AVBf", "Missing AVB footer on " + part)
    if part in LOGICAL:
        require(head[1080:1082] == b"\x53\xef", "Expected raw ext4 on " + part)
        return
    require(size == FIXED[part], "Wrong partition length for " + part)
    if part == "vendor_boot":
        require(struct.unpack_from("<8sII", head) == (b"VNDRBOOT", 4, 4096), "Bad vendor_boot header")
    elif part == "dtbo":
        require(head[:4] == b"\xd7\xb7\xab\x1e" and 32 <= int.from_bytes(head[4:8], "big") < size,
                "Bad DTBO header")
    else:
        magic, kernel, ramdisk = struct.unpack_from("<8sII", head)
        require(magic == b"ANDROID!" and int.from_bytes(head[40:44], "little") == 4
                and 0 < kernel + ramdisk < size, "Bad Android v4 header on " + part)
        if part == "boot":
            require(kernel and not ramdisk, "Expected kernel-only boot image")
        else:
            require(not kernel and ramdisk, "Expected ramdisk-only " + part)


def image_info(images):
    result = {}
    for part in sorted(PARTITIONS):
        image = images / (part + ".img")
        require(image.is_file() and image.resolve() == image, "Not a regular partition " + part)
        size = image.stat().st_size
        with image.open("rb") as f:
            head = f.read(2048)
            require(len(head) == 2048, "Truncated image " + part)
            f.seek(-64, 2)
            image_header(part, size, head, f.read(4))
        result[part] = {"size": size, "sha256": digest(image)}
    require(sum(result[k]["size"] for k in LOGICAL) <= GROUP_BYTES,
            "Images exceed the dynamic partition group capacity")
    return result


def verify_avb(android, images, keys, firmware, fingerprint):
    """Use the local OEM pvmfw input, but never put it in the output directory."""
    require(digest(firmware) == bundle.factory_index()[bundle.FIRMWARE], "Untrusted firmware input")
    require(not (images / "pvmfw.img").exists(), "Firmware must not be included in the ROM")
    with tempfile.TemporaryDirectory(dir=android.temp) as directory:
        tmp = Path(directory)
        for part in PARTITIONS:
            source = images / (part + ".img")
            require(source.is_file() and source.resolve() == source, "Not a regular partition " + part)
            (tmp / source.name).symlink_to(source)
        (tmp / "pvmfw.img").symlink_to(firmware)
        args = []
        for part, slot in CHAINS.items():
            android.run("avbtool", "extract_public_key", "--key", keys / f"avb-{part}.pub",
                        "--output", part + ".avbpubkey", cwd=tmp)
            args += ["--expected_chain_partition", f"{part}:{slot}:{part}.avbpubkey"]
        indices, verified = {}, []
        for part in identity.AVB:
            img = part + ".img"
            info = android.run("avbtool", "info_image", "--image", img, cwd=tmp)
            indices[part] = descriptor_policy(part, info, fingerprint)
            output = android.run("avbtool", "verify_image", "--image", img,
                                 "--key", keys / f"avb-{part}.pub",
                                 *(args if part == "vbmeta" else []), cwd=tmp)
            checked = re.findall(r"^(\w+): Successfully verified sha256 hash(?:tree)? of ", output, re.M)
            require(sorted(checked) == sorted(COVER[part]), "Incomplete AVB verification for " + part)
            verified += checked
        require(sorted(verified) == sorted((PARTITIONS - {"vbmeta", "vbmeta_system"}) | {"pvmfw"}),
                "Incomplete partition coverage")
        return indices


def certificate(data):
    return hashlib.sha256(ssl.PEM_cert_to_DER_cert(data.decode())).hexdigest()


def check_ota(z, keys):
    cert = certificate((keys / "releasekey.x509.pem").read_bytes())
    expected = {"SYSTEM/etc/security/otacerts.zip", "RECOVERY/RAMDISK/system/etc/security/otacerts.zip"}
    found = {n for n in z.namelist() if n.endswith("/otacerts.zip")}
    require(expected == found, "Unexpected OTA trust stores")
    for name in found:
        with zipfile.ZipFile(io.BytesIO(z.read(name))) as anchors:
            require(len(anchors.namelist()) == 1 and certificate(anchors.read(anchors.namelist()[0])) == cert,
                    "Unexpected OTA certificate in " + name)
    return cert


# The recovery build concatenates the vendor defaults and the product or
# system_ext overrides. These three settings do not define a trust boundary.
MERGED_DEFAULTS = frozenset({"ro.config.notification_sound", "ro.config.alarm_alert",
                             "ro.surface_flinger.set_touch_timer_ms"})


def properties(blob, *, recovery_sources=None):
    result = {}
    merged = {}
    for line in blob.decode().splitlines():
        if not line.startswith(("ro.", "persist.")) or "=" not in line:
            continue
        name, value = line.split("=", 1)
        if recovery_sources is not None and name in MERGED_DEFAULTS:
            merged.setdefault(name, set()).add(value)
            continue
        require(result.setdefault(name, value) == value, "Ambiguous property " + name)
    if recovery_sources is not None:
        require(merged == recovery_sources, "Recovery defaults disagree with partition properties")
    return result


POLICIES = ("ODM/etc/selinux/precompiled_sepolicy", "RECOVERY/RAMDISK/sepolicy")


def check_policy(android, source):
    """Inspect the actual binary policies, including inherited userdebug rules."""
    with tempfile.TemporaryDirectory(dir=android.temp) as folder:
        for name in POLICIES:
            if isinstance(source, zipfile.ZipFile):
                item = source.getinfo(name)
                require(0 < item.file_size <= 16 << 20, "Unexpected policy size " + name)
                policy = Path(folder) / Path(name).name
                policy.write_bytes(source.read(item))
            else:
                policy = source / name
                require(policy.is_file() and policy.resolve() == policy, "Missing policy " + name)
            domains = android.run("sepolicy-analyze", policy, "permissive").split()
            require(domains in ([], ["su"]), f"Unexpected permissive domain in {name}: {domains}")


def check_metadata(z, keys, fp, offline):
    members = z.namelist()
    require(len(members) == len(set(members)), "Duplicate signed ZIP entries")
    require(z.read("PRODUCT/etc/build-manifest.xml") ==
            (bundle.REPO / "manifests/default.xml").read_bytes(),
            "Product must carry the public source manifest from this checkout")
    require(sorted(z.read("META/ab_partitions.txt").decode().split()) == sorted(PARTITIONS),
            "Wrong A/B partition map")
    misc = dict(line.split("=", 1) for line in z.read("META/misc_info.txt").decode().splitlines()
                if line and not line.startswith("#") and "=" in line)
    require(misc.get("ota_override_device") == "TB522FU" and
            all(misc.get(k) == "true" for k in ("avb_enable", "virtual_ab", "ab_update",
                                                "use_dynamic_partitions")), "Unsupported partition layout")
    require(not misc.get("extra_recovery_keys") and not misc.get("extra_ota_keys") and
            not z.read("META/otakeys.txt").strip(), "Unexpected OTA key")
    cert = check_ota(z, keys)
    props = {}
    defaults = {}
    tags = {}
    for name in members:
        file = Path(name).name
        require(not file.startswith(("mojito-dev-watchdog", "mojito-wireless-adb")) and
                not file.endswith((".pk8", ".p12", ".pfx", ".jks")) and
                file not in ("keybox.xml", "authorized_keys", "pvmfw.img", "Phonesky.apk",
                             "PrebuiltGmsCore.apk", "GoogleServicesFramework.apk",
                             "com.google.android.gmssystem.prodvic.apex"), "Unexpected file " + name)
        if file == "adb_keys":
            require(name in {"RECOVERY/RAMDISK/adb_keys", "ROOT/adb_keys"} and
                    stat.S_ISLNK(z.getinfo(name).external_attr >> 16) and
                    z.read(name) == b"/product/etc/security/adb_keys", "Pre-trusted debug host")
        if name.endswith("/build.prop"):
            values = properties(z.read(name))
            for k, v in values.items():
                if k in MERGED_DEFAULTS:
                    defaults.setdefault(k, set()).add(v)
                else:
                    require(props.setdefault(k, v) == v, "Conflicting partition property " + k)
                if k.endswith(".build.tags"):
                    require(v == "release-keys", "Test tag on " + name)
                    tags[k] = v
                if k.endswith(".build.fingerprint"):
                    require(v == fp, "Mixed Android builds in " + name)
    require(len(tags) >= 7, "Insufficient Android partition properties")
    for k, v in {"ro.product.system.device": "TB522FU", "ro.build.version.sdk": str(SDK),
                 "ro.build.version.codename": "REL", "ro.debuggable": "1", "ro.adb.secure": "1",
                 "persist.mojito.desktop.adb_migrated": "0"}.items():
        require(props.get(k) == v, "Wrong system setting " + k)
    recovery = properties(z.read("RECOVERY/RAMDISK/prop.default"), recovery_sources=defaults)
    require(recovery.get("ro.adb.secure") == "1", "Recovery must require debug authorization")
    require(recovery.get("ro.build.fingerprint") == recovery.get("ro.system.build.fingerprint") == fp,
            "Recovery version is inconsistent")
    rc = z.read("SYSTEM_EXT/etc/init/init.mojito.beta.rc").decode()
    for key in ("persist.sys.usb.config none", "persist.adb.tls_server.enable 0",
                "persist.adb.tcp.port -1", "service.adb.tcp.port -1"):
        require("setprop " + key + "\n" in rc, "Missing first-run debug policy")
    payload = "SYSTEM_EXT/share/mojito-linux/root_part.zst"
    with z.open(payload) as stream:
        require(hashlib.file_digest(stream, "sha256").hexdigest() == offline and
                z.read(payload + ".sha256").decode() == offline + "\n",
                "Different offline Linux payload")
    return {"ota_certificate": cert, "offline_sha256": offline, "build_tags": len(tags)}


def signer_digests(output):
    """Resolve the certificate for Android 17 in apksigner rotation reports."""
    result = set()
    for line in output.splitlines():
        if "certificate SHA-256 digest:" not in line or line.startswith("Source Stamp Signer:"):
            continue
        match = re.fullmatch(
            r"(?:V(?:1|2|3\.0|3\.1) )?Signer(?: #\d+)?: "
            r"(?:\(minSdkVersion=(\d+)( \(dev release=true\))?, maxSdkVersion=(\d+)\) )?"
            r"certificate SHA-256 digest: ([a-fA-F0-9]{64})", line)
        require(match, "Unrecognized apksigner report")
        if match[1] and not int(match[1]) + int(bool(match[2])) <= SDK <= int(match[3]):
            continue
        result.add(match[4].lower())
    require(result, "No valid Android 17 signing certificate")
    return result


def apk(android, package, expected, sidecar=None):
    args = ["verify", "--print-certs", "--min-sdk-version", str(SDK), "--max-sdk-version", str(SDK)]
    if sidecar:
        args += ["--verbose", "--v4-signature-file", sidecar]
    report = android.run("apksigner", *args, package, cwd=package.parent)
    if sidecar:
        require("Verified using v4 scheme (APK Signature Scheme v4): true" in report.splitlines(),
                "Invalid APK v4 signature for " + package.name)
    actual = signer_digests(report)
    require(expected is None or actual == {expected}, "Wrong signer for " + package.name)
    return sorted(actual)


def _unpack(z, name, path):
    with z.open(name) as f, path.open("xb") as out:
        shutil.copyfileobj(f, out, 1 << 20)


def _check_one(android, z, name, plan, keys, certs, pins, sidecars):
    with tempfile.TemporaryDirectory(dir=android.temp) as directory:
        folder = Path(directory)
        package = folder / Path(name).name
        _unpack(z, name, package)
        if package.suffix == ".gz":
            expanded = package.with_suffix("")
            with gzip.open(package) as src, expanded.open("xb") as dest:
                shutil.copyfileobj(src, dest, 1 << 20)
            package = expanded
        apex = package.suffix in (".apex", ".capex")
        policy = (plan["apex"][package.stem + ".apex"] if apex else plan["packages"][package.name])
        pinned = policy == PRESIGNED
        require(pinned == (name in pins), "Inconsistent pre-signed policy on " + name)
        if pinned:
            require(digest(folder / Path(name).name) == pins[name], "Modified pre-signed package " + name)
        signer = None if pinned else certs[policy["container"] if apex else policy]
        side = None
        if name in sidecars:
            side = folder / (package.name + ".idsig")
            _unpack(z, name + ".idsig", side)
        result = {name: apk(android, package, signer, side)}
        if not apex:
            return result
        outer = None
        if package.suffix == ".capex":
            inner = folder / "inner.apex"
            with zipfile.ZipFile(package) as capex:
                _unpack(capex, "original_apex", inner)
                outer = capex.read("apex_pubkey")
            require(apk(android, inner, signer) == result[name], "Inconsistent CAPEX signatures")
            package = inner
        payload = folder / "apex_payload.img"
        with zipfile.ZipFile(package) as archive:
            _unpack(archive, payload.name, payload)
            embedded = archive.read("apex_pubkey")
        require(outer is None or embedded == outer, "Different CAPEX public keys")
        extra = []
        if not pinned:
            key = keys / (policy["payload"] + ".pub")
            android.run("avbtool", "extract_public_key", "--key", key, "--output", "expected.avbpubkey",
                        cwd=folder)
            require((folder / "expected.avbpubkey").read_bytes() == embedded, "Unexpected APEX key " + name)
            extra = ["--key", key]
        android.run("avbtool", "verify_image", "--image", payload, *extra, cwd=folder)
        root = folder / "content"
        android.run("deapexer", "--debugfs_path", android.host / "bin/debugfs_static",
                    "--fsckerofs_path", android.host / "bin/fsck.erofs", "extract", package, root,
                    cwd=folder)
        for app in root.rglob("*.apk"):
            require(app.resolve() == app and app.is_file(), "Unexpected inner APK")
            expected = None if pinned else certs[plan["packages"][app.name]]
            result[name + "!" + app.relative_to(root).as_posix()] = apk(android, app, expected)
        return result


def packages(android, z, plan, keys, pins):
    subjects = sorted(n for n in z.namelist() if n.endswith((".apk", ".apk.gz", ".apex", ".capex")))
    sidecars = {n.removesuffix(".idsig") for n in z.namelist() if n.endswith(".idsig")}
    require(set(MANIFESTS.values()) <= sidecars <= set(subjects), "Missing or extra detached signature")
    require(set(pins) <= set(subjects), "Missing pre-signed package")
    certs = {k: certificate((keys / (k + ".x509.pem")).read_bytes()) for k in plan["certs"]}
    require(len(certs) == len(set(certs.values())), "Certificate reuse across distinct roles")
    checks = {}
    with ThreadPoolExecutor(max_workers=3) as pool:
        jobs = [pool.submit(_check_one, android, z, name, plan, keys, certs, pins, sidecars)
                for name in subjects]
        errors = []
        for name, job in zip(subjects, jobs):
            try:
                checks.update(job.result())
            except Exception as e:
                errors.append(f"{name}: {e}")
        require(not errors, "\n".join(errors))
    external = {Path(n).name.removesuffix(".gz") for n in subjects if n.endswith((".apk", ".apk.gz"))}
    nested = {Path(n).name for n in checks if "!" in n and n.split("!", 1)[0] not in pins}
    apex = [Path(n).stem + ".apex" for n in subjects if n.endswith((".apex", ".capex"))]
    require(sorted(apex) == sorted(plan["apex"]) and sorted(nested) == sorted(plan["embedded"])
            and set(plan["packages"]) == external | nested, "Incomplete signed package coverage")
    return checks


def fsverity(android, z):
    """Recalculate metadata after signing. No link found in an Android ZIP is followed."""
    suffix = ".fsv_meta"
    all_names = set(z.namelist())
    files = {n.removesuffix(suffix) for n in all_names if n.endswith(suffix)}
    require(all(n in all_names and n.split("/")[0] in MANIFESTS and n not in MANIFESTS.values()
                for n in files), "Invalid fs-verity coverage")
    counts = {}
    with tempfile.TemporaryDirectory(dir=android.temp) as d:
        base = Path(d)
        tool = android.host / "bin/fsverity"
        for volume, apk_path in MANIFESTS.items():
            staged = {}
            aliases = {}
            entries = sorted(n for n in files if n.startswith(volume + "/"))
            require(entries and apk_path in all_names, "Missing fs-verity manifest " + volume)
            for name in entries:
                bundle.safe_relative(name)
                path = base / volume.lower() / name.split("/", 1)[1]
                path.parent.mkdir(parents=True, exist_ok=True)
                side = name + suffix
                staged[name] = path
                kinds = [stat.S_IFMT(z.getinfo(n).external_attr >> 16) for n in (name, side)]
                if kinds == [stat.S_IFLNK] * 2:
                    dest = z.read(name).decode()
                    member = os.path.normpath(os.path.join(os.path.dirname(name), dest))
                    require(not os.path.isabs(dest) and member in files and member.startswith(volume + "/")
                            and z.read(side).decode() == dest + suffix, "Unpaired fs-verity link")
                    aliases[name] = member
                    continue
                require(all(k in (0, stat.S_IFREG) for k in kinds), "Unexpected fs-verity input")
                _unpack(z, name, path)
                expected = base / "expected.fsv_meta"
                android.run("fsverity_metadata_generator", "--fsverity-path", tool, "--signature",
                            "none", "--hash-alg", "sha256", "--output", expected, path, cwd=base)
                require(z.read(side) == expected.read_bytes(), "Stale fs-verity sidecar " + name)
                expected.unlink()
            for alias, dest in aliases.items():
                require(dest not in aliases, "Nested fs-verity alias")
                os.link(staged[dest], staged[alias])
            proto = base / (volume + ".pb")
            android.run("fsverity_manifest_generator", "--base-dir", base, "--fsverity-path", tool,
                        "--output", proto, *staged.values(), cwd=base)
            with zipfile.ZipFile(io.BytesIO(z.read(apk_path))) as package:
                asset = "assets/build_manifest.pb"
                require(package.namelist().count(asset) == 1 and package.read(asset) == proto.read_bytes(),
                        "Incorrect signed fs-verity metadata " + apk_path)
            counts[volume] = len(staged)
    return counts


def verify_signed(android, path, keys, plan, pins, offline, local, images, log):
    fingerprint = runtime.fingerprint(path)
    print("Checking signed target-files, trust stores and VINTF", flush=True)
    android.vintf(path, log)
    with zipfile.ZipFile(path) as z:
        check_policy(android, z)
        result = check_metadata(z, keys, fingerprint, offline)
        print("Checking APK, APEX and embedded package signatures", flush=True)
        result["signers"] = packages(android, z, plan, keys, pins)
        print("Checking fs-verity sidecars and signed manifests", flush=True)
        result["fsverity"] = fsverity(android, z)
    runtime.signed_images(path, images)
    expand_logical(android, images)
    print("Checking 14 partition images and CN factory descriptor", flush=True)
    result.update(fingerprint=fingerprint, images=image_info(images),
                  rollback=verify_avb(android, images, keys, local / bundle.FIRMWARE, fingerprint))
    return result
