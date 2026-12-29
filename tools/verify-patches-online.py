#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the changed Android files against their actual upstream revisions without downloading Android."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[1]
ALLOWED = ("https://android.googlesource.com/", "https://github.com/LineageOS/",
           "https://github.com/turbo-boo/")


def git(work, *args):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, HOME=str(work),
               GIT_TERMINAL_PROMPT="0", GIT_ALLOW_PROTOCOL="https", GIT_LFS_SKIP_SMUDGE="1")
    return subprocess.check_output(["git", "-c", "core.hooksPath=/dev/null", "-c", "gc.auto=0", *args],
                                   env=env, cwd=work, stdin=subprocess.DEVNULL, timeout=420)


def filenames(raw):
    names = []
    for row in raw.split(b"\0"):
        if row:
            path = os.fsdecode(row.split(b"\t", 2)[2])
            if (not re.fullmatch(r"[A-Za-z0-9_./@+$-]+", path) or path.startswith(("-", "/"))
                    or any(s in ("", ".", "..", ".git") for s in path.split("/"))):
                raise ValueError("Unexpected patch path")
            names.append(path)
    if not names or len(set(names)) != len(names):
        raise ValueError("Empty patch or duplicate path")
    return names


def origin(sources, primary, entry):
    url = sources[entry.get("remote", primary)] + entry.get("name")
    revision = entry.get("revision", "")
    if not (url.startswith(ALLOWED) and re.fullmatch(r"https://[a-z.]+/[A-Za-z0-9/_.-]+", url)
            and all(p not in ("", ".", "..") for p in url.split("/")[3:])
            and re.fullmatch("[a-f0-9]{40}", revision)):
        raise ValueError("Unexpected manifest origin or revision")
    return url, revision


def check_commit(base, revision):
    """Use a fresh object store without downloading a working tree or LFS content."""
    with tempfile.TemporaryDirectory(prefix="mojito-revision-") as name:
        dest = Path(name)
        git(dest, "init", "-q", "-b", "mojito")
        git(dest, "fetch", "-q", "--no-tags", "--no-recurse-submodules", "--depth=1",
            "--filter=tree:0", base, revision)
        if (git(dest, "rev-parse", "FETCH_HEAD").decode().strip() != revision or
                git(dest, "cat-file", "-t", revision).strip() != b"commit"):
            raise ValueError("Unexpected upstream commit")
        git(dest, "update-ref", "refs/heads/mojito", revision)
        git(dest, "fsck", "--connectivity-only", "--no-reflogs", "--no-progress", revision)


def verify(base, patch, revision):
    with tempfile.TemporaryDirectory(prefix="mojito-check-") as name:
        dest = Path(name)
        git(dest, "init", "-q", "-b", "mojito")
        paths = filenames(git(dest, "apply", "--numstat", "-z", patch))
        git(dest, "remote", "add", "origin", base)
        git(dest, "config", "remote.origin.promisor", "true")
        git(dest, "config", "remote.origin.partialclonefilter", "blob:none")
        git(dest, "fetch", "-q", "--no-tags", "--no-recurse-submodules", "--depth=1",
            "--filter=blob:none", "origin", revision)
        if git(dest, "rev-parse", "FETCH_HEAD").decode().strip() != revision:
            raise ValueError("Unexpected upstream revision")
        # Checkout only the old files, allowing paths that the patch creates.
        existing = []
        for row in git(dest, "ls-tree", "-r", "-z", revision, "--", *paths).split(b"\0"):
            if row:
                info, filename = row.split(b"\t", 1)
                if info.split()[0] not in (b"100644", b"100755") or os.fsdecode(filename) not in paths:
                    raise ValueError("Unexpected path type in pinned commit")
                existing.append(os.fsdecode(filename))
        if existing:
            git(dest, "checkout", "-q", revision, "--", *existing)
        git(dest, "apply", "--index", "--check", "--whitespace=nowarn", patch)
        return len(paths)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--commits-only", action="store_true",
                        help="check pinned Git commits only, including projects without patches")
    parser.add_argument("projects", metavar="PROJECT", nargs="*", help="restrict checks to these manifest paths")
    args = parser.parse_args()
    tree = ElementTree.parse(ROOT / "manifests/default.xml")
    sources = {i.get("name"): i.get("fetch").rstrip("/") + "/" for i in tree.findall("remote")}
    primary = tree.find("default").get("remote")
    entries = {i.get("path", i.get("name")): i for i in tree.findall("project")}
    series = json.loads((ROOT / "patches/series.json").read_text())
    choose = set(args.projects)
    if args.commits_only:
        if choose - set(entries):
            parser.error("Unknown manifest path")
        targets = [name for name in entries if not choose or name in choose]
        for i, name in enumerate(targets, 1):
            url, rev = origin(sources, primary, entries[name])
            print(f"[{i}/{len(targets)}]", name, rev[:12], flush=True)
            check_commit(url, rev)
            if i < len(targets):
                time.sleep(1.1)
        print("Verified", len(targets), "public Git commits")
        return
    if choose - {i["project"] for i in series}:
        parser.error("No patch for the requested project")
    count = changed = 0
    for item in series:
        project = item["project"]
        if choose and project not in choose:
            continue
        entry = entries[project]
        url, rev = origin(sources, primary, entry)
        patch = ROOT / "patches" / item["file"]
        if not (rev == item["revision"]
                and patch.resolve().parent == ROOT / "patches" and patch.resolve() == patch
                and hashlib.sha256(patch.read_bytes()).hexdigest() == item["sha256"]):
            raise ValueError("Unexpected source or patch metadata for " + project)
        print("Checking", project, rev[:12], flush=True)
        changed += verify(url, patch, rev)
        count += 1
    print("Verified", count, "public upstream revisions and", changed, "patch paths")


if __name__ == "__main__":
    main()
