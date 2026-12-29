#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export locked kernel, Android guest and Debian sources without exporting local work trees."""
import argparse
from pathlib import Path
import posixpath
import subprocess
import sys
import tarfile
from urllib.parse import urlsplit

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle
import delivery
from identity import digest, require, unique_json

COMMON = "5d4cdf2ffe450963010006be4b2f07e51702995b"
EXCLUDED = "tools/testing/selftests/sgx/sign_key.pem"
AVF = unique_json((bundle.REPO / "manifests/avf-sources.json").read_bytes())


def verify_avf(top):
    require(set(AVF) == {"avf-kernel", "avf-kdump", "avf-uboot"}, "Missing guest source records")
    for name, row in AVF.items():
        path = top / bundle.safe_relative(row["input"])
        require(path.resolve() == path and path.is_file() and digest(path) == row["sha256"],
                "Changed Android guest component " + name)
        version = ("g" + row["revision"][:12] + "-ab" + row["build"]).encode()
        require(version in path.read_bytes(), "Unexpected Android guest build " + name)


def debian_paths(base, records):
    result = {}
    for src in records:
        for obj in src["files"]:
            url = urlsplit(obj["url"])
            name = bundle.safe_relative(url.path.removeprefix("/"))
            require(url.scheme == "https" and url.netloc == "deb.debian.org" and not url.query
                    and not url.fragment and name.startswith(("debian/pool/main/",
                                                             "debian-security/pool/updates/main/")),
                    "Unexpected Debian source location")
            p = base / name
            require(p.resolve(strict=True) == p and p.is_file() and p.stat().st_size == obj["size"]
                    and digest(p) == obj["sha256"], "Source package verification failed " + name)
            result[name] = p
    require(result, "Empty Debian source input")
    return result


def pinned(base, expected):
    require(base.resolve(strict=True) == base, "Use a direct Git checkout")
    git = ["git", "-C", base, "-c", "core.hooksPath=/dev/null"]
    revision = subprocess.check_output([*git, "rev-parse", expected + "^{commit}"], text=True).strip()
    require(revision == expected, "Missing pinned upstream commit")
    return git


def guest_tree(folder, kind, out):
    # Keep sibling projects together. For instance, U-Boot uses links to
    # libxbc and libfdt in two separate AOSP Git projects.
    spec = AVF[kind]
    with tarfile.open(fileobj=out, mode="w|", bufsize=2 << 20) as dest:
        for directory, details in {kind: spec, **spec["dependencies"]}.items():
            base = folder if directory == kind else folder.parent / bundle.safe_relative(directory)
            rev = details["revision"]
            git = pinned(base, rev)
            path = bundle.safe_relative(details["path"])
            if directory == kind:
                description = subprocess.check_output([*git, "show", rev + ":BUILD.bazel"])
                name = spec["target"].split(":")[1]
                require(('name = "' + name + '"').encode() in description, "Missing guest build rule")
            include = "libxbc" if path == "bootable/libbootloader" else "."
            exclude = ["*.key", "*.pem", "*.pk8", "*.p12", "*.jks", "*.pfx"]
            if path == "build/kernel":
                # These links require a separate toolchain checkout.
                exclude.extend(["build-tools/sysroot",
                                "build-tools/kleaf_internal_do_not_use_path/linux-x86/cxx_extractor"])
            prefix = kind + "/" + path + "/"
            command = [*git, "archive", "--format=tar", "--prefix=" + prefix, rev, "--", include,
                       *(":(exclude)" + item for item in exclude)]
            with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
                with tarfile.open(fileobj=process.stdout, mode="r|", bufsize=2 << 20) as src:
                    for item in src:
                        if item.isdir():
                            continue
                        require(item.name.startswith(prefix) and item.name == posixpath.normpath(item.name)
                                and (item.issym() or item.isfile()), "Unexpected source entry")
                        if item.issym():
                            resolved = posixpath.normpath(posixpath.join(posixpath.dirname(item.name),
                                                                        item.linkname))
                            require(resolved.startswith(kind + "/"), "External source link " + item.name)
                            dest.addfile(item)
                        else:
                            with src.extractfile(item) as content:
                                dest.addfile(item, content)
                while process.stdout.read(65536):
                    pass
                require(process.wait() == 0, "Could not read " + directory)


def kernel(base, target, kind="kernel"):
    with target.open("xb") as dest, subprocess.Popen(
            ["zstd", "-q", "-T2", "-6", "--check", "-c"], stdin=subprocess.PIPE, stdout=dest) as z:
        try:
            if kind in AVF:
                guest_tree(base, kind, z.stdin)
            else:
                subprocess.run([*pinned(base, COMMON), "archive", "--format=tar", "--prefix=common/",
                                COMMON, "--", ".", ":(exclude)" + EXCLUDED], stdout=z.stdin, check=True)
        finally:
            z.stdin.close()
        require(z.wait() == 0, "Kernel compression failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("debian", "kernel", *AVF))
    parser.add_argument("--from", dest="source", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--epoch", type=int, default=1798520179)
    args = parser.parse_args()
    base = args.source.resolve(strict=True)
    output = args.out.resolve()
    require(not args.out.is_symlink() and not output.is_relative_to(bundle.REPO)
            and not output.is_relative_to(base), "Use a separate new archive location")
    if args.kind != "debian":
        kernel(base, output, args.kind)
    else:
        data = unique_json((bundle.REPO / "workstation/locks/debian-sources.json").read_bytes())
        files = debian_paths(base, data)
        delivery.archive(files, output, args.epoch)
        print(len(files), "Debian source files")
    print(digest(output), output.name)


if __name__ == "__main__":
    main()
