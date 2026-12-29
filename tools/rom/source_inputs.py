# SPDX-License-Identifier: Apache-2.0
"""Populate a prepared repo checkout without ever copying AOSP or ROM key directories."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle
import catalog
import delivery
import identity
from identity import digest, require


def builds():
    data = identity.unique_json((bundle.REPO / "manifests/build-inputs.json").read_bytes())
    permitted = ("vendor/mojito/workstation/prebuilt/", "vendor/mojito/workstation/offline/kwin-pair/",
                 "vendor/mojito/workstation/offline/qt-quick/")
    modules = {"device/lenovo/mojito-kernel/Image-pidns",
               "device/lenovo/mojito-kernel/vendor_dlkm/mojito_video_busy.ko"}
    require(len(data) == 42 and modules <= set(data), "Bad build input list")
    for name in data:
        bundle.safe_relative(name)
        require(name in modules or name.startswith(permitted), "Unexpected build path " + name)
    return data


def pack(checkout, output, epoch):
    files = {}
    for name, sha in builds().items():
        src = checkout / name
        require(src.resolve() == src and digest(src) == sha, "Wrong build component " + name)
        files[name] = src
    delivery.archive(files, output, epoch)


def copy(source, dest, sha):
    require(source.resolve() == source and source.is_file() and digest(source) == sha, "Bad source " + str(source))
    require(not dest.is_symlink() and dest.resolve() == dest, "Unsafe destination " + str(dest))
    if dest.exists():
        require(dest.is_file() and digest(dest) == sha, "Refusing to overwrite changed file " + str(dest))
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    with dest.open("xb") as out, source.open("rb") as inp:
        shutil.copyfileobj(inp, out, 1 << 20)
    dest.chmod(0o755 if source.stat().st_mode & 0o111 else 0o644)
    require(digest(dest) == sha, "Failed to copy " + str(dest))


def install(checkout, cache, local, header_cache, offline):
    require((checkout / "device/lenovo/mojito/lineage_mojito.mk").is_file() and
            (checkout / "vendor/mojito/workstation/workstation.mk").is_file(),
            "Apply the source overlay before installing build inputs")
    local = bundle.verify_factory(local)
    data = catalog.load(cache)
    with tempfile.TemporaryDirectory(dir=checkout.parent, prefix=".source-input-") as temp:
        work = Path(temp)
        catalog.unpack(cache, data["components"]["build-inputs"], work)
        expected = builds()
        require({p.relative_to(work).as_posix() for p in work.rglob("*") if p.is_file()} == set(expected),
                "Unexpected contents in build inputs")
        guest = work / "root_part.zst"
        desc = data["components"]["guest"]
        catalog.join(cache, desc, guest)
        checksum = work / "root_part.zst.sha256"
        checksum.write_text(desc["sha256"] + "\n")
        archive = work / "kernel-uapi-headers.tar.gz"
        subprocess.run([sys.executable, "-IB", bundle.REPO / "kernel/tools/prepare-uapi", checkout,
                        "--cache", header_cache, "--output", archive, *(["--offline"] if offline else [])],
                       check=True)
        for name, sha in bundle.factory_index().items():
            if name != bundle.FIRMWARE:
                require(name.startswith((bundle.KERNEL, bundle.VENDOR)), "Wrong OEM input category")
                copy(local / name, checkout / name, sha)
        for name, sha in expected.items():
            copy(work / name, checkout / name, sha)
        folder = checkout / "vendor/mojito/workstation/offline"
        for name in (guest.name, checksum.name):
            copy(work / name, folder / name, digest(work / name))
        copy(archive, checkout / bundle.KERNEL / archive.name, digest(archive))
    print("Prepared kernel, workstation, CN vendor and module inputs")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--checkout", required=True, type=Path)
    p.add_argument("--pack", type=Path, metavar="OUTPUT")
    p.add_argument("--epoch", type=int)
    args = p.parse_args()
    if not args.pack or not args.epoch:
        p.error("Use --pack OUTPUT --epoch EPOCH, or run mojito prepare-build")
    pack(args.checkout.resolve(strict=True), args.pack, args.epoch)
