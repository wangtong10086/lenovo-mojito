#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Create source disclosures and a component-level SPDX 2.3 inventory for the release."""
import argparse
from collections import defaultdict
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tarfile
import urllib.parse
from xml.etree import ElementTree as ET

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import author
import bundle
import catalog
import corresponding
import delivery
import producer
import source_archives
from identity import canonical, digest, hash_bytes, require

ROOT = bundle.REPO
SOURCE = "https://github.com/" + catalog.SLUG
URL = SOURCE + "/tree/" + bundle.RELEASE
GCC_SHA = "e6738e29597f733270731aa90600f37ffdc045079dfc27ec7e8192cc81085c3e"
KERNEL = "5d4cdf2ffe450963010006be4b2f07e51702995b"
SUPPLEMENTS = (
    "android-sources", "darling-runtime", "debian-sources", "desktop-sources",
    "kernel", "debian-base", "build-inputs", *source_archives.AVF,
)
DESKTOP = {
    "mesa": ("https://android.googlesource.com/platform/external/mesa3d", corresponding.REVS["mesa"]),
    "libva": ("https://github.com/intel/libva", corresponding.REVS["libva"]),
    "swift": ("https://github.com/swiftlang/swift/archive/refs/tags/swift-6.3.3-RELEASE.tar.gz", "6.3.3"),
    "python": ("https://www.python.org/ftp/python/2.7.16/Python-2.7.16.tar.xz", "2.7.16"),
    "btop": ("https://deb.debian.org/debian/pool/main/b/btop/btop_1.3.2.orig.tar.gz", "1.3.2"),
}


def lock(name):
    return author.read(ROOT / "workstation/locks" / (name + ".json"))


def manifest():
    tree = ET.parse(ROOT / "manifests/default.xml")
    base = {r.get("name"): r.get("fetch").rstrip("/") for r in tree.findall("remote")}
    fallback = tree.find("default").get("remote")
    result = {}
    for item in tree.findall("project"):
        path = item.get("path", item.get("name"))
        url = base[item.get("remote", fallback)] + "/" + item.get("name")
        require(path not in result and url.startswith("https://"), "Invalid Android project")
        result[path] = (url, item.get("revision"))
    return result


def project(roots, name):
    while name:
        if name in roots:
            return name
        name = name.rpartition("/")[0]
    return None


class Inventory:
    """Package-level document. Source projects are inputs, never claimed to be installed in full."""
    def __init__(self, epoch, build):
        self.items = {}
        self.relationships = set()
        self.root = self.add("Mojito", bundle.RELEASE, SOURCE + "/releases/tag/" + bundle.RELEASE,
                             kind="OPERATING_SYSTEM",
                             note="TB522FU CN preview, precompiled open components for offline assembly. "
                                  "Factory bytes and user-generated keys are not part of this distribution.")
        self.rel("SPDXRef-DOCUMENT", "DESCRIBES", self.root)
        self.epoch = epoch
        self.build = build

    def rel(self, a, verb, b):
        self.relationships.add((a, verb, b))

    def add(self, name, version, url, *, kind="SOURCE", sha=None, parent=None, link="CONTAINS",
            note=None, purpose=None):
        require(url.startswith("https://") and "@" not in urllib.parse.urlsplit(url).netloc,
                "Unexpected download URL")
        ref = "SPDXRef-" + hash_bytes(canonical([name, version, url]))[:28]
        require(ref not in self.items, "Duplicate SPDX input " + name)
        item = {"SPDXID": ref, "name": name, "versionInfo": version, "downloadLocation": url,
                "primaryPackagePurpose": kind, "filesAnalyzed": False, "licenseDeclared": "NOASSERTION",
                "licenseConcluded": "NOASSERTION", "copyrightText": "NOASSERTION"}
        if sha:
            require(bundle.SHA.fullmatch(sha), "Invalid SPDX checksum")
            item["checksums"] = [{"algorithm": "SHA256", "checksumValue": sha}]
        if note:
            item["comment"] = note
        if purpose:
            item["sourceInfo"] = purpose
        self.items[ref] = item
        if parent:
            self.rel(parent, link, ref)
        return ref

    def components(self, guest, android, inputs):
        release = self.root
        tree = self.add("Mojito build scripts and overlays", bundle.RELEASE, URL, parent=release,
                        link="GENERATED_FROM", note="Component licenses and modified files are listed in NOTICE.")
        self.add("Android kernel common", KERNEL,
                 "https://android.googlesource.com/kernel/common/+/" + KERNEL,
                 parent=release, link="GENERATED_FROM", note="See kernel/tools for config and changes.")
        for name, spec in source_archives.AVF.items():
            url = "https://android.googlesource.com/" + spec["project"] + "/+/" + spec["revision"]
            source = self.add("Android guest source " + name, spec["revision"], url,
                              note=spec["target"] + " in " + name + ".tar.zst")
            binary = self.add("Android guest input " + name, spec["build"],
                              URL + "/manifests/avf-sources.json", kind="FILE", sha=spec["sha256"],
                              note=spec["input"])
            self.rel(binary, "GENERATED_FROM", source)
            self.rel(binary, "BUILD_DEPENDENCY_OF", release)
            for repo, dep in spec["dependencies"].items():
                location = "https://android.googlesource.com/" + dep["project"] + "/+/" + dep["revision"]
                part = self.add("Android guest dependency " + repo, dep["revision"], location,
                                note=dep["path"] + " in " + name + ".tar.zst")
                self.rel(part, "BUILD_DEPENDENCY_OF", binary)
        self.add("GCC for the PowerPC runtime", "16.2.0",
                 "https://ftp.gnu.org/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz",
                 sha=GCC_SHA, parent=release, link="GENERATED_FROM",
                 note="See the libstdcxx project and its GCC-RUNTIME-LICENSE.md for the runtime exception.")
        android_sources = manifest()
        patches = {row["project"]: row for row in author.read(ROOT / "patches/series.json")}
        for path, (url, revision) in sorted(android_sources.items()):
            note = "Pinned checkout dependency."
            if path in patches:
                note += " Apply patches/" + patches[path]["file"] + "."
            pkg = self.add("Android checkout " + path, revision, url, note=note)
            self.rel(pkg, "BUILD_DEPENDENCY_OF", release)
        for name, spec in lock("runtime-repos").items():
            pkg = self.add("Darling input " + name, spec["revision"], spec["url"])
            self.rel(pkg, "BUILD_DEPENDENCY_OF", release)
        for name, (url, version) in DESKTOP.items():
            pkg = self.add("Workstation input " + name, version, url)
            self.rel(pkg, "BUILD_DEPENDENCY_OF", release)
        for name, sha in inputs.items():
            self.add("Build input " + name, bundle.RELEASE, URL + "/manifests/build-inputs.json",
                     kind="FILE", sha=sha, parent=release, purpose="Part of the build-inputs.tar.zst component.")
        for name, sha in android.items():
            self.add("Android component " + name, self.build, URL, kind="APPLICATION", sha=sha,
                     parent=release, purpose="Open components of the project-signed recipe. "
                                             "The source overlay and upstream locks are separate.")
        workstation = self.add("Mojito Linux", bundle.RELEASE, URL + "/workstation",
                               sha=guest, kind="OPERATING_SYSTEM", parent=release,
                               purpose="Debian 13 arm64 with the Darling runtime. Reassemble root_part.zst parts.")
        self.rel(workstation, "GENERATED_FROM", tree)
        refs = {}
        for source in lock("debian-sources"):
            dsc, = (x for x in source["files"] if x["url"].endswith(".dsc"))
            ref = self.add("Debian source " + source["source"], source["version"],
                           dsc["url"], sha=dsc["sha256"], note="Checksum of source control file (.dsc).")
            for name in source["packages"]:
                require(name not in refs, "Duplicate Debian source mapping")
                refs[name] = ref
        for row in lock("debian-packages"):
            pkg = self.add("Debian input " + row["name"], row["version"], row["url"],
                           sha=row["sha256"], kind="ARCHIVE",
                           note="Input .deb checksum. Package may be pruned or extracted selectively.")
            self.rel(pkg, "GENERATED_FROM", refs.pop(row["name"]))
            self.rel(pkg, "BUILD_DEPENDENCY_OF", workstation)
        require(not refs, "Package and source manifests disagree")

    def output(self):
        return {
            "SPDXID": "SPDXRef-DOCUMENT", "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0",
            "name": "Mojito-" + bundle.RELEASE,
            "documentNamespace": (SOURCE + "/spdx/" + bundle.RELEASE + "/" +
                                  hash_bytes(canonical(self.items))),
            "creationInfo": {"created": datetime.fromtimestamp(self.epoch, timezone.utc)
                             .strftime("%Y-%m-%dT%H:%M:%SZ"),
                             "creators": ["Tool: mojito-disclosures-1"]},
            "comment": ("Package-level inventory of build inputs and released components. See the separate "
                        "provenance file for file hashes and local-only records. No automatic license conclusions."),
            "packages": sorted(self.items.values(), key=lambda x: x["name"]),
            "relationships": [{"spdxElementId": a, "relationshipType": r, "relatedSpdxElement": b}
                              for a, r, b in sorted(self.relationships)],
        }


DOCUMENTS = re.compile(r"^(?:copying|copyright|licen[cs]es?|notices?|legal|patents?|credits|"
                       r"third[-_ ]party[-_ ]notices?|GCC-RUNTIME-LICENSE|HelveticaNeue-NOTICE)"
                       r"(?:$|[._ -].*)", re.I)


def upstream_notices(source, tmp):
    """Read text notices directly from the staged source archives, without extracting links."""
    documents = {}
    for component in ("desktop-sources", "darling-runtime"):
        packed = source / (component + ".tar.zst")
        with subprocess.Popen(["zstd", "-dq", "-c", packed], stdout=subprocess.PIPE) as dec:
            with tarfile.open(fileobj=dec.stdout, mode="r|", bufsize=1 << 20) as parent:
                for entry in parent:
                    p = Path(entry.name)
                    if not entry.isfile() or not DOCUMENTS.fullmatch(p.name) or not 0 < entry.size < 4 << 20:
                        continue
                    data = parent.extractfile(entry).read()
                    if b"\0" in data:
                        continue
                    name = "upstream/" + bundle.safe_relative(entry.name)
                    require(name not in documents, "Duplicate source notice " + name)
                    producer.safety(data, name)
                    path = tmp / ("text-" + str(len(documents)))
                    path.write_bytes(data)
                    documents[name] = path
            while dec.stdout.read(2 << 20):
                pass
            require(dec.wait() == 0, "Unreadable source notices")
    for name in ("darling/THIRD-PARTY-NOTICES.md", "darling/src/external/swift-crypto/NOTICE.txt",
                 "darling/src/external/swift/overlays/CryptoKit/NOTICE.md", "darling/src/fonts/nimbus-sans/COPYING",
                 "darling/src/external/Quesa/Documentation/reference/licence.html", "darling/src/external/libstdcxx/GCC-RUNTIME-LICENSE.md",
                 "libva/COPYING", "btop/LICENSE"):
        require("upstream/" + name in documents, "Required attribution missing " + name)
    return documents


def android_links(upstream):
    """Map a path in Soong notices to the pinned public tree and any local changes."""
    changes = {row["project"]: row for row in author.read(ROOT / "patches/series.json")}
    archives = {line for line in (ROOT / "manifests/corresponding.txt").read_text().splitlines()
                if line and not line.startswith("#")}
    require(archives | changes.keys() <= upstream.keys(), "Unlisted public source")
    index = {}
    for path, (repo, version) in sorted(upstream.items()):
        require(re.fullmatch("[a-f0-9]{40}", version), "Invalid pinned revision")
        if repo.startswith("https://github.com/"):
            tree = repo.removesuffix(".git") + "/tree/" + version
        else:
            require(repo.startswith("https://android.googlesource.com/"), "Unexpected Android remote")
            tree = repo + "/+/" + version
        row = {"url": tree, "project": repo, "revision": version, "in_source_supplement": path in archives}
        if path in changes:
            patch = changes[path]
            require(patch["revision"] == version, "Unexpected patch revision")
            row["patch"] = "patches/" + bundle.safe_relative(patch["file"])
            row["patch_sha256"] = patch["sha256"]
        index[path] = row
    return index


def soong_notices(checkout, destination, epoch):
    """Collect the original license texts of the product and host build, without logs or private paths."""
    base = checkout / "out/community/soong/.intermediates"
    require(base.is_dir(), "No Soong license metadata")
    records = subprocess.check_output(["find", str(base), "-type", "f", "-name", "meta_lic", "-print0"])
    groups = defaultdict(lambda: defaultdict(set))
    notices = {}
    upstream = manifest()
    for entry in records.split(b"\0"):
        if not entry:
            continue
        data = Path(os.fsdecode(entry)).read_text(encoding="utf-8")
        fields = defaultdict(set)
        for key, value in re.findall('^([a-z_]+): "([^"]+)"', data, re.M):
            fields[key].add(value)
        for name in fields["projects"]:
            root = project(upstream, name)
            if root is None:
                continue  # Only named open upstream projects are eligible for this archive.
            row = groups[root]
            row["kinds"].update(fields["license_kinds"])
            row["conditions"].update(fields["license_conditions"])
            for file in fields["license_texts"]:
                path = bundle.safe_relative(file.split(":", 1)[0])
                if path not in notices:
                    p = (checkout / path).resolve(strict=True)
                    require(project(upstream, path) and p.is_relative_to(checkout)
                            and p.is_file() and p.stat().st_size < 32 << 20,
                            "Unexpected license text " + path)
                    text = p.read_bytes()
                    require(b"\0" not in text and not producer.RESTRICTED.search(text),
                            "Non-textual license record " + path)
                    notices[path] = p
                row["notices"].add(path)
    require(len(notices) > 100, "Incomplete Soong license metadata")
    index = {project: {k: sorted(v) for k, v in data.items()} for project, data in groups.items()}
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        mapping = Path(tmp) / "index.json"
        author.save(mapping, index)
        files = {"android/" + name: path for name, path in notices.items()}
        files["index.json"] = mapping
        links = Path(tmp) / "android-source-links.json"
        author.save(links, android_links(upstream))
        files[links.name] = links
        files.update(upstream_notices(destination.parent, Path(tmp)))
        files["LICENSE"] = ROOT / "LICENSE"
        files["NOTICE"] = ROOT / "NOTICE"
        files.update({"LICENSES/" + p.name: p for p in (ROOT / "LICENSES").glob("*.txt")})
        delivery.archive(files, destination, epoch)
    return index


def local_only(index, recipe):
    result = {}
    for entry in recipe["files"]:
        name = entry.get("local")
        if name is not None:
            require(name in index, "Unknown local-only file")
            result[entry["path"]] = {"source": name, "transform": entry.get("make", "copy")}
    require(len(result) >= 2000 and "PREBUILT_IMAGES/dtbo.img" in result, "Incomplete local provenance")
    return result


def provenance(lab):
    base = lab / "bundle"
    files, components, recipe_checks = {}, {}, {}
    index = bundle.factory_index()
    public = {}
    for mode in ("project", "self"):
        recipe = author.read(base / (mode + ".json"))
        bundle.check_recipe(recipe, mode)
        inventory = author.read(lab / (mode + "-provenance.json"))
        provenance_items = {}
        local = local_only(index, recipe)
        for row in recipe["files"]:
            if "sha256" not in row or "local" in row:
                continue
            name = row["path"]
            sha = row["sha256"]
            modules = inventory.pop(name)
            require(not any(m[0].startswith("vendor/lenovo") for m in modules),
                    "Factory module in package metadata " + name)
            info = files.setdefault(name, {"modules": modules})
            require(info["modules"] == modules, "Soong metadata changed for " + name)
            info[mode] = sha
            if name.endswith((".apk", ".apk.gz", ".apex", ".capex")) and mode == "project":
                components[name] = sha
            provenance_items[sha] = row["size"]
        require(not inventory, "Extra modules in the provenance inventory")
        recipe_checks[mode] = {"local": local, "unique_objects": len(provenance_items)}
        if mode == "project":
            public = recipe["receipt"]
    tools = author.read(lab / "tools.json")
    record = {"schema": 1, "tag": bundle.RELEASE, "files": files, "recipes": recipe_checks,
              "factory_index_sha256": digest(ROOT / "extract/inputs.json"),
              "android_manifest_sha256": digest(ROOT / "manifests/default.xml"),
              "patch_series_sha256": digest(ROOT / "patches/series.json"),
              "host": tools, "project": public,
              "description": "A path with an empty module list is a Make rule, generated file, "
                             "package metadata or a custom overlay. Local paths are lookup rules only. "
                             "Image hashes include the private inputs supplied by each builder."}
    producer.safety(canonical(record), "provenance")
    return record, components


def supplements(source, lab, checkout):
    source_archives.verify_avf(checkout)
    rows = []

    def register(name, filename, profiles=("sources",)):
        path = source / filename
        require(path.is_file() and not path.is_symlink(), "Missing supplemental file " + filename)
        rows.append({"name": name, "file": filename, "sha256": digest(path), "profiles": list(profiles)})
        print("Registered", filename, flush=True)
        return rows[-1]["sha256"]

    for name in SUPPLEMENTS:
        sha = register(name, name + ".tar.zst", ("build",) if name == "build-inputs" else ("sources",))
        if name == "debian-base":
            require(sha == (ROOT / "workstation/locks/debian-base.sha256").read_text().strip(),
                    "Debian base changed")
    require(register("gcc-runtime-sources", "gcc-16.2.0.tar.xz") == GCC_SHA, "Unexpected GCC inputs")
    records, packages = provenance(lab)
    author.save(source / "provenance.json", records)
    receipt = records["project"]
    epoch = int(receipt["fingerprint"].split("/")[-2].split(":")[0])
    inventory = Inventory(epoch, receipt["fingerprint"])
    inventory.components(receipt["offline_sha256"], packages,
                         author.read(ROOT / "manifests/build-inputs.json"))
    author.save(source / "mojito.spdx.json", inventory.output())
    index = soong_notices(checkout, source / "notices.tar.zst", epoch)
    profiles = ("project", "self", "build", "sources")
    register("notices", "notices.tar.zst", profiles)
    register("provenance", "provenance.json", profiles)
    register("sbom", "mojito.spdx.json", profiles)
    author.save(source / "supplements.json", rows)
    print("SPDX packages", len(inventory.items), "Soong projects with metadata", len(index))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("source", "lab", "checkout"):
        p.add_argument("--" + name, type=Path, required=True)
    args = p.parse_args()
    os.umask(0o077)
    source = args.source.resolve(strict=True)
    require(not source.is_relative_to(ROOT), "Use a private directory outside the repository")
    supplements(source, args.lab.resolve(strict=True), args.checkout.resolve(strict=True))
