#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fail closed on a changed TB522FU GKI ABI, trust anchor or module set."""
import argparse
import hashlib
import re
import struct
import subprocess
import tempfile
from collections import defaultdict
from pathlib import Path

from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[1]
STOCK = "d1fdadaf8a270a6a64585f2d8ba50a5b8c2f67a5962dbc6d51417bf969435e2b"
PUBLIC = "3aa0179c678921b77fde02a9e1bf9baf2bd5e2a24fc52fb3aae3a936305d7a9a"
STOCK_BTF = "7ce9f949af61faa4bc4a98b5143272489f8efdb657ee881c87cc5402328043f0"
STOCK_KSYM_OFFSET = 0x16CD1D0
STOCK_KCRC_OFFSET = 0x16E8434
STOCK_N_PUB = 3471
STOCK_N_GPL = 5796
STOCK_EXPORTS_SHA256 = "a1d4ba9a6c71b55aec7761bff312bf4364496a268924c2b24dd740abd06d5c84"
SIG = b"~Module signature appended~\n"

EXPECTED_ADDED_CONFIGS = {
    "CONFIG_BRIDGE_NETFILTER": "y",
    "CONFIG_IPC_NS": "y",
    "CONFIG_IPVLAN": "y",
    "CONFIG_MACVLAN": "y",
    "CONFIG_NETFILTER_FAMILY_BRIDGE": "y",
    "CONFIG_NETFILTER_XT_MATCH_ADDRTYPE": "y",
    "CONFIG_NETFILTER_XT_TARGET_CHECKSUM": "y",
    "CONFIG_NF_TABLES": "y",
    "CONFIG_NF_TABLES_INET": "y",
    "CONFIG_NF_TABLES_IPV4": "y",
    "CONFIG_NF_TABLES_IPV6": "y",
    "CONFIG_NFT_COMPAT": "y",
    "CONFIG_NFT_CT": "y",
    "CONFIG_NFT_FIB": "y",
    "CONFIG_NFT_FIB_INET": "y",
    "CONFIG_NFT_FIB_IPV4": "y",
    "CONFIG_NFT_FIB_IPV6": "y",
    "CONFIG_NFT_HASH": "y",
    "CONFIG_NFT_LIMIT": "y",
    "CONFIG_NFT_LOG": "y",
    "CONFIG_NFT_MASQ": "y",
    "CONFIG_NFT_NAT": "y",
    "CONFIG_NFT_REDIR": "y",
    "CONFIG_NFT_REJECT": "y",
    "CONFIG_NFT_REJECT_INET": "y",
    "CONFIG_NFT_REJECT_IPV4": "y",
    "CONFIG_NFT_REJECT_IPV6": "y",
    "CONFIG_PID_NS": "y",
    "CONFIG_POSIX_MQUEUE": "y",
    "CONFIG_POSIX_MQUEUE_SYSCTL": "y",
    "CONFIG_SECURITY_LANDLOCK": "y",
    "CONFIG_SECURITY_PATH": "y",
    "CONFIG_TMPFS_POSIX_ACL": "y",
    "CONFIG_TMPFS_XATTR": "y",
    "CONFIG_USER_NS": "y",
    "CONFIG_VHOST_NET": "y",
    "CONFIG_VXLAN": "y",
}

# Purely additive exports activated when CONFIG_USER_NS turns inline helpers in
# include/linux/uidgid.h into out-of-line functions called by in-tree =m modules
# (9pnet, bluetooth, tipc) under CONFIG_TRIM_UNUSED_KSYMS.
ALLOWED_ADDED_EXPORTS = {
    "from_kgid",
    "from_kgid_munged",
    "from_kuid",
    "from_kuid_munged",
    "make_kgid",
    "make_kuid",
    "__put_user_ns",
}

# Kernel-internal BTF records absent from android/abi_gki_aarch64.stg
# (defined=False, mentioned=False) and referenced by 0 of the 715 stock modules.
ALLOWED_INTERNAL_BTF_CHANGES = {
    (4, "br_input_skb_cb"),
    (4, "net_bridge"),
    (4, "nf_queue_entry"),
    (4, "security_hook_heads"),
    (5, "security_list_options"),
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def parse_active_config(raw):
    cfg = {}
    for line in raw.decode().splitlines():
        m = re.match(r"^(CONFIG_[A-Za-z0-9_]+)=(.+)$", line)
        if m:
            cfg[m.group(1)] = m.group(2)
    return cfg


def stock_btf(image):
    """Extract the base BTF from the pinned Image, even after the tablet has upgraded."""
    header = struct.pack("<HBBII", 0xEB9F, 1, 0, 24, 0)
    start = image.index(header)
    require(image.count(header) == 1, "ambiguous stock BTF header")
    types, strings, length = struct.unpack_from("<III", image, start + 12)
    require(types == strings, "noncontiguous stock BTF")
    data = image[start:start + 24 + strings + length]
    require(sha(data) == STOCK_BTF, "stock BTF differs from the shipping kernel")
    return data


def stock_exports(image):
    """Extract all 9,267 stock (name -> (is_gpl, crc)) directly from pinned Image."""
    total = STOCK_N_PUB + STOCK_N_GPL
    rows = []
    symbols = {}
    for i in range(total):
        p = STOCK_KSYM_OFFSET + i * 12 + 4
        start = p + struct.unpack_from("<i", image, p)[0]
        name = image[start:image.index(0, start)].decode()
        crc = struct.unpack_from("<I", image, STOCK_KCRC_OFFSET + i * 4)[0]
        is_gpl = i >= STOCK_N_PUB
        rows.append(f"{name} {int(is_gpl)} {crc:08x}")
        symbols[name] = (is_gpl, crc)
    require(sha("\n".join(rows).encode()) == STOCK_EXPORTS_SHA256,
            "stock export table digest mismatch")
    require(len(symbols) == total, "duplicate stock export")
    return symbols


def candidate_exports(elf, new_image):
    """Extract candidate (name -> (is_gpl, crc)) from vmlinux and verify in Image."""
    pub = elf.get_section_by_name("__ksymtab")
    gpl = elf.get_section_by_name("__ksymtab_gpl")
    crc_pub = elf.get_section_by_name("__kcrctab").data()
    crc_gpl = elf.get_section_by_name("__kcrctab_gpl").data()
    names = elf.get_section_by_name("__ksymtab_strings").data()
    n_pub = len(pub.data()) // 12
    n_gpl = len(gpl.data()) // 12
    n = n_pub + n_gpl
    crc = crc_pub + crc_gpl
    require(len(crc) == n * 4, "kcrctab length mismatch")
    require(new_image.count(crc + names) == 1, "candidate CRC/string table not uniquely in Image")
    base = new_image.index(crc + names) - n * 12
    symbols = {}
    for i in range(n):
        p = base + i * 12 + 4
        start = p + struct.unpack_from("<i", new_image, p)[0]
        name = new_image[start:new_image.index(0, start)].decode()
        symbols[name] = (i >= n_pub, struct.unpack_from("<I", crc, i * 4)[0])
    require(len(symbols) == n, "duplicate candidate export")
    return symbols


def layouts(data):
    """Read BTF v1 record sizes, field names and bit offsets, ignoring type IDs."""
    magic, version, _, hdr, start, size, strings, length = struct.unpack_from("<HBBIIIII", data)
    require((magic, version) == (0xEB9F, 1), "expected little-endian BTF v1")
    pool = data[hdr + strings:hdr + strings + length]

    def name(offset):
        return pool[offset:pool.index(0, offset)].decode()

    pos = hdr + start
    result = defaultdict(set)
    # Additional bytes per record (fixed, per element) by BTF_KIND.
    extra = {
        1: (4, 0), 3: (12, 0), 4: (0, 12), 5: (0, 12), 6: (0, 8),
        13: (0, 8), 14: (4, 0), 15: (0, 12), 17: (4, 0), 19: (0, 12)
    }
    while pos < hdr + start + size:
        offset, info, value = struct.unpack_from("<III", data, pos)
        pos += 12
        kind, count = (info >> 24) & 31, info & 0xFFFF
        require(1 <= kind <= 19, f"unrecognized BTF kind {kind}")
        if kind in (4, 5) and offset:
            members = []
            for i in range(count):
                field, _, bit = struct.unpack_from("<III", data, pos + i * 12)
                members.append((name(field), bit))
            result[(kind, name(offset))].add((value, tuple(members)))
        fixed, each = extra.get(kind, (0, 0))
        pos += fixed + each * count
    require(pos == hdr + start + size, "invalid BTF record size")
    return result


def check_skb_ext_padding(stock_rec, new_rec):
    """Verify skb_ext keeps size=8 and every stock field offset verbatim."""
    require(len(stock_rec) == 1 and len(new_rec) == 1, "ambiguous skb_ext BTF")
    s_sz, s_mems = next(iter(stock_rec))
    n_sz, n_mems = next(iter(new_rec))
    require(s_sz == 8 and n_sz == 8, f"skb_ext size changed: {s_sz} -> {n_sz}")
    extra = [m for m in n_mems if m not in s_mems]
    missing = [m for m in s_mems if m not in n_mems]
    require(not missing and extra == [("bridge_nf_offset", 48)],
            f"unexpected skb_ext layout diff: missing={missing} extra={extra}")


def check_gki(work):
    out = work / "pid"
    stock = (ROOT / "Image").read_bytes()
    require(sha(stock) == STOCK, "wrong boot kernel")
    new = (out / "arch/arm64/boot/Image").read_bytes()
    cert = (out / "certs/signing_key.x509").read_bytes()
    require(sha(cert) == PUBLIC and cert in stock and cert in new, "module trust anchor")
    extract = work / "common/scripts/extract-ikconfig"
    old_cfg, new_cfg = [parse_active_config(subprocess.check_output([extract, p]))
                        for p in (ROOT / "Image", out / "arch/arm64/boot/Image")]
    require(not {"CONFIG_IP6_NF_NAT", "CONFIG_IP6_NF_TARGET_MASQUERADE"} & new_cfg.keys(),
            "FCM 202404 prohibits legacy ip6tables NAT")
    removed = sorted(set(old_cfg) - set(new_cfg))
    changed = {k: (old_cfg[k], new_cfg[k]) for k in set(old_cfg) & set(new_cfg)
               if old_cfg[k] != new_cfg[k]}
    added = {k: new_cfg[k] for k in sorted(set(new_cfg) - set(old_cfg))}
    require(not removed, f"stock configs disabled: {removed}")
    require(changed == {"CONFIG_MODULE_SIG_KEY": ('"certs/signing_key.pem"', '"gki-public.pem"')},
            f"unexpected changed configs: {changed}")
    require(added == EXPECTED_ADDED_CONFIGS,
            f"unexpected added configs: extra={sorted(set(added)-set(EXPECTED_ADDED_CONFIGS))} "
            f"missing={sorted(set(EXPECTED_ADDED_CONFIGS)-set(added))}")
    print(f"Kernel config: 0 removed, 1 trust-key change, {len(added)} audited additions (exact match)")

    stock_sym = stock_exports(stock)
    with (out / "vmlinux").open("rb") as file:
        elf = ELFFile(file)
        new_sym = candidate_exports(elf, new)
        current = elf.get_section_by_name(".BTF").data()

    missing_syms = [k for k in stock_sym if k not in new_sym]
    crc_mismatches = [(k, hex(stock_sym[k][1]), hex(new_sym[k][1]))
                      for k in stock_sym if k in new_sym and stock_sym[k][1] != new_sym[k][1]]
    tbl_mismatches = [k for k in stock_sym if k in new_sym and stock_sym[k][0] != new_sym[k][0]]
    added_syms = sorted(set(new_sym) - set(stock_sym))
    unexpected_added = [k for k in added_syms if k not in ALLOWED_ADDED_EXPORTS]
    require(not missing_syms, f"missing stock exports: {missing_syms[:10]}")
    require(not crc_mismatches, f"changed stock export CRCs ({len(crc_mismatches)}): {crc_mismatches[:10]}")
    require(not tbl_mismatches, f"changed stock export public/GPL table: {tbl_mismatches[:10]}")
    require(not unexpected_added, f"unexpected added exports: {unexpected_added[:10]}")
    print(f"Exported symbols: {len(stock_sym)}/{len(stock_sym)} stock names, CRCs and public/GPL tables matched; "
          f"+{len(added_syms)} additive USER_NS helpers {added_syms}")

    original = stock_btf(stock)
    require(original in stock and current in new, "BTF not from these kernels")
    a, b = layouts(original), layouts(current)
    changes = [key for key in a if a[key] != b.get(key)]
    unexpected_btf = []
    audited_btf = []
    for key in changes:
        if key == (4, "skb_ext"):
            check_skb_ext_padding(a[key], b.get(key, set()))
            audited_btf.append("skb_ext(padding@48,size=8)")
        elif key in ALLOWED_INTERNAL_BTF_CHANGES and key in b:
            audited_btf.append(key[1])
        else:
            unexpected_btf.append(key)
    print(f"BTF: {len(a)} stock named records, {len(b)} candidate, "
          f"audited non-ABI={audited_btf}, unexpected={unexpected_btf[:12]}")
    require(not unexpected_btf, f"unexpected BTF layout diffs: {unexpected_btf[:12]}")
    return {k: v[1] for k, v in new_sym.items()}


def verify_signature(file, data, pem):
    require(data.endswith(SIG), f"missing signature on {file}")
    header = len(data) - len(SIG) - 12
    alg, digest, kind, signer, key, size = struct.unpack_from(">BBBBB3xI", data, header)
    require((alg, digest, kind, signer, key) == (0, 0, 2, 0, 0) and 0 < size < header,
            f"invalid signature format on {file}")
    with tempfile.TemporaryDirectory() as work:
        payload = Path(work) / "module"
        payload.write_bytes(data[:header - size])
        result = subprocess.run(["openssl", "cms", "-verify", "-nointern", "-noverify",
                                 "-binary", "-inform", "DER", "-certfile", pem,
                                 "-content", payload, "-out", "/dev/null"],
                                input=data[header - size:header], capture_output=True, check=False)
        require(not result.returncode, f"{file}: {result.stderr.decode().strip()}")


def check_modules(work, exported):
    pem = work / "pid/gki-public.pem"
    der = subprocess.check_output(["openssl", "x509", "-in", pem, "-outform", "DER"])
    require(sha(der) == PUBLIC, "not the stock module certificate")
    signed = 0
    imports = []
    files = {}
    release = (work / "pid/include/config/kernel.release").read_text().strip()
    local_module = ROOT / "vendor_dlkm/mojito_video_busy.ko"
    require(local_module.is_file() and not local_module.is_symlink(),
            "missing workstation video statistics module")
    for part, expected in (("system_dlkm", 95), ("vendor_dlkm", 298), ("vendor_ramdisk", 323)):
        mods = sorted((ROOT / part).glob("*.ko"))
        require(len(mods) == expected, f"unexpected module count in {part}")
        for path in mods:
            if path == local_module:
                vermagic = subprocess.check_output(
                    ["modinfo", "-F", "vermagic", path], text=True).split()
                require(vermagic and vermagic[0] == release and "modversions" in vermagic,
                        "rebuild mojito_video_busy.ko for the selected Image-pidns")
            data = path.read_bytes()
            require(data.startswith(b"\x7fELF"), f"not ELF: {path}")
            files[part + "/" + path.name] = sha(data)
            if part == "system_dlkm":
                verify_signature(path, data, pem)
                signed += 1
            with path.open("rb") as f:
                elf = ELFFile(f)
                require(elf.header.e_machine == "EM_AARCH64", f"architecture: {path}")
                meta = elf.get_section_by_name(".modinfo").data().split(b"\0")
                magic = next(v.split(maxsplit=1)[1].strip() for v in meta
                             if v.startswith(b"vermagic="))
                require(magic == b"SMP preempt mod_unload modversions aarch64", f"vermagic: {path}")
                versions = elf.get_section_by_name("__versions").data()
                require(versions and len(versions) % 64 == 0, f"bad __versions on {path}")
                for crc, name in struct.iter_unpack("<Q56s", versions):
                    imports.append((path.name, name.split(b"\0", 1)[0].decode(), crc))
                if not any(elf.get_section_by_name(sym) for sym in ("__ksymtab", "__ksymtab_gpl")):
                    continue
            # Providers outside vmlinux include both GKI DLKM and Lenovo modules.
            lines = subprocess.check_output(["modprobe", "--show-exports", path], text=True)
            for line in lines.splitlines():
                crc, name = line.split()
                require(exported.setdefault(name, int(crc, 16)) == int(crc, 16),
                        f"conflicting providers of {name}")
    bad = [(p, name, hex(c), exported.get(name)) for p, name, c in imports if exported.get(name) != c]
    print(f"Modules: {len(files)} ({len(files) - 1} stock, 1 workstation), "
          f"CMS signatures: {signed}, version requirements: {len(imports)}, "
          f"unresolved or changed: {len(bad)}")
    require(not bad, f"module ABI: {bad[:15]}")
    return files


def check_live(work, hashes, files):
    live = {}
    for line in hashes.read_text().splitlines():
        digest, path = line.split()
        name = path.lstrip("/").replace("/lib/modules/", "/")
        live[name] = digest
    for module in (work / "live-vendor/lib/modules").glob("*.ko"):
        live["vendor_ramdisk/" + module.name] = sha(module.read_bytes())
    # R42.2 includes an unused artifact-viewer HTML document, not an ELF.
    # CONFIG_TLS=n and neither the load lists nor any real module require it.
    item = "system_dlkm/tls.ko"
    if live.get(item) == "7c55baf9fbe9eebade9e93c596d1207deae1bca852bfee75a480b59049f898c4":
        require(b"# CONFIG_TLS is not set" in (work / "pid/.config").read_bytes(), "TLS enabled")
        print("R42.2: ignoring known unused HTML placeholder system_dlkm/tls.ko")
        del live[item]
    diff = set(live.items()) ^ set(files.items())
    require(not diff, f"live module hashes differ: {sorted(diff)[:5]}")
    print(f"All {len(files)} module hashes match live vendor_boot, vendor_dlkm and system_dlkm")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("--live-hashes", type=Path)
    args = parser.parse_args()
    work = args.work.resolve()
    files = check_modules(work, check_gki(work))
    if args.live_hashes:
        check_live(work, args.live_hashes, files)
    print("OK")


if __name__ == "__main__":
    main()
