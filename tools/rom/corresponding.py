#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Create release source supplements from pinned upstream git objects, never a working tree."""
import argparse
from collections import Counter
import io
import json
from pathlib import Path, PurePosixPath
import runpy
import subprocess
import sys
import tarfile
from xml.etree import ElementTree

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from bundle import REPO
from identity import canonical, digest, require

EXPORT = runpy.run_path(str(REPO / "workstation/tools/runtime-sources"))
REVS = {
    "mesa": "875160ed32cc5bc32777fa04870a0a57ed38c987",
    "libva": "217da1c28336d6a7e9c0c4cb8f1c303968a675f1",
}
SOURCES = {
    "swift": "a96425b6626ede8518423810450763da541fb28501e27009badb6a6f6534c411",
    "python": "f222ef602647eecb6853681156d32de4450a2c39f4de93bd5b20235f2e660ed7",
    "btop": "331d18488b1dc7f06cfa12cff909230816a24c57790ba3e8224b117e3f0ae03e",
}


def add(archive, path, data, executable=False):
    header = tarfile.TarInfo(path)
    header.size = len(data)
    header.mode = 0o755 if executable else 0o644
    archive.addfile(header, io.BytesIO(data))


def production(name, path, archive, stats):
    require(digest(path) == SOURCES[name], "Wrong input " + name)
    with tarfile.open(path, mode="r|*", bufsize=1 << 20) as src:
        for member in src:
            p = PurePosixPath(member.name)
            require(not p.is_absolute() and ".." not in p.parts, "Unexpected upstream path")
            if not member.isfile() or len(p.parts) < 2:
                continue
            rel = PurePosixPath(*p.parts[1:])
            if name == "swift" and not (rel.parts[0] == "include" or
                    rel.parts[:2] in (("lib", "Demangling"), ("lib", "SwiftDemangle")) or
                    len(rel.parts) == 1):
                continue
            if EXPORT["filter_path"](rel) or rel.suffix in (".png", ".ico", ".gif", ".jpg"):
                continue
            data = src.extractfile(member).read()
            if data.startswith(EXPORT["BINARY"]) or EXPORT["MARKER"].search(data):
                continue
            add(archive, name + "/" + rel.as_posix(), data, member.mode & 0o111)
            stats["source"] += 1
            stats["source_bytes"] += len(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    group = parser.add_subparsers(required=True, dest="kind")
    desk = group.add_parser("desktop")
    for name in (*REVS, *SOURCES):
        desk.add_argument("--" + name, type=Path, required=True)
    android = group.add_parser("android")
    android.add_argument("--checkout", type=Path, required=True)
    args = parser.parse_args()
    require(not args.out.resolve().is_relative_to(REPO), "Use an output outside the source repository")
    if args.kind == "android":
        locked = {p.get("path", p.get("name")): p.get("revision")
                  for p in ElementTree.parse(REPO / "manifests/default.xml").findall("project")}
        selection = (REPO / "manifests/corresponding.txt").read_text().splitlines()
        required = {k: locked[k] for k in selection if k and not k.startswith("#")}
        require(len(required) >= 15, "Incomplete Android source selection")
    else:
        required = REVS
    stats, links, omitted = Counter(), {}, []
    with args.out.open("xb") as out, subprocess.Popen(
            ["zstd", "-T2", "-5", "-q", "--check", "-c"], stdin=subprocess.PIPE, stdout=out) as z:
        try:
            with tarfile.open(mode="w|", fileobj=z.stdin, bufsize=1 << 20) as dst:
                for project, rev in sorted(required.items()):
                    base = getattr(args, project) if args.kind == "desktop" else args.checkout / project
                    print(project, rev, flush=True)
                    EXPORT["export"](base, project, rev, dst, links, omitted, stats)
                if args.kind == "desktop":
                    for key in SOURCES:
                        production(key, getattr(args, key), dst, stats)
                    add(dst, "archives.json", canonical(SOURCES))
                add(dst, "upstream.json", canonical(required))
                add(dst, "links.json", canonical(links))
                add(dst, "omissions.json", canonical(omitted))
                add(dst, "statistics.json", canonical(dict(stats)))
        finally:
            z.stdin.close()
        require(not z.wait(), "Compression failed")
    print("Exported", stats["source"], "files with", len(links), "link records")
    print("Check omissions.json before release.")


if __name__ == "__main__":
    main()
