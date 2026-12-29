#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Validate a pinned repo checkout before applying the community changes."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WEBVIEW = {f"external/chromium-webview/prebuilt/{arch}" for arch in ("arm", "arm64", "x86", "x86_64")}
LFS_FILTER = ["-c", "filter.lfs.clean=git-lfs clean -- %f", "-c", "filter.lfs.smudge=git-lfs smudge -- %f",
              "-c", "filter.lfs.process=git-lfs filter-process", "-c", "filter.lfs.required=true"]
OVERLAYS = {
    "device/lenovo/mojito": "device/lenovo/mojito",
    "kernel": "device/lenovo/mojito-kernel",
    "privacy": "vendor/mojito/privacy",
    "workstation": "vendor/mojito/workstation",
    "extract/build": "vendor/lenovo/mojito",
}


def within(tree, name):
    child = tree / name
    if not child.resolve().is_relative_to(tree) or child.resolve() != child:
        raise ValueError(f"Unsafe checkout path {name}")
    return child


def pointer_info(raw):
    fields = re.fullmatch(rb"version https://git-lfs.github.com/spec/v1\noid sha256:([0-9a-f]{64})\n"
                          rb"size ([1-9][0-9]{0,9})\n", raw)
    if not fields or int(fields[2]) > 1 << 30:
        raise ValueError("Invalid WebView LFS pointer")
    return fields[1].decode(), int(fields[2])


def webview(directory, revision, fetch=False):
    """Only replace an unmodified pointer. No global Git filters, hooks or stored credentials needed."""
    if directory.name not in {Path(p).name for p in WEBVIEW} or not re.fullmatch("[0-9a-f]{40}", revision):
        raise ValueError("Not a pinned WebView checkout")
    repo = "LineageOS/android_external_chromium-webview_prebuilt_" + directory.name
    local = ["git", "-C", directory, "-c", "core.hooksPath=/dev/null"]
    git = local + LFS_FILTER
    if subprocess.check_output(git + ["rev-parse", "HEAD"]).decode().strip() != revision:
        raise ValueError(f"Not at the pinned WebView revision in {directory}")
    spec = subprocess.check_output(git + ["cat-file", "blob", revision + ":webview.apk"])
    expected, length = pointer_info(spec)
    path = within(directory, "webview.apk")
    if not path.is_file():
        raise ValueError(f"Missing file in {directory}. Check repo sync.")
    if path.stat().st_size == len(spec) and path.read_bytes() == spec:
        if not fetch:
            raise ValueError(f"Found an unfetched LFS pointer in {directory}. Use --fetch-webview.")
        url = "https://review.lineageos.org/" + repo + ".git/info/lfs"
        if subprocess.check_output(git + ["remote", "get-url", "github"]).decode().strip() != (
                "https://github.com/" + repo):
            raise ValueError(f"Unexpected WebView remote in {directory}")
        subprocess.run(git + ["diff", "--quiet", "HEAD", "--", ".lfsconfig", ".gitattributes"], check=True)
        print("Fetching WebView", directory.name, length, "bytes", flush=True)
        env = dict(os.environ, GIT_TERMINAL_PROMPT="0", GIT_CONFIG_NOSYSTEM="1",
                   GIT_CONFIG_GLOBAL=os.devnull, GIT_ALLOW_PROTOCOL="https")
        env.pop("GIT_LFS_SKIP_SMUDGE", None)
        subprocess.run(git + ["-c", "lfs.url=" + url, "lfs", "pull", "--include=webview.apk",
                               "--exclude=", "github"], env=env, check=True)
    with within(directory, "webview.apk").open("rb") as apk:
        if path.stat().st_size != length or hashlib.file_digest(apk, "sha256").hexdigest() != expected:
            raise ValueError(f"WebView size or digest mismatch in {directory}. Check local changes.")
    if fetch:
        # Without a clean filter Git treats a correct, expanded APK as a local edit.
        configured = subprocess.run(local + ["config", "--get-regexp", r"^filter\.lfs\."],
                                    stdout=subprocess.DEVNULL)
        if configured.returncode == 1:
            subprocess.run(local + ["lfs", "install", "--local", "--skip-repo"], check=True)
        else:
            configured.check_returncode()
    print("Verified WebView", directory.name, length, "bytes", flush=True)


def check(tree, cache=False):
    projects = ET.parse(ROOT / "manifests/default.xml").findall("project")
    revisions = {i.get("path", i.get("name")): i.get("revision") for i in projects}
    if len(revisions) != len(projects) or "vendor/gapps" in revisions:
        raise ValueError("Ambiguous or unsupported manifest")
    for name, rev in revisions.items():
        directory = within(tree, name)
        if not directory.is_dir():
            raise ValueError(f"Missing project {name}")
        if not cache:
            git = ["git", "-C", directory]
            if name in WEBVIEW:
                webview(directory, rev)
                git += LFS_FILTER
            head = subprocess.check_output(git + ["rev-parse", "HEAD"], text=True).strip()
            if head != rev:
                raise ValueError(f"{name}: expected {rev}, found {head}")
            subprocess.run(git + ["diff", "--quiet", "HEAD", "--"], check=True)
    for path in (*OVERLAYS.values(), "vendor/gapps"):
        if within(tree, path).exists():
            raise ValueError(f"Use a clean checkout, found {path}")
    commands = []
    patched = set()
    for item in json.loads((ROOT / "patches/series.json").read_text()):
        name = item["project"]
        if name in patched or revisions[name] != item["revision"]:
            raise ValueError(f"Patch base mismatch for {name}")
        patched.add(name)
        patch = within(ROOT / "patches", item["file"])
        if hashlib.sha256(patch.read_bytes()).hexdigest() != item["sha256"]:
            raise ValueError(f"Patch hash mismatch for {name}")
        cmd = ["git", "-C", tree / name, "apply", "--whitespace=nowarn", patch]
        subprocess.run(cmd[:-1] + ["--check", patch], check=True)
        commands.append(cmd)
    print(f"Checked {len(projects)} projects, {len(commands)} patch sets")
    return commands


def prepare(tree, commands):
    for cmd in commands:
        subprocess.run(cmd, check=True)
    for src, dst in OVERLAYS.items():
        shutil.copytree(ROOT / src, tree / dst, symlinks=True,
                        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".git"))
    # A private repo client can have its own remotes and local manifest.
    # Only the reviewed public baseline belongs in the product image.
    manifest = within(tree, "device/lenovo/mojito/community_sources.xml")
    with manifest.open("xb") as target:
        target.write((ROOT / "manifests/default.xml").read_bytes())
    manifest.chmod(0o644)
    print("Source overlay installed. Supply the factory inputs and workstation before building.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true")
    mode.add_argument("--fetch-webview", action="store_true",
                      help="fetch missing pinned WebView LFS objects only, then verify them and exit")
    args = parser.parse_args()
    tree = args.checkout.resolve(strict=True)
    if args.fetch_webview:
        projects = ET.parse(ROOT / "manifests/default.xml").findall("project")
        revisions = {p.get("path", p.get("name")): p.get("revision") for p in projects}
        for name in sorted(WEBVIEW):
            webview(within(tree, name), revisions[name], fetch=True)
        return
    commands = check(tree)
    if not args.check:
        prepare(tree, commands)


if __name__ == "__main__":
    main()
