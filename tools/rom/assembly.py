# SPDX-License-Identifier: Apache-2.0
"""ROM assembly is intentionally offline. None of these functions access a device."""
from pathlib import Path
import os
import re
import shutil
import stat
import tempfile
import zipfile

import bundle
import identity
import runtime
import signatures
import verify
from identity import require, canonical, digest, unique_json, PRESIGNED


def object_hash(recipe, name):
    match, = (r for r in recipe["files"] if r["path"] == name)
    return match["sha256"]


def guest(recipe):
    return object_hash(recipe, "SYSTEM_EXT/share/mojito-linux/root_part.zst")


def pinned(recipe, plan):
    result = {}
    for entry in recipe["files"]:
        path = Path(entry["path"])
        file = path.name.removesuffix(".gz")
        if file.endswith(".apk"):
            policy = plan["packages"][file]
        elif file.endswith((".apex", ".capex")):
            policy = plan["apex"][path.stem + ".apex"]
        else:
            continue
        if policy == PRESIGNED:
            result[entry["path"]] = entry["sha256"]
    return result


def public_keys(keys):
    result = {n: digest(keys / f"avb-{n}.pub") for n in identity.AVB}
    for role in ("platform", "releasekey"):
        result[role] = verify.certificate((keys / (role + ".x509.pem")).read_bytes())
    return result


def result_record(mode, verification, keys, plan):
    return {
        "schema": 1, "device": "TB522FU", "base": bundle.RELEASE, "mode": mode,
        "fingerprint": verification["fingerprint"], "images": verification["images"],
        "rollback": verification["rollback"], "keys": public_keys(keys),
        "android_signers_sha256": identity.hash_bytes(canonical(verification["signers"])),
        "signing_roles": {k: digest(keys / (k + suffix)) for group, suffix in
                          (("certs", ".x509.pem"), ("raw", ".pub")) for k in plan[group]},
        "offline_sha256": verification["offline_sha256"],
    }


def compare(previous, current):
    """Check key continuity and rollback indices. No compatibility promise for arbitrary Android data."""
    for record in (previous, current):
        require(record["device"] == "TB522FU" and record["schema"] == 1, "Wrong receipt format")
        require(set(record["images"]) == set(bundle.PARTITIONS), "Wrong partition set")
        require(set(record["rollback"]) == set(identity.AVB), "Missing rollback index")
        require(set(record["keys"]) == set(identity.AVB) | {"platform", "releasekey"},
                "Missing identity pins")
        require(all(type(index) is int and 0 <= index < 2**64 for index in record["rollback"].values()),
                "Bad rollback indices")
        roles = record["signing_roles"]
        require(set(identity.PLATFORM) | {"avb-" + n for n in identity.AVB} <= set(roles),
                "Incomplete signing roles")
        require(all(roles["avb-" + n] == record["keys"][n] for n in identity.AVB),
                "Conflicting AVB pins")
        require(all(bundle.SHA.fullmatch(s) for s in
                    (*record["keys"].values(), *roles.values(), record["android_signers_sha256"],
                     record["offline_sha256"])), "Bad public digest")
        require(all(type(i["size"]) is int and 0 < i["size"] < 32 << 30 and
                    bundle.SHA.fullmatch(i["sha256"]) for i in record["images"].values()),
                "Invalid partition metadata")
        require(record["mode"] in ("self", "project"), "Unsupported signing mode")
        require(re.fullmatch(r"Lenovo/lineage_mojito/mojito:17/[A-Z0-9.]+/[0-9]{10}:userdebug/release-keys",
                             record["fingerprint"]), "Unexpected build fingerprint")
    require(previous["mode"] == current["mode"] and previous["keys"] == current["keys"],
            "Incompatible signing identity. Do not perform an in-place upgrade.")
    for role, pin in previous["signing_roles"].items():
        require(current["signing_roles"].get(role) == pin, "Signing role changed: " + role)
    for name, slot in previous["rollback"].items():
        require(current["rollback"][name] >= slot, "Rollback protection would reject " + name)
    old = int(previous["fingerprint"].split("/")[-2].split(":")[0])
    new = int(current["fingerprint"].split("/")[-2].split(":")[0])
    require(new >= old, "A downgrade is not an upgrade")
    if new == old:
        require(current["fingerprint"] == previous["fingerprint"] and
                current["android_signers_sha256"] == previous["android_signers_sha256"] and
                current["offline_sha256"] == previous["offline_sha256"] and
                current["rollback"] == previous["rollback"] and
                current["signing_roles"] == previous["signing_roles"] and
                current["images"] == previous["images"],
                "Build identifier reused by different contents")
    return "same-build" if new == old else "same-key-upgrade"


def project(android, root, local):
    print("Verifying the locally extracted factory files and assembling the signed tree", flush=True)
    recipe = bundle.Recipe(root, local, "project")
    tree = android.work / "signed-tree"
    responses = root / "responses"
    public = root / "public"
    service = signatures.ApkService(android.host, android.env, android.work, responses / "apk")
    recipe.project(tree, service)
    verify.check_policy(android, tree)
    require(runtime.fingerprint(tree) == recipe.data["receipt"]["fingerprint"], "Wrong release build")
    firmware = android.work / runtime.DESCRIPTOR
    shutil.copyfile(recipe.local / bundle.FIRMWARE, firmware)
    require(digest(firmware) == recipe.factory[bundle.FIRMWARE], "Wrong CN firmware descriptor")
    helper = android.work / "avb-response.py"
    shutil.copyfile(signatures.TOOLS / helper.name, helper)
    helper.chmod(0o700)
    misc = tree / "META/misc_info.txt"
    misc.write_text(signatures.configure(misc.read_text(), responses / "avb", firmware, helper))
    receipt = recipe.data["receipt"]
    require(receipt["mode"] == "project" and receipt["keys"] == public_keys(public),
            "Wrong release signing identity")
    require(guest(recipe.data) == receipt["offline_sha256"], "Unexpected guest")
    log = android.work / "project.log"
    print("Checking VINTF and rebuilding the partition filesystems", flush=True)
    android.vintf(tree, log)
    android.rebuild(tree, log)
    images = tree / "IMAGES"
    verify.expand_logical(android, images)
    print("Comparing every partition to the project release and checking AVB", flush=True)
    require(verify.image_info(images) == receipt["images"], "Different image content or length")
    require(verify.verify_avb(android, images, public, firmware, receipt["fingerprint"]) == receipt["rollback"],
            "Unexpected project rollback indices")
    return images, receipt


def personal(android, root, local, name, create=False):
    print("Verifying factory inputs and preparing unsigned Android target files", flush=True)
    recipe = bundle.Recipe(root, local, "self")
    plan = unique_json((root / "keyplan.json").read_bytes())
    unsigned = android.work / "input.zip"
    recipe.unsigned(unsigned)
    return sign(android, unsigned, plan, local, name, create, pinned(recipe.data, plan),
                guest(recipe.data))


def sign(android, unsigned, plan, local, name, create, pins, offline):
    if create:
        print("Generating a new local signing identity. Keep the entire identity directory safe.",
              flush=True)
        identity.create(name, plan)
    keys = identity.check(name, plan)
    log = android.work / "self.log"
    output = android.work / "signed-target-files.zip"
    print("Signing with your own keys. This may take several minutes.", flush=True)
    android.sign(unsigned, output, plan, keys, local / bundle.FIRMWARE, log)
    images = android.work / "personal-images"
    checks = verify.verify_signed(android, output, keys, plan, pins, offline, local, images, log)
    return images, result_record("self", checks, keys, plan)


def export(images, receipt, destination, previous=None):
    if previous:
        print("Continuity:", compare(unique_json(previous.read_bytes()), receipt), flush=True)
    require(not destination.exists() and not destination.is_symlink(), "Use a new output directory")
    with tempfile.TemporaryDirectory(dir=destination.parent, prefix=".mojito-export-") as d:
        staged = Path(d) / "output"
        staged.mkdir()
        sums = []
        for n, item in sorted(receipt["images"].items()):
            src = images / (n + ".img")
            path = staged / src.name
            try:
                os.link(src, path)
            except OSError:
                shutil.copyfile(src, path)
            require(digest(path) == item["sha256"], "Image changed while exporting " + n)
            sums.append(item["sha256"] + "  " + path.name + "\n")
        (staged / "receipt.json").write_bytes(canonical(receipt))
        (staged / "SHA256SUMS").write_text("".join(sums))
        (staged / "LOCAL-ONLY.txt").write_text(
            "TB522FU CN preview. Includes locally extracted vendor files. Do not redistribute.\n"
            "The receipt does not authorize an upgrade. Read the host installation guide first.\n")
        require(not destination.exists() and not destination.is_symlink(), "Output appeared during build")
        staged.rename(destination)
    print("Verified 14 local images in", destination, flush=True)


def check_release(record, offline):
    require(record["base"] == bundle.RELEASE, "Use the matching release checkout for verification")
    require(record["offline_sha256"] == offline, "Workstation digest differs from the selected build")


def check_output(android, root, local, output, mode, name, *, expected_guest):
    for item in ("receipt.json", "SHA256SUMS"):
        path = output / item
        require(path.is_file() and path.resolve() == path and path.stat().st_size <= 2 << 20,
                "Unsafe local result metadata " + item)
    record = unique_json((output / "receipt.json").read_bytes())
    require(mode == record["mode"] and set(p.name for p in output.glob("*.img")) ==
            {n + ".img" for n in bundle.PARTITIONS}, "Wrong output or unexpected images")
    compare(record, record)
    check_release(record, expected_guest)
    if mode == "project":
        expected = unique_json((root / "project.json").read_bytes())["receipt"]
        require(record == expected, "Not the published project build")
        keys = root / "public"
    else:
        plan = unique_json((root / "keyplan.json").read_bytes())
        keys = identity.check(name, plan)
        require(record["signing_roles"] == {k: digest(keys / (k + ext))
                for group, ext in (("certs", ".x509.pem"), ("raw", ".pub")) for k in plan[group]},
                "Unexpected signing role")
    require(record["keys"] == public_keys(keys), "Signing identity changed")
    require(verify.image_info(output) == record["images"], "Changed image file")
    sums = "".join(row["sha256"] + "  " + n + ".img\n" for n, row in sorted(record["images"].items()))
    require((output / "SHA256SUMS").read_bytes() == sums.encode(), "Changed local checksums")
    require(verify.verify_avb(android, output, keys, local / bundle.FIRMWARE,
                              record["fingerprint"]) == record["rollback"], "Unexpected AVB metadata")
    print("Verified local image set and signed partitions", flush=True)
