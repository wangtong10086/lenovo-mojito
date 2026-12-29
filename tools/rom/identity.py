# SPDX-License-Identifier: Apache-2.0
"""Android release identities. Private files are never written into an Android checkout."""
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import stat
import subprocess
import tempfile

AVB = ("boot", "recovery", "vbmeta", "vbmeta_system")
PLATFORM = ("releasekey", "platform", "shared", "media", "networkstack", "bluetooth",
            "sdk_sandbox", "nfc")
SECURITY = "build/make/target/product/security/"
PRESIGNED = "PRESIGNED"


def require(test, message):
    if not test:
        raise ValueError(message)


def hash_bytes(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def unique_json(data):
    def check(items):
        result = {}
        for key, value in items:
            require(key not in result, f"Duplicate property {key}")
            result[key] = value
        return result
    return json.loads(data, object_pairs_hook=check)


def canonical(data):
    return (json.dumps(data, ensure_ascii=False, sort_keys=True, indent=2) + "\n").encode()


def items(text):
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        row = {}
        for field in shlex.split(line):
            key, val = field.split("=", 1)
            require(key not in row, "Duplicate signing attribute")
            row[key] = val
        yield row


def check_path(s):
    require(re.fullmatch(r"[\w+@./-]+", s, re.ASCII) and
            all(c not in ("", ".", "..") for c in s.split("/")), "Invalid certificate path")
    return s


def platform_key(cert):
    require(cert.startswith(SECURITY) and cert.endswith(".x509.pem"), "Invalid system certificate")
    name = cert[len(SECURITY):-len(".x509.pem")]
    if name == "testkey":
        name = "releasekey"
    require(name in PLATFORM, "Unknown Android key " + name)
    return name


def plan_for(meta, direct, embedded):
    """Retain intentional shared signers, including APKs inside APEX payloads."""
    certs = set(PLATFORM)
    raw = {"avb-" + part for part in AVB}
    aliases, apex, paths, packages = {}, {}, {}, {}

    def alias(path, kind):
        check_path(path)
        name = kind + "-" + hashlib.sha256(path.encode()).hexdigest()[:24]
        require(aliases.setdefault(name, path) == path, "Signing alias collision")
        return name

    for row in items((meta / "apexkeys.txt").read_text()):
        name = row["name"]
        require(re.fullmatch(r"[\w.-]+\.apex", name) and name not in apex, "Unexpected APEX")
        cert, payload = row["container_certificate"], row["private_key"]
        if cert == PRESIGNED or payload == PRESIGNED:
            require(cert == payload == PRESIGNED, "Partial APEX key override")
            apex[name] = PRESIGNED
            continue
        container = platform_key(cert) if cert.startswith(SECURITY) else alias(cert, "container")
        certs.add(container)
        key = alias(payload, "payload")
        raw.add(key)
        apex[name] = {"container": container, "payload": key}
    for row in items((meta / "apkcerts.txt").read_text()):
        paths.setdefault(row["name"], set()).add(row["certificate"])
    require("com.android.adbd.apex" in apex and "com.android.virt.apex" in apex,
            "Missing core APEX modules")
    custom = {}
    require(not direct.intersection(embedded), "Duplicate APK inside and outside an APEX")
    for name in sorted(direct | embedded):
        options = paths.get(name, set())
        require(len(options) == 1, f"Missing or ambiguous signer for {name}")
        cert, = options
        if cert == PRESIGNED:
            packages[name] = PRESIGNED
        elif cert.startswith(SECURITY):
            packages[name] = platform_key(cert)
        else:
            require(name in embedded and cert.startswith("packages/modules/") and
                    cert.endswith(".x509.pem"), f"Unexpected app signer for {name}")
            check_path(cert)
            key = next((k for k, src in aliases.items() if cert == src), None)
            if not key:
                key = alias(cert, "apk")
            certs.add(key)
            custom[cert] = key
            packages[name] = key
    return {"schema": 1, "certs": sorted(certs), "raw": sorted(raw), "apex": apex,
            "packages": packages, "embedded": sorted(embedded), "custom": custom}


def inspect(tree, host, env, temp):
    """Inventory only installed containers and the apps that will be re-signed."""
    bin_dir = host / "bin"
    direct, embedded, modules = set(), set(), set()
    info = {r["name"]: r for r in items((tree / "META/apexkeys.txt").read_text())}
    for path in sorted(tree.rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        if path.name.endswith((".apk", ".apk.gz")):
            direct.add(path.name.removesuffix(".gz"))
        if path.suffix not in (".apex", ".capex"):
            continue
        name = path.name.replace(".capex", ".apex")
        require(name in info and name not in modules, "Unexpected APEX " + name)
        modules.add(name)
        if info[name]["private_key"] == PRESIGNED:
            continue
        with tempfile.TemporaryDirectory(dir=temp) as tmp:
            dest = Path(tmp) / "extracted"
            subprocess.run([bin_dir / "deapexer", "--debugfs_path", bin_dir / "debugfs_static",
                            "--fsckerofs_path", bin_dir / "fsck.erofs", "extract", path, dest],
                           cwd=tmp, env=env, check=True, stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL)
            for apk in dest.rglob("*.apk"):
                require(apk.resolve() == apk and apk.is_file(), "Unexpected APEX member")
                embedded.add(apk.name)
    require(modules == set(info) and embedded, "Incomplete container inventory")
    return plan_for(tree / "META", direct, embedded)


def store_path(name):
    require(re.fullmatch("[a-z][a-z0-9-]{0,47}", name), "Choose a short lower-case key name")
    base = Path.home().resolve() / ".local/share/mojito-community/identities"
    require(base.resolve() == base and not any((p / ".git").exists() or (p / ".repo").exists()
            for p in (base, *base.parents)), "Identity store must be outside source control")
    return base / name


def _check_mode(path, directory=False):
    st = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    require(path.resolve() == path and kind(st.st_mode) and st.st_uid == os.getuid()
            and not st.st_mode & 0o077 and (directory or st.st_nlink == 1),
            f"Unsafe key permissions or link on {path.name}")


def _openssl(*args, data=None):
    return subprocess.run(["openssl", *args], check=True, input=data, stdout=subprocess.PIPE,
                          env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"}).stdout


def _pair_check(store, key, cert):
    if cert:
        pub = store / (key + ".x509.pem")
        private = store / (key + ".pk8")
        for p in (pub, private):
            _check_mode(p)
        expected = _openssl("x509", "-in", pub, "-pubkey", "-noout")
        actual = _openssl("pkey", "-inform", "DER", "-in", private, "-pubout")
    else:
        pub = store / (key + ".pub")
        private = store / (key + ".pem")
        for p in (pub, private):
            _check_mode(p)
        expected = pub.read_bytes()
        actual = _openssl("pkey", "-in", private, "-pubout")
    require(actual == expected, "Unmatched signing key " + key)
    return digest(pub)


def _new_pair(store, key, cert):
    require(re.fullmatch(r"[a-z0-9_-]+", key), "Invalid signing alias")
    if cert:
        private = _openssl("genrsa", "2048")
        _openssl("req", "-new", "-x509", "-sha256", "-key", "/dev/stdin", "-days", "10000",
                 "-subj", "/O=Mojito Community/CN=TB522FU " + key,
                 "-out", store / (key + ".x509.pem"), data=private)
        _openssl("pkcs8", "-topk8", "-outform", "DER", "-nocrypt",
                 "-out", store / (key + ".pk8"), data=private)
    else:
        p = store / (key + ".pem")
        _openssl("genrsa", "-out", p, "4096")
        _openssl("pkey", "-in", p, "-check", "-noout")
        (store / (key + ".pub")).write_bytes(_openssl("pkey", "-in", p, "-pubout"))
    return _pair_check(store, key, cert)


def create(name, plan):
    """Exclusive create. An interrupted identity is never reused automatically."""
    store = store_path(name)
    old = os.umask(0o077)
    try:
        store.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        _check_mode(store.parent, True)
        store.mkdir(mode=0o700)
        pins = {}
        for group in ("certs", "raw"):
            for k in plan[group]:
                require(k not in pins, "Duplicate signing alias")
                pins[k] = _new_pair(store, k, group == "certs")
        require(len(set(pins.values())) == len(pins), "Duplicate signing identities")
        with (store / "identity.json").open("xb") as fd:
            fd.write(canonical(pins))
        return store
    finally:
        os.umask(old)


def check(name, plan):
    store = store_path(name)
    _check_mode(store.parent, True)
    _check_mode(store, True)
    pinfile = store / "identity.json"
    _check_mode(pinfile)
    pins = unique_json(pinfile.read_bytes())
    for group in ("certs", "raw"):
        for k in plan[group]:
            require(re.fullmatch("[a-z0-9_-]+", k), "Invalid signing alias")
            require(k in pins and pins[k] == _pair_check(store, k, group == "certs"),
                    "Key unavailable or changed: " + k)
    require(len(set(pins.values())) == len(pins), "Duplicate public identities")
    return store


def args(plan, store, pvmfw):
    result = ["--replace_ota_keys", "--default_key_mappings", str(store)]
    for key in PLATFORM:
        result.extend(["--key_mapping", f"{SECURITY}{key}={store / key}"])
    for source, key in sorted(plan["custom"].items()):
        check_path(source)
        result.extend(["--key_mapping", source.removesuffix(".x509.pem") + "=" + str(store / key)])
    for name, row in sorted(plan["apex"].items()):
        if row == PRESIGNED:
            continue
        result.extend(["--extra_apks", name + "=" + str(store / row["container"]),
                       "--extra_apex_payload_key", name + "=" + str(store / (row["payload"] + ".pem"))])
    for part in AVB:
        result.extend([f"--avb_{part}_key", str(store / f"avb-{part}.pem"),
                       f"--avb_{part}_algorithm", "SHA256_RSA4096"])
    result.extend(["--avb_vbmeta_system_extra_args", "--include_descriptors_from_image " + str(pvmfw)])
    return result
