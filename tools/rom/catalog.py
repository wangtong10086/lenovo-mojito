# SPDX-License-Identifier: Apache-2.0
"""Authenticate the release catalog and download exactly the selected components."""
import hashlib
import http.client
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

import bundle
from identity import require, digest, unique_json

SLUG = "wangtong10086/lenovo-mojito"
BASE = "https://github.com/" + SLUG + "/releases/download/" + bundle.RELEASE + "/"
TRUST = bundle.REPO / "trust/release-v1.pub"
PROFILES = ("project", "self", "build", "sources", "all")
PART_LIMIT = 1536 << 20
SAFE = re.compile(r"[A-Za-z0-9][A-Za-z0-9_+.-]{0,127}")
CONTROL = ("manifest.json", "manifest.sig", "SHA256SUMS")
MANDATORY = {"project": {"host", "common", "guest", "project"},
             "self": {"host", "common", "guest", "self"}, "build": {"build-inputs", "guest"},
             "sources": {"debian-sources", "kernel"}}


def stored(directory, name):
    require(SAFE.fullmatch(name), "Invalid download filename")
    f = directory / name
    require(f.resolve() == f and not f.is_symlink() and
            (not f.exists() or f.is_file() and f.stat().st_nlink == 1), "Unsafe cache entry " + name)
    return f


def verify_signature(manifest, signature, key=TRUST):
    require(manifest.stat().st_size <= 2 << 20 and signature.stat().st_size == 64,
            "Invalid release signature lengths")
    subprocess.run(["/usr/bin/openssl", "pkeyutl", "-verify", "-pubin", "-inkey", key, "-rawin",
                    "-in", manifest, "-sigfile", signature], check=True,
                   env={"LC_ALL": "C", "PATH": "/usr/bin:/bin"}, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def validate(data):
    require(data.get("schema") == 1 and data.get("repository") == SLUG and
            data.get("tag") == bundle.RELEASE and data.get("model") == "TB522FU" and
            data.get("factory") == "2.5.10.076-CN" and data["stage"] == "preview",
            "The release is for a different checkout, device or factory version")
    used = set(CONTROL)
    outputs = set()
    for name, group in data["components"].items():
        require(SAFE.fullmatch(name) and isinstance(group["profiles"], list) and group["profiles"]
                and set(group["profiles"]) <= set(PROFILES[:-1]), "Bad component name or profile")
        require(group["format"] in ("tar.zst", "blob") and bundle.SHA.fullmatch(group["sha256"]),
                "Unknown component encoding")
        filename = group["filename"]
        require(SAFE.fullmatch(filename) and filename not in outputs and filename not in CONTROL,
                "Invalid or repeated component filename")
        outputs.add(filename)
        total = 0
        for part in group["parts"]:
            asset = part["asset"]
            require(SAFE.fullmatch(asset + ".partial") and asset not in used and not asset.endswith(".partial") and
                    isinstance(part["size"], int) and 0 < part["size"] <= PART_LIMIT and
                    bundle.SHA.fullmatch(part["sha256"]), "Invalid or duplicate asset")
            used.add(asset)
            total += part["size"]
        require(group["parts"] and (len(group["parts"]) > 1 or
                group["parts"][0]["sha256"] == group["sha256"]), "Conflicting asset digests")
        require(0 < total == group["size"] <= 100 << 30, "Inconsistent part lengths")
    require(len(used) <= 1000, "Too many assets")
    for profile, needed in MANDATORY.items():
        require(needed <= set(components(data, profile)), "Incomplete " + profile + " profile")
    return data


def components(data, profile):
    require(profile in PROFILES, "Unsupported release profile")
    return {k: v for k, v in data["components"].items() if profile == "all" or profile in v["profiles"]}


def load(cache):
    manifest = stored(cache, CONTROL[0])
    signature = stored(cache, CONTROL[1])
    # The cache can be a shared or removable volume. Parse exactly the bytes
    # OpenSSL authenticated, even if another download updates the cache.
    with manifest.open("rb") as f:
        data = f.read((2 << 20) + 1)
    with signature.open("rb") as f:
        sig = f.read(65)
    with tempfile.TemporaryDirectory(prefix="mojito-catalog-") as tmp:
        snapshot, proof = Path(tmp) / "catalog", Path(tmp) / "signature"
        snapshot.write_bytes(data)
        proof.write_bytes(sig)
        try:
            verify_signature(snapshot, proof)
        except subprocess.CalledProcessError as e:
            raise ValueError("Release signature invalid. No files will be used.") from e
    return validate(unique_json(data))


def asset_rows(data):
    return {row["asset"]: row for g in data["components"].values() for row in g["parts"]}


def sums(data, directory):
    content = {name: row["sha256"] for name, row in asset_rows(data).items()}
    content.update({name: digest(directory / name) for name in CONTROL[:2]})
    return "".join(f"{sha}  {name}\n" for name, sha in sorted(content.items())).encode()


class GithubRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, msg, headers, newurl):
        parts = urllib.parse.urlsplit(newurl)
        require(parts.scheme == "https" and parts.port in (None, 443)
                and parts.username is None and parts.hostname in {
            "github.com", "release-assets.githubusercontent.com", "objects.githubusercontent.com",
            "objects-origin.githubusercontent.com", "github-releases.githubusercontent.com"},
            "Release mirror is outside GitHub")
        return super().redirect_request(request, fp, code, msg, headers, newurl)


def _request(name, temp, limit, expected_size):
    headers = {"User-Agent": "Mojito-Community/0.1", "Accept-Encoding": "identity"}
    received = temp.stat().st_size if temp.exists() else 0
    if not expected_size or received >= expected_size:
        received = 0
    if received:
        headers["Range"] = f"bytes={received}-"
    opener = urllib.request.build_opener(GithubRedirects())
    with opener.open(urllib.request.Request(BASE + name, headers=headers), timeout=90) as response:
        if response.status == 206:
            span = re.fullmatch(r"bytes (\d+)-(\d+)/(\d+)", response.headers.get("Content-Range", ""))
            require(span and int(span[1]) == received and received <= int(span[2]) < int(span[3])
                    and int(span[3]) == expected_size, "Bad download range")
        else:
            require(response.status == 200, "Bad release response")
            received = 0
        payload_size = response.headers.get("Content-Length")
        if payload_size is not None:
            require(payload_size.isdecimal() and 0 < int(payload_size) <= limit - received,
                    "Invalid release asset length")
        start = received
        last_update = time.monotonic()
        if start:
            print(f"Resuming {name} at {start:,} bytes", flush=True)
        with temp.open("ab" if received else "wb") as out:
            while chunk := response.read(1 << 20):
                received += len(chunk)
                require(received <= limit, "Release asset exceeds declared length")
                out.write(chunk)
                now = time.monotonic()
                if expected_size and now - last_update >= 10:
                    print(f"  {name}   {received * 100 / expected_size:.1f}%  ({received:,} bytes)", flush=True)
                    last_update = now
        if payload_size is not None and received - start != int(payload_size):
            raise OSError("Truncated HTTP response")
    if expected_size and received != expected_size:
        raise OSError("Incomplete response")


def fetch_one(cache, name, offline, expected=None, limit=2 << 20):
    dest = stored(cache, name)
    if dest.exists():
        if expected:
            require(dest.stat().st_size == expected["size"] and digest(dest) == expected["sha256"],
                    f"Damaged cache file {name}. Move it aside and retry.")
        else:
            require(0 < dest.stat().st_size <= limit, "Invalid metadata length")
        return
    require(not offline, f"Missing {name}. Run download first.")
    tmp = stored(cache, name + ".partial")
    if expected and tmp.exists() and tmp.stat().st_size == expected["size"] and digest(tmp) == expected["sha256"]:
        require(not dest.exists() and not dest.is_symlink(), "Concurrent cache update")
        tmp.rename(dest)
        return
    print(f"Downloading {name}", flush=True)
    for attempt in range(5):
        try:
            _request(name, tmp, expected["size"] if expected else limit, expected and expected["size"])
            if expected:
                if digest(tmp) != expected["sha256"]:
                    # A corrupt partial must never poison later attempts.
                    with tmp.open("wb"):
                        pass
                    raise OSError("SHA-256 mismatch for " + name)
            else:
                require(tmp.stat().st_size > 0, "Empty metadata file")
            require(not dest.exists() and not dest.is_symlink(), "Concurrent cache update")
            tmp.rename(dest)
            return
        except (OSError, http.client.IncompleteRead) as exc:
            if attempt == 4:
                raise
            if isinstance(exc, urllib.error.HTTPError) and exc.code == 416 and tmp.exists():
                # This partial could not be resumed. Only discard the unverified temporary data.
                with stored(cache, tmp.name).open("wb"):
                    pass
            delay = 2 ** attempt
            print(f"Retrying {name} in {delay}s ({type(exc).__name__})", flush=True)
            time.sleep(delay)


def download(cache, profile, offline=False, listing=False):
    """Resolve and display the authenticated download plan before fetching large files."""
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    cache = cache.resolve(strict=True)
    for name in CONTROL:
        fetch_one(cache, name, offline)
    data = load(cache)
    require((cache / "SHA256SUMS").read_bytes() == sums(data, cache), "Unexpected checksum file")
    selected = components(data, profile)
    total = sum(g["size"] for g in selected.values())
    print(f"{data['tag']} {profile}   {total:,} bytes ({total / 2**30:.2f} GiB)", flush=True)
    if listing:
        remaining = 0
        for group in selected.values():
            for item in group["parts"]:
                size = item["size"]
                target = stored(cache, item["asset"])
                partial = stored(cache, target.name + ".partial")
                if target.exists():
                    have = size if target.stat().st_size == size else 0
                    note = "cached" if have else "wrong size"
                elif partial.exists() and 0 < partial.stat().st_size <= size:
                    have, note = partial.stat().st_size, "partial"
                else:
                    have, note = 0, ""
                remaining += size - have
                print(f"{size:>13,}  {target.name}  {note}".rstrip())
        print(f"Estimated remaining {remaining:,} bytes. Cached files are checked on download or --offline.")
        return data
    for name, group in selected.items():
        if offline:
            checked_group(cache, group)
        else:
            for item in group["parts"]:
                fetch_one(cache, item["asset"], False, item)
        print(f"Verified {name} ({group['size']:,} bytes)", flush=True)
    return data


def checked(cache, item, aggregate=None):
    path = stored(cache, item["asset"])
    require(path.is_file(), f"Missing {path.name}. Run download first.")
    require(path.stat().st_size == item["size"], "Wrong size for " + path.name)
    part = hashlib.sha256()
    with path.open("rb") as f:
        while block := f.read(2 << 20):
            part.update(block)
            if aggregate is not None:
                aggregate.update(block)
    require(part.hexdigest() == item["sha256"], "Corrupt download " + path.name)
    return path


def checked_group(cache, group):
    """Authenticate each part and their order without writing an assembled copy."""
    parts = group["parts"]
    if len(parts) == 1:
        require(parts[0]["sha256"] == group["sha256"], "Conflicting component digest")
        return [checked(cache, parts[0])]
    aggregate = hashlib.sha256()
    paths = [checked(cache, item, aggregate) for item in parts]
    require(aggregate.hexdigest() == group["sha256"], "Aggregate component digest mismatch")
    return paths


def _regular(archive, output):
    """Write no device nodes, symlinks or hard links even if a signed recipe is malformed."""
    total = 0
    for item in archive:
        bundle.safe_relative(item.name)
        dest = output / item.name
        require(item.isreg() and not item.issparse() and dest.resolve() == dest,
                "Only ordinary files are valid in an assembly component")
        total += item.size
        require(0 <= item.size <= 8 << 30 and total <= 64 << 30, "Excessive uncompressed size")
        dest.parent.mkdir(parents=True, exist_ok=True)
        with archive.extractfile(item) as f, dest.open("xb") as out:
            shutil.copyfileobj(f, out, length=1 << 20)
        require(dest.stat().st_size == item.size, "Truncated tar member")
        dest.chmod(0o755 if item.mode & 0o111 else 0o644)
    require(total > 0, "Empty assembly component")


def unpack(cache, group, output):
    require(group["format"] == "tar.zst", "Expected a packed assembly component")
    output = output.resolve(strict=True)
    # A host component contains programs. Never reopen cache paths between
    # verification and use. The private compressed snapshot is unlinked on close.
    with tempfile.TemporaryFile(dir=output) as stream:
        _copy_checked(cache, group, stream)
        stream.seek(0)
        with subprocess.Popen(["/usr/bin/zstd", "-dq", "-c", "--memory=256MB"],
                              stdin=stream, stdout=subprocess.PIPE) as zstd:
            try:
                with tarfile.open(fileobj=zstd.stdout, mode="r|", bufsize=1 << 20) as tar:
                    _regular(tar, output)
                while zstd.stdout.read(1 << 20):
                    pass
            finally:
                zstd.stdout.close()
            require(zstd.wait() == 0, "Truncated or corrupt Zstandard data")


def join(cache, group, target):
    """Restore a single raw component (source bundle, notice file or compressed guest image)."""
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        file = Path(tmp) / "joined"
        with file.open("xb") as out:
            _copy_checked(cache, group, out)
        require(not target.exists() and not target.is_symlink(), "Refusing to replace " + target.name)
        file.rename(target)


def _copy_checked(cache, group, out):
    h = hashlib.sha256()
    for item in group["parts"]:
        path = stored(cache, item["asset"])
        require(path.is_file(), f"Missing {path.name}. Run download first.")
        require(path.stat().st_size == item["size"], "Wrong size for " + path.name)
        part = hashlib.sha256()
        remaining = item["size"]
        with path.open("rb") as f:
            while block := f.read(min(2 << 20, remaining + 1)):
                remaining -= len(block)
                require(remaining >= 0, "Download grew while reading " + path.name)
                h.update(block)
                part.update(block)
                out.write(block)
        require(not remaining and part.hexdigest() == item["sha256"], "Bad download " + path.name)
    require(out.tell() == group["size"] and h.hexdigest() == group["sha256"],
            "Unexpected content in " + group.get("filename", "assembled component"))
