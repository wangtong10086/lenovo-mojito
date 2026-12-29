#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Mojito Community. All assembly, signature checks and comparisons run offline."""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import assembly
import bundle
import catalog
import identity
import runtime
import source_inputs
from identity import require, unique_json

sys.path.insert(0, str(bundle.REPO / "extract"))
import factory

DEFAULT = Path.home() / ".cache/mojito-community" / bundle.RELEASE


def path(text):
    result = Path(text).expanduser()
    require(not result.is_symlink(), "Use a directory or file directly, not through a symlink")
    return result.resolve()


def external(p):
    require(not p.is_relative_to(bundle.REPO), "Use a private folder outside the repository")
    return p


def linux_dir(folder):
    external(folder).mkdir(mode=0o700, exist_ok=True, parents=True)
    runtime.linux_path(folder)
    require(folder.is_dir() and not str(folder).startswith(("/mnt/c/", "/mnt/d/")),
            "Use Linux storage (such as your WSL home directory)")
    return folder


def doctor():
    require(sys.version_info >= (3, 11) and platform.machine() == "x86_64" and sys.platform == "linux",
            "Use x86-64 Ubuntu with Python 3.11 or newer")
    for name in ("python3", "openssl", "zstd", "lz4", "unzip", "zip", "patchelf", "file"):
        print(name, factory.checked_tool(name))
    print("7-Zip", factory.checked_tool("7zz", "7z"))
    print("debugfs", factory.checked_tool("debugfs", "/usr/sbin/debugfs"))
    require("0.18.0" in subprocess.check_output(["patchelf", "--version"], text=True),
            "Use the Ubuntu 24.04 patchelf 0.18.0 package")
    print("OpenJDK 21", runtime.java_home())
    print("Release", bundle.RELEASE, "  Catalog key SHA-256", identity.digest(catalog.TRUST))
    print("Free in HOME (GiB)", shutil.disk_usage(Path.home()).free >> 30)


def parse_args():
    parser = argparse.ArgumentParser(prog="mojito", description=__doc__)
    commands = parser.add_subparsers(required=True, dest="command")
    commands.add_parser("doctor", help="check local dependencies")
    get = commands.add_parser("download", help="download and authenticate release assets")
    get.add_argument("--profile", choices=catalog.PROFILES, default="project")
    get.add_argument("--list", action="store_true", dest="listing",
                     help="only get and check the signed metadata, then show sizes")
    get.add_argument("--offline", action="store_true", help="check existing files only")
    extract = commands.add_parser("extract", help="extract a private CN factory input directory")
    extract.add_argument("--stock", type=path, required=True)
    extract.add_argument("--out", type=path, required=True)
    extract.add_argument("--password-stdin", action="store_true")
    build = commands.add_parser("prepare-build", help="populate a clean Android source checkout")
    build.add_argument("--checkout", required=True, type=path)
    build.add_argument("--factory", required=True, type=path)
    build.add_argument("--header-cache", type=path, default=DEFAULT / "headers")
    build.add_argument("--offline", action="store_true", help="use previously cached audio headers")
    sign = commands.add_parser("sign-build", help="self-sign a trusted, modified Android checkout offline")
    audit = commands.add_parser("verify-build", help="verify a local self-signed build using local tools")
    for action in (sign, audit):
        action.add_argument("--checkout", required=True, type=path)
        action.add_argument("--factory", required=True, type=path)
        action.add_argument("--identity", required=True, help="local personal signing identity")
        action.add_argument("--work-root", type=path, default=DEFAULT / "work")
        action.add_argument("--out", type=path, required=True)
    sign.add_argument("--create", action="store_true", help="create the identity once")
    sign.add_argument("--previous", type=path, help="verified receipt.json of the previous build")
    collect = commands.add_parser("sources", help="join downloaded source parts into local archives")
    collect.add_argument("--out", required=True, type=path)
    collect.add_argument("--with-guest", action="store_true",
                         help="also join the Linux payload previously fetched by the build profile")
    make = commands.add_parser("assemble", help="build 14 local images from the checked download")
    verify = commands.add_parser("verify", help="validate an existing image directory")
    compare = commands.add_parser("compare", help="compare two previously verified identity receipts")
    for name in ("previous", "current"):
        compare.add_argument(name, type=path)
    for action in (get, make, verify, build, collect):
        action.add_argument("--cache", type=path, default=DEFAULT / "downloads")
    for action in (make, verify):
        action.add_argument("--mode", choices=("project", "self"), default="project")
        action.add_argument("--identity", help="local key directory alias, required only for self mode")
        action.add_argument("--work-root", type=path, default=DEFAULT / "work")
        action.add_argument("--out", type=path, required=True, help="private output directory")
    group = make.add_mutually_exclusive_group(required=True)
    group.add_argument("--stock", type=path, help="full original CN Tool.7z archive")
    group.add_argument("--factory", type=path, help="previously extracted folder")
    verify.add_argument("--factory", type=path, required=True)
    make.add_argument("--password-stdin", action="store_true")
    make.add_argument("--previous", type=path, help="previous receipt.json for continuity checks")
    make.add_argument("--create", action="store_true", help="create a new self identity once")
    return parser.parse_args()


def materialize(data, cache, work, mode, *, inspect=False):
    for name in ("host", mode) if inspect else ("host", "common", mode):
        print("Verifying and unpacking", name, flush=True)
        catalog.unpack(cache, data["components"][name], work)
    recipe = unique_json((work / (mode + ".json")).read_bytes())
    bundle.check_recipe(recipe, mode)
    if mode == "project":
        for k in ("images", "fingerprint", "keys", "rollback"):
            require(recipe["receipt"][k] == data["project"][k], "Receipt and signed catalog differ")
    desc = data["components"]["guest"]
    require(assembly.guest(recipe) == desc["sha256"], "Not the signed guest image")
    if not inspect:
        catalog.join(cache, desc, work / "objects" / desc["sha256"])
    return runtime.Android(work, work / "host", work / "top")


def perform(args):
    require((args.mode == "self") == bool(args.identity), "Specify --identity only with --mode self")
    if args.identity:
        store = identity.store_path(args.identity)
        require(not args.out.is_relative_to(store.parent), "Keep images away from the identity store")
    if args.command == "verify":
        require(args.factory is not None, "Specify --factory for verification")
    output = external(args.out)
    inspect = args.command == "verify"
    if not inspect:
        require(not args.create or args.mode == "self", "Use --create only with --mode self")
        if args.mode == "self":
            require(args.create != store.exists(), "Use --create once for a new key name only")
        require(not output.exists(), "Choose a new image directory")
        output.parent.mkdir(parents=True, exist_ok=True)
        require(not args.password_stdin or args.stock, "Use --password-stdin only with --stock")
    cache = external(args.cache).resolve(strict=True)
    data = catalog.load(cache)
    base = linux_dir(args.work_root)
    with tempfile.TemporaryDirectory(dir=base, prefix="run-") as temp:
        work = Path(temp)
        try:
            android = materialize(data, cache, work, args.mode, inspect=inspect)
            if args.factory:
                local = external(args.factory)
            else:
                local = work / "local"
                factory.extract(args.stock, local, args.password_stdin)
            if inspect:
                assembly.check_output(android, work, bundle.verify_factory(local), output, args.mode,
                                      args.identity, expected_guest=data["components"]["guest"]["sha256"])
                return
            if args.mode == "project":
                images, record = assembly.project(android, work, local)
            else:
                images, record = assembly.personal(android, work, local, args.identity, args.create)
            assembly.export(images, record, output, args.previous)
        except Exception:
            for name in ("project.log", "self.log"):
                if (work / name).is_file():
                    with tempfile.NamedTemporaryFile(dir=base, prefix="error-", delete=False) as log:
                        with (work / name).open("rb") as f:
                            shutil.copyfileobj(f, log)
                        print("Private build log (do not publish unredacted):", log.name, file=sys.stderr)
            raise


def developer(args):
    """Use the same input conversion and verification as the publisher, with no network or catalog."""
    import author
    top = external(args.checkout)
    local = external(args.factory)
    out = external(args.out)
    store = identity.store_path(args.identity)
    base = linux_dir(args.work_root)
    for folder in (out, local, top, base):
        require(not folder.is_relative_to(store.parent) and not store.parent.is_relative_to(folder),
                "Keep signing identities separate from source and build files")
    require(not (out.is_relative_to(top) or out.is_relative_to(local)),
            "Keep signed output outside the source and factory directories")
    if args.command == "sign-build":
        require(not out.exists() and args.create != store.exists(),
                "Use a new output directory and pass --create only for a new identity")
        out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=base, prefix="developer-") as temp:
        work = Path(temp)
        build = author.Publisher(top, local, work, args.identity)
        if args.command == "verify-build":
            android = runtime.Android(work, build.host, build.top)
            plan = identity.inspect(build.tf, build.host, android.env, android.temp)
            (work / "keyplan.json").write_bytes(identity.canonical(plan))
            guest = top / "vendor/mojito/workstation/offline/root_part.zst"
            assembly.check_output(android, work, bundle.verify_factory(local), out, "self",
                                  args.identity, expected_guest=identity.digest(guest))
            return
        print("Reading locally built Android components and checking factory inputs", flush=True)
        build.prepare()
        plan = build.plan()
        recipe = unique_json((build.store / "self.json").read_bytes())
        android = build.android("custom")
        try:
            images, receipt = assembly.sign(android, build.input, plan, local, args.identity, args.create,
                                             assembly.pinned(recipe, plan), assembly.guest(recipe))
            assembly.export(images, receipt, out, args.previous)
        except Exception:
            log = android.work / "self.log"
            if log.is_file():
                with tempfile.NamedTemporaryFile(dir=base, prefix="error-", delete=False) as saved:
                    with log.open("rb") as source:
                        shutil.copyfileobj(source, saved)
                    print("Private developer log (do not publish unredacted):", saved.name, file=sys.stderr)
            raise


def main():
    os.umask(0o077)
    args = parse_args()
    require(os.geteuid() != 0, "Use a normal Linux account, not root")
    if args.command == "doctor":
        doctor()
    elif args.command == "extract":
        factory.extract(args.stock, external(args.out), args.password_stdin)
    elif args.command == "download":
        catalog.download(external(args.cache), args.profile, args.offline, args.listing)
    elif args.command in ("sign-build", "verify-build"):
        developer(args)
    elif args.command == "prepare-build":
        source_inputs.install(args.checkout, external(args.cache), external(args.factory),
                              external(args.header_cache), args.offline)
    elif args.command == "sources":
        data = catalog.load(external(args.cache))
        output = external(args.out)
        require(not output.exists() and not output.is_symlink(), "Use a new source archive directory")
        output.parent.mkdir(parents=True, exist_ok=True)
        selected = catalog.components(data, "sources")
        if args.with_guest:
            selected["guest"] = data["components"]["guest"]
        with tempfile.TemporaryDirectory(dir=output.parent) as temp:
            ready = Path(temp) / "ready"
            ready.mkdir()
            for name, group in selected.items():
                require(catalog.SAFE.fullmatch(group["filename"]), "Unexpected source filename")
                catalog.join(args.cache, group, ready / group["filename"])
                print("Verified", name)
            require(not output.exists() and not output.is_symlink(), "Output directory appeared")
            ready.rename(output)
    elif args.command == "compare":
        print(assembly.compare(*(unique_json(p.read_bytes()) for p in (args.previous, args.current))))
        print("This checks identity continuity and rollback indices only. It does not flash a device.")
    else:
        perform(args)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, RuntimeError, OSError, KeyError, subprocess.CalledProcessError) as e:
        sys.exit(f"Stopped: {e}")
