#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the pinned Git objects and replay every patch in separate temporary directories."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tarfile
import tempfile
from xml.etree import ElementTree as ET

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here / "rom"))
import bundle
import source_archives
import source_checkout
import source_inputs
from identity import digest, require, unique_json

prepare = runpy.run_path(str(here / "prepare-source.py"))
repo = here.parent


def git(directory, *cmd):
    return subprocess.check_output(["git", "-C", directory, *cmd],
                                   env=dict(os.environ, GIT_OPTIONAL_LOCKS="0",
                                            GIT_TERMINAL_PROMPT="0", GIT_NO_LAZY_FETCH="1"))


def same(a, b):
    if a.is_symlink():
        return b.is_symlink() and a.readlink() == b.readlink()
    if not a.exists():
        return not b.exists() and not b.is_symlink()
    return (b.is_file() and not b.is_symlink() and
            bool(a.stat().st_mode & 0o111) == bool(b.stat().st_mode & 0o111) and
            hashlib.sha256(a.read_bytes()).digest() == hashlib.sha256(b.read_bytes()).digest())


def check_project(top, project, revision):
    directory = top / project
    if (not directory.is_dir() or not (directory / ".git").exists() or
            git(directory, "cat-file", "-t", revision).strip() != b"commit"):
        raise ValueError("Missing Git project or revision " + project)


def check_headers(path, expected):
    """Check members without extracting paths. Gzip headers may differ by host."""
    seen = set()
    with tarfile.open(path, mode="r|gz") as archive:
        for member in archive:
            name = member.name
            require(name in expected and name not in seen and member.isreg() and
                    not member.issparse() and 0 < member.size <= 16 << 20,
                    "Unexpected UAPI member " + name)
            with archive.extractfile(member) as data:
                require(hashlib.file_digest(data, "sha256").hexdigest() == expected[name],
                        "Changed UAPI header " + name)
            seen.add(name)
    require(seen == set(expected), "Missing UAPI headers")


def check_inputs(top, sources):
    files = bundle.factory_index()
    del files[bundle.FIRMWARE]  # read locally during signing only
    files.update(source_inputs.builds())
    guest = "vendor/mojito/workstation/offline/root_part.zst"
    packed = runpy.run_path(str(repo / "workstation/tools/classic-inputs"))["PACKED"]
    files[guest] = packed
    files[guest + ".sha256"] = hashlib.sha256((packed + "\n").encode()).hexdigest()
    archive = bundle.KERNEL + "kernel-uapi-headers.tar.gz"
    expected = set(files) | {archive} | {str(p) for p in sources}
    found = set()
    for name in prepare["OVERLAYS"].values():
        folder = prepare["within"](top, name)
        for item in folder.rglob("*"):
            require(not item.is_symlink(), "Unexpected symlink " + str(item))
            if item.is_dir():
                continue
            rel = str(item.relative_to(top))
            require(item.is_file() and rel in expected, "Unexpected overlay file " + rel)
            found.add(rel)
    require(found == expected, "Missing overlay files: " + ", ".join(sorted(expected - found)[:5]))
    for name, sha in sorted(files.items()):
        require(digest(top / name) == sha, "Changed build input " + name)
    records = unique_json((repo / "kernel/tools/uapi.json").read_bytes())["headers"]
    check_headers(top / archive, {"usr/include/" + p: row[2] for p, row in records.items()})
    print("Checked", len(found), "overlay files including", len(records), "UAPI headers in the archive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="repo checkout containing the locked Git commits")
    parser.add_argument("--compare", type=Path, help="prepared build view to compare, read-only")
    parser.add_argument("--with-inputs", action="store_true",
                        help="also verify all five overlay directories after mojito prepare-build")
    parser.add_argument("--full", action="store_true",
                        help="also hash the rest of the checkout against all locked Git objects")
    args = parser.parse_args()
    if args.full and not args.with_inputs:
        parser.error("--full requires --with-inputs and --compare")
    if args.with_inputs and not args.compare:
        parser.error("--with-inputs requires --compare")
    if args.compare:
        args.compare = args.compare.resolve(strict=True)
    reference = args.reference.resolve(strict=True)
    projects = ET.parse(repo / "manifests/default.xml").findall("project")
    locked = {i.get("path", i.get("name")): i.get("revision") for i in projects}
    with ThreadPoolExecutor(max_workers=3) as pool:
        futures = [pool.submit(check_project, reference, p, rev) for p, rev in locked.items()]
        for job in futures:
            job.result()
    print("Found the locked commits in", len(locked), "Git projects", flush=True)
    with tempfile.TemporaryDirectory() as temp:
        tree = Path(temp).resolve()
        touched = set()
        for p in locked:
            (tree / p).mkdir(parents=True, exist_ok=True)
        for item in json.loads((repo / "patches/series.json").read_text()):
            project = item["project"]
            dest = tree / project
            patch = repo / "patches" / item["file"]
            if item["revision"] != locked[project] or hashlib.sha256(patch.read_bytes()).hexdigest() != item["sha256"]:
                raise ValueError("Unexpected patch or base commit " + project)
            paths = []
            for line in git(dest, "apply", "--numstat", "-z", patch).split(b"\0"):
                if line:
                    name = os.fsdecode(line.split(b"\t", 2)[2])
                    prepare["within"](dest, name)
                    paths.append(name)
                    touched.add(Path(project) / name)
            source = reference / project
            for line in git(source, "ls-tree", "-r", "-z", locked[project], "--", *paths).split(b"\0"):
                if not line:
                    continue
                info, raw = line.split(b"\t", 1)
                mode, kind, oid = info.split()
                if kind != b"blob" or mode not in (b"100644", b"100755"):
                    raise ValueError("Not a source file " + os.fsdecode(raw))
                path = prepare["within"](dest, os.fsdecode(raw))
                path.parent.mkdir(parents=True, exist_ok=True)
                with path.open("xb") as f:
                    f.write(git(source, "cat-file", "blob", oid))
                path.chmod(int(mode, 8) & 0o777)
        commands = prepare["check"](tree, cache=True)
        prepare["prepare"](tree, commands)
        print(len(touched), "patched file paths")
        if args.compare:
            overlays = set()
            for folder in prepare["OVERLAYS"].values():
                overlays.update(p.relative_to(tree) for p in (tree / folder).rglob("*") if p.is_file())
            touched.update(overlays)
            changed = sorted(str(p) for p in touched if not same(tree / p, args.compare / p))
            if changed:
                raise ValueError("Build view differs from the exported sources:\n" + "\n".join(changed))
            print("Matched all", len(touched), "patch and overlay paths")
            if args.with_inputs:
                check_inputs(args.compare, overlays)
                source_archives.verify_avf(args.compare)
                print("Matched the three Android virtualization inputs to their upstream builds")
            if args.full:
                source_checkout.check(reference, args.compare, projects, prepare, {str(p) for p in touched})


if __name__ == "__main__":
    main()
