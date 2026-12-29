#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline source-only release gate. Also runs on a GitHub source archive."""
import hashlib
from pathlib import Path
import re
import subprocess
import sys
from xml.etree import ElementTree as ET

root = Path(__file__).resolve().parents[1]
sys.dont_write_bytecode = True
sys.path.insert(0, str(root / "tools/rom"))
import bundle
import identity
import source_inputs
from identity import require

TOP = set("""
.gitattributes .gitignore .github LICENSE LICENSES NOTICE README.md README.en.md
CONTRIBUTING.md SECURITY.md docs kernel privacy device extract manifests patches tools
workstation tests trust mojito mojito.ps1
""".split())
BAD_END = re.compile(r"\.(?:env|pk8|pfx|p12|key|pem|jks|keystore|crt|der|age|gpg|cer|exe|deb|apk|apex|capex|"
                     r"img|dmg|bin|o|a|so|ko|class|jar|dylib|dll|dtbo?|iso|7z|tar|gz|xz|zip|zst|b64|pyc|"
                     r"pcap|log|dump|img|partial|bak|diff\.orig|part\d+)$", re.I)
MARKERS = {
    "private key": rb"-----BEGIN (?:[A-Z0-9 ]+ )?PRIVATE KEY-----[\r\n ]+[a-zA-Z0-9+/=]{32,}",
    "repository token": rb"\b(?:gh[psoru]_|github_pat_)[A-Za-z0-9_]{25,}",
    "cloud credential": rb"\b(?:AKIA|ASIA)[A-Z0-9]{16}\b|-----BEGIN PGP PRIVATE KEY BLOCK-----[\n\r]",
    "credential URL": rb"https?://[^/:\s]{1,128}:[^/@\s]{3,128}@",
    "host path": rb"(?:/home/[a-z0-9_-]{1,32}/(?:mojito-publish-work|lenovo-mojito|\.local/share/mojito-community)"
                 rb"|/mnt/[a-z]/lenovo-mojito/|[A-Z]:\\Users\\[a-z0-9_-]{1,32}\\)",
    "personal transport": rb"(?:\bHA[0-9][A-Z0-9]{5}\b|^ANDROID_SERIAL=[A-Za-z0-9]{5,}|"
                          rb"(?:adb|fastboot)(?:\.exe)? -s [0-9A-Za-z]{6,})",
    "inline password": rb"(?i)(?:^|\n)(?:export\s+)?(?:PIN|PUK|PASSWORD|TOKEN|GITHUB_TOKEN|GH_TOKEN)"
                       rb"\s*=\s*['" + b'"' + rb"]?[a-z0-9_+@!%]{5,}",
}
MARKERS = {k: re.compile(v) for k, v in MARKERS.items()}


def text(name, content):
    p = Path(bundle.safe_relative(name))
    require(p.parts[0] in TOP and not BAD_END.search(name) and
            p.name not in {"adb_keys", "adbkey", ".env", "id_rsa", "authorized_keys", "keybox.xml"},
            "File type or location not for publication " + name)
    require(not any(i.casefold() in {".git", ".repo", "proprietary", "backups", "stock", "private-keys",
                                    "signing-keys", "target_files", "prebuilt", "offline"}
                    for i in p.parts), "Private subtree " + name)
    require(not name.endswith(".pub") or name == "trust/release-v1.pub", "Unexpected key " + name)
    require(len(content) <= 4 << 20 and b"\0" not in content and b"\r" not in content,
            "Unexpected binary, CR or size " + name)
    code = content.decode("utf-8")
    for kind, regex in MARKERS.items():
        match = regex.search(content)
        if match:
            line = content[:match.start()].count(b"\n") + 1
            raise ValueError(f"{name} line {line}, possible {kind}, inspect without logging contents")
    if p.suffix == ".py" or re.match(r"^#![^\n]*\bpython3\b", code):
        compile(code, name, "exec")
    if re.match(r"^#![^\n]*\b(?:ba)?sh\b", code):
        subprocess.run(["bash", "-n"], input=content, check=True)
    if p.suffix == ".json":
        identity.unique_json(content)
    if p.suffix == ".xml":
        ET.fromstring(content)


def files(folder):
    for item in sorted(folder.iterdir()):
        if item == root / ".git":
            continue
        require(not item.is_symlink(), "Source symlink " + str(item))
        if item.is_dir():
            yield from files(item)
        else:
            require(item.is_file(), "Special source file " + str(item))
            yield item


def check_tree():
    seen = set()
    for path in files(root):
        name = path.relative_to(root).as_posix()
        require(name.casefold() not in seen, "Case collision " + name)
        seen.add(name.casefold())
        text(name, path.read_bytes())
    key = root / "trust/release-v1.pub"
    require(identity.digest(key) == "f2c89a8d5d3d41501985f44ea849aeae9cca30035adf4ceadc53b3699daf75b7",
            "Unexpected manifest trust root")
    print("Checked", len(seen), "source files and trust anchor")


def locked(path):
    return identity.unique_json((root / path).read_bytes())


def manifests():
    manifest = ET.parse(root / "manifests/default.xml")
    remote = {r.get("name"): r.get("fetch") for r in manifest.findall("remote")}
    require(remote == {"github": "https://github.com/", "aosp": "https://android.googlesource.com"},
            "Unexpected fetch host")
    refs = {}
    for p in manifest.findall("project"):
        name = bundle.safe_relative(p.get("path", p.get("name")))
        rev = p.get("revision")
        require(name not in refs and name != "vendor/gapps" and re.fullmatch("[a-f0-9]{40}", rev),
                "Unexpected manifest project " + name)
        refs[name] = rev
    series = locked("patches/series.json")
    changes = set()
    for entry in series:
        path = root / "patches" / bundle.safe_relative(entry["file"])
        name = entry["project"]
        require(refs[name] == entry["revision"] and identity.digest(path) == entry["sha256"]
                and name not in changes, "Patch drift " + name)
        changes.add(name)
    require(len(changes) == 28 and len(refs) == 1242, "Baseline changed")
    require({p.name for p in (root / "patches").glob("*.patch")} == {e["file"] for e in series},
            "Unexpected platform patch")
    require(not (changes & {"system/security", "packages/modules/adb", "bionic", "system/core"}),
            "Re-review debug, attestation or runtime policies")
    bundle.factory_index()
    source_inputs.builds()
    locks = {k: locked("workstation/locks/" + k + ".json")
             for k in ("debian-packages", "debian-sources", "runtime-repos")}
    packages = {p["name"] for p in locks["debian-packages"]}
    sources = {name for row in locks["debian-sources"] for name in row["packages"]}
    require(len(packages) == 1343 and sources == packages, "Debian source coverage changed")
    require(len(locks["runtime-repos"]) == 212, "Runtime source lock changed")
    print("Verified checkout, patch digests, factory index, desktop and package source coverage")


def services():
    ws = root / "workstation"
    for name in ("init/init.mojito.workstation.rc", "scripts/start-mojito-gui.sh",
                 "scripts/mojito-linux-setup", "sepolicy/private/property_contexts"):
        data = (ws / name).read_text()
        require(not re.search(r"mojito_linux_ttyd_start|/bin/ttyd\b|start_ttyd_only|:7681\b", data),
                "Unexpected local shell listener " + name)
    for folder in ("device", "workstation", "privacy"):
        for item in (root / folder).rglob("*.te"):
            require(not re.search(r"^\s*permissive\b", item.read_text(), re.M),
                    "Permissive SELinux rule " + item.name)
    print("Checked listener and SELinux guards")


if __name__ == "__main__":
    check_tree()
    manifests()
    services()
