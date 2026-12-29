#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write deterministic, split release assets. There is no remote upload operation here."""
import argparse
import hashlib
import os
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
import sys
import tarfile
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle
import catalog
import identity
from identity import digest, canonical, require, unique_json

BOTH = ("project", "self")
SOURCE = ("sources",)
BLOCK = 2 << 20


def read(path):
    return unique_json(path.read_bytes())


def archive(files, target, timestamp):
    """Accept only a reviewed mapping of logical paths to regular files."""
    with target.open("xb") as dest, subprocess.Popen(
            ["zstd", "-q", "-T2", "-8", "--check", "-c"], stdin=subprocess.PIPE, stdout=dest) as z:
        try:
            with tarfile.open(fileobj=z.stdin, mode="w|", bufsize=BLOCK, format=tarfile.PAX_FORMAT) as t:
                for name, path in sorted(files.items()):
                    bundle.safe_relative(name)
                    require(path.resolve(strict=True) == path and stat.S_ISREG(path.stat().st_mode),
                            "Refusing to pack non-regular input " + name)
                    info = tarfile.TarInfo(name)
                    info.mode = 0o755 if name.startswith("host/bin/") or path.stat().st_mode & 0o111 else 0o644
                    info.mtime = timestamp
                    info.size = path.stat().st_size
                    with path.open("rb") as inp:
                        t.addfile(info, inp)
        finally:
            z.stdin.close()
        require(z.wait() == 0, "Could not finish archive")


def split(source, prefix, directory, limit):
    require(0 < limit <= catalog.PART_LIMIT and catalog.SAFE.fullmatch(prefix), "Bad archive size or name")
    size = source.stat().st_size
    require(size > 0, "Empty asset")
    rows, total, remaining = [], hashlib.sha256(), size
    with source.open("rb") as inp:
        while remaining:
            name = prefix + (f".part{len(rows) + 1:03d}" if size > limit else "")
            target = directory / name
            length = min(remaining, limit)
            h = hashlib.sha256()
            with target.open("xb") as out:
                left = length
                while left:
                    chunk = inp.read(min(left, BLOCK))
                    require(chunk, "Truncated release input " + prefix)
                    h.update(chunk)
                    total.update(chunk)
                    out.write(chunk)
                    left -= len(chunk)
            require(digest(target) == h.hexdigest(), "Release media readback mismatch")
            rows.append({"asset": name, "size": length, "sha256": h.hexdigest()})
            remaining -= length
        require(not inp.read(1), "Release input grew while packing")
    return {"size": size, "sha256": total.hexdigest(), "parts": rows}


class Distribution:
    def __init__(self, directory, timestamp, limit=768 << 20):
        self.directory = directory
        self.timestamp = timestamp
        self.limit = limit
        self.data = {"repository": catalog.SLUG, "tag": bundle.RELEASE, "stage": "preview",
                     "schema": 1, "model": "TB522FU", "factory": "2.5.10.076-CN",
                     "epoch": timestamp, "components": {}}

    def component(self, name, source, profiles, *, packed=False, filename=None):
        require(name not in self.data["components"], "Duplicate component " + name)
        filename = filename or (name + ".tar.zst" if packed else source.name)
        require(source.is_file() and not source.is_symlink(), "Unexpected input " + filename)
        print("Packaging", name, flush=True)
        group = split(source, filename, self.directory, self.limit)
        group.update(format="tar.zst" if packed else "blob", profiles=list(profiles), filename=filename)
        self.data["components"][name] = group
        return group

    def tar(self, name, files, profiles):
        with tempfile.TemporaryDirectory(dir=self.directory) as folder:
            temp = Path(folder) / "packing.zst"
            archive(files, temp, self.timestamp)
            return self.component(name, temp, profiles, packed=True)

    def kit(self, lab):
        files = {}
        for key, sha in read(lab / "tools.json").items():
            path = "top/" + key[5:] if key.startswith("cert:") else "host/" + key
            src = lab / "kit" / path
            require(digest(src) == sha, "Host kit changed")
            files[path] = src
        self.tar("host", files, BOTH)

    def recipes(self, lab):
        base = lab / "bundle"
        recipes = {k: read(base / (k + ".json")) for k in BOTH}
        for mode, data in recipes.items():
            bundle.check_recipe(data, mode)
        receipt = recipes["project"]["receipt"]
        require(receipt == read(lab / "replayed.json") and
                receipt["images"] == read(lab / "verification.json")["images"],
                "Missing publisher replay")
        guest = receipt["offline_sha256"]
        self.data["project"] = {"fingerprint": receipt["fingerprint"], "keys": receipt["keys"],
                                "images": receipt["images"], "rollback": receipt["rollback"]}
        groups = {k: {} for k in ("common", *BOTH)}
        masks, lengths = {}, {}
        for mode, recipe in recipes.items():
            groups[mode][mode + ".json"] = base / (mode + ".json")
            for row in recipe["files"]:
                if "local" in row or "sha256" not in row:
                    continue
                sha = row["sha256"]
                require(lengths.setdefault(sha, row["size"]) == row["size"], "Object size conflict")
                masks.setdefault(sha, set()).add(mode)
        factory = unique_json((bundle.REPO / "extract/inputs.json").read_bytes())
        require(not set(masks).intersection({v for r in factory for v in
                (r["output_sha256"], r["sha256"]) if lengths.get(v, 0) > 32}),
                "Unexpected OEM bytes in downloadable objects")
        require(masks.get(guest) == set(BOTH), "Guest must be shared between both modes")
        for sha, modes in masks.items():
            src = bundle.checked_object(base / "objects", sha, lengths[sha])
            require(digest(src) == sha, "Damaged publisher object")
            if sha != guest:
                component = "common" if len(modes) == 2 else next(iter(modes))
                groups[component]["objects/" + sha] = src
        groups["self"]["keyplan.json"] = base / "keyplan.json"
        plan = read(groups["self"]["keyplan.json"])
        for group, ext in (("certs", ".x509.pem"), ("raw", ".pub")):
            for k in plan[group]:
                path = base / "public" / (k + ext)
                require(digest(path) == receipt["signing_roles"][k], "Public pin mismatch")
                groups["project"]["public/" + path.name] = path
        for name in identity.AVB:
            for ext in (".pub", ".sig", ".sha256"):
                path = "responses/avb/avb-" + name + ext
                groups["project"][path] = base / path
        cert = "responses/apk/platform.x509.pem"
        require(digest(base / cert) == digest(base / "public/platform.x509.pem"), "Wrong platform cert")
        groups["project"][cert] = base / cert
        for path in (base / "responses/apk").glob("*.sig"):
            require(re.fullmatch(r"[a-f0-9]{64}\.sig", path.name) and path.stat().st_size == 256,
                    "Unexpected APK response")
            groups["project"]["responses/apk/" + path.name] = path
        self.component("guest", base / "objects" / guest, (*BOTH, "build"), filename="root_part.zst")
        for name, files in groups.items():
            self.tar(name, files, BOTH if name == "common" else (name,))

    def finalize(self, private):
        identity._check_mode(private)
        require(not private.is_relative_to(bundle.REPO), "Keep the metadata key outside the repository")
        pub = subprocess.check_output(["openssl", "pkey", "-in", private, "-pubout"])
        require(pub == catalog.TRUST.read_bytes(), "Catalog identity mismatch")
        root = self.directory
        require(set(p.name for p in root.iterdir()) == set(catalog.asset_rows(self.data)),
                "Unexpected file in distribution directory")
        manifest, sig, sums = (root / k for k in catalog.CONTROL)
        with manifest.open("xb") as out:
            out.write(canonical(catalog.validate(self.data)))
        subprocess.run(["openssl", "pkeyutl", "-sign", "-inkey", private, "-rawin",
                        "-in", manifest, "-out", sig], check=True)
        require(catalog.load(root) == self.data, "Catalog authentication failed")
        with sums.open("xb") as out:
            out.write(catalog.sums(self.data, root))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("lab", "output", "key", "supplements"):
        parser.add_argument("--" + field, type=Path, required=True)
    parser.add_argument("--part-mib", type=int, default=768)
    args = parser.parse_args()
    os.umask(0o077)
    lab = args.lab.resolve(strict=True)
    output = args.output.resolve()
    require(not output.is_relative_to(bundle.REPO) and not args.output.is_symlink(), "Use an outside folder")
    output.mkdir(mode=0o700)
    epoch = int(read(lab / "replayed.json")["fingerprint"].split("/")[-2].split(":")[0])
    delivery = Distribution(output, epoch, args.part_mib << 20)
    delivery.kit(lab)
    delivery.recipes(lab)
    for row in read(args.supplements):
        source = (args.supplements.parent / row["file"]).resolve(strict=True)
        require(digest(source) == row["sha256"], "Changed source supplement " + source.name)
        if row["name"] == "build-inputs":
            delivery.component(row["name"], source, ("build",), packed=True)
        else:
            delivery.component(row["name"], source, row.get("profiles", SOURCE))
    delivery.finalize(args.key.resolve(strict=True))
    print("Local release directory verified. No network operations were performed.")


if __name__ == "__main__":
    main()
