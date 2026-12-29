#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Catch documentation drift, including links, release names and command examples."""
import hashlib
from pathlib import Path
import re
import subprocess
import sys

REPO = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(REPO / "tools/rom"))
import bundle
import catalog
from identity import require

LINK = re.compile(r"\[[^]\n]*\]\(([^)\n ]+)\)")
HOST = "https://github.com/" + catalog.SLUG


def link(doc, ref):
    require(not ref.startswith(("/", "\\", "http:")), "Unsafe documentation link " + ref)
    if ref.startswith("https://"):
        if ref.startswith(HOST + "/"):
            require(bundle.RELEASE in ref or ref.startswith(HOST + "/security/"),
                    "Unversioned project link " + ref)
        return
    name, _, fragment = ref.partition("#")
    path = (doc.parent / name).resolve() if name else doc
    require(path.is_relative_to(REPO) and path.exists(),
            f"Missing source link in {doc.relative_to(REPO)}: {ref}")
    if fragment:
        require(path.is_file() and f'<a id="{fragment}"></a>' in path.read_text(),
                "Missing documentation anchor " + ref)


def main():
    pages = sorted(REPO.rglob("*.md"))
    links = examples = 0
    sha = hashlib.sha256(catalog.TRUST.read_bytes()).hexdigest()
    for path in pages:
        if ".git" in path.relative_to(REPO).parts:
            continue
        page = path.read_text()
        if path.name in {"assembly.md", "README.en.md"}:
            require(sha in page, "Documented public key digest is stale")
        if path.name in {"README.md", "README.en.md"} and path.parent == REPO:
            require(HOST + "/releases/tag/" + bundle.RELEASE in page, "Missing versioned download URL")
        for ref in LINK.findall(page):
            link(path, ref)
            links += 1
        for shell in re.findall(r"^```bash\n(.*?)^```$", page, re.M | re.S):
            subprocess.run(["bash", "-n"], input=shell, text=True, check=True)
            examples += 1
    require(examples >= 10 and links >= 50, "Documentation inventory is incomplete")
    print(f"Checked {links} links and {examples} Bash examples without network access")


if __name__ == "__main__":
    main()
