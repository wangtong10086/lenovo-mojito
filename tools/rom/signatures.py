# SPDX-License-Identifier: Apache-2.0
"""Export public signatures and bind them to identical AOSP build inputs."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess

from identity import AVB, require, digest

TOOLS = Path(__file__).resolve().parents[1] / "signing"
PLATFORM_APKS = {"CneApp.apk", "TrustZoneAccessService.apk", "CACertService.apk",
                 "daxService.apk", "com.qualcomm.qti.gpudrivers.sun.api35.apk"}


def _avb_response(image, public):
    # Android's AvbFooter and AvbVBMetaImageHeader are big-endian. These
    # records contain only digests, descriptors, signature and public data.
    with image.open("rb") as f:
        if not image.name.startswith("vbmeta"):
            f.seek(-64, os.SEEK_END)
            magic, major, _, original, offset, size = struct.unpack(">4sIIQQQ", f.read(36))
            require(magic == b"AVBf" and major == 1 and original <= offset and
                    offset + size <= image.stat().st_size - 64, "Invalid AVB footer")
            f.seek(offset)
        header = f.read(256)
        fields = struct.unpack_from(">4sIIQQIQQQQ", header)
        magic, major, _, auth_len, aux_len, alg, h, n, s, m = fields
        require(magic == b"AVB0" and major == 1 and alg == 2 and n == 32 and m == 512
                and h + n <= s and s + m <= auth_len <= 65536 and aux_len <= 1 << 20,
                "Expected a SHA256_RSA4096 public AVB record")
        auth, aux = f.read(auth_len), f.read(aux_len)
    record = header + aux
    expected = auth[h:h+n]
    require(hashlib.sha256(record).digest() == expected, "AVB header digest mismatch")
    sig = public.with_suffix(".sig")
    sig.write_bytes(auth[s:s+m])
    subprocess.run(["openssl", "dgst", "-sha256", "-verify", public, "-signature", sig],
                   input=record, check=True, stdout=subprocess.DEVNULL)
    public.with_suffix(".sha256").write_text(expected.hex() + "\n")


def public_avb(images, store, path):
    path.mkdir()
    for name in AVB:
        src = store / f"avb-{name}.pub"
        dest = path / src.name
        require(src.read_bytes().startswith(b"-----BEGIN PUBLIC KEY-----"), "Not a public key")
        shutil.copyfile(src, dest)
        _avb_response(images / (name + ".img"), dest)


def public_misc(text, store, firmware):
    """Relocate the signing metadata without exposing the publisher's filesystem."""
    out = {}
    for line in text.splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, value = line.split("=", 1)
        require(name not in out, "Ambiguous target-files metadata")
        out[name] = value
    for part in AVB:
        key = f"avb_{part}_key_path"
        require(out[key] == str(store / f"avb-{part}.pem") and
                out[f"avb_{part}_algorithm"] == "SHA256_RSA4096", "Unexpected AVB signer")
        out[key] = f"@PUBLIC@/avb-{part}.pub"
        field = f"avb_{part}_args" if part.startswith("vbmeta") else f"avb_{part}_add_hash_footer_args"
        require("--signing_helper" not in out[field], "Unexpected external signer")
        out[field] += " --signing_helper @AVB_HELPER@"
    arg = "--include_descriptors_from_image " + str(firmware)
    key = "avb_vbmeta_system_args"
    require(out[key].count("--include_descriptors_from_image") == 1 and
            re.search(r"(?:^|\s)" + re.escape(arg) + r"(?=\s|$)", out[key]),
            "Missing or conflicting firmware descriptor")
    out[key] = out[key].replace(arg, "--include_descriptors_from_image @FIRMWARE@")
    out["default_system_dev_certificate"] = "releasekey"
    text = "".join(f"{k}={v}\n" for k, v in sorted(out.items()))
    require(str(store) not in text and str(firmware) not in text, "Unrelocated build path")
    return text


def configure(text, public, firmware, helper=None):
    for part in AVB:
        require(f"avb_{part}_key_path=@PUBLIC@/avb-{part}.pub\n" in text, "Missing public key")
    for var, path in (("@PUBLIC@", public), ("@FIRMWARE@", firmware),
                      ("@AVB_HELPER@", helper or (TOOLS / "avb-response.py"))):
        require(var in text and re.fullmatch(r"[/A-Za-z0-9_+.-]+", str(path)),
                f"Use a simple Linux work path without spaces for {var}")
        text = text.replace(var, str(path))
    return text


class ApkService:
    """SignApk uses its normal keystore interface with a request-specific response."""
    def __init__(self, host, env, work, responses, store=None):
        self.host, self.env, self.work = host, env, work
        self.responses, self.store = responses, store
        self.classes = work / "jca"
        self.classes.mkdir()
        if store is not None:
            self.responses.mkdir()
            shutil.copyfile(store / "platform.x509.pem", responses / "platform.x509.pem")
        self.cert = self.responses / "platform.x509.pem"
        require(self.cert.read_bytes().startswith(b"-----BEGIN CERTIFICATE-----"),
                "Missing platform certificate")
        subprocess.run(["javac", "-proc:none", "-d", self.classes,
                        TOOLS / "MojitoSignatures.java"], cwd=work, env=env, check=True)

    def sign(self, source, target, expected):
        require(source.name in PLATFORM_APKS and not target.exists()
                and not target.is_symlink(), "Unexpected factory signing request")
        badging = subprocess.check_output([self.host / "bin/aapt2", "dump", "badging", source],
                                          cwd=self.work, env=self.env, text=True)
        match = re.search(r"^minSdkVersion:'(35|37)'$", badging, re.M)
        require(match, "Unsupported APK input")
        cmd = ["java", "-Djava.library.path=" + str(self.host / "lib64")]
        if self.store is not None:
            cmd.append("-Dmojito.publisher.pk8=" + str(self.store / "platform.pk8"))
        cmd.extend(["-cp", f"{self.classes}:{self.host}/framework/signapk.jar",
                    "com.android.signapk.SignApk", "-providerClass", "community.mojito.MojitoSignatures",
                    "-providerArg", self.responses, "-loadPrivateKeysFromKeyStore", "MOJITO",
                    "--min-sdk-version", match[1], self.cert, "platform", source, target])
        subprocess.run(cmd, cwd=self.work, env=self.env, check=True)
        require(digest(target) == expected, f"Non-reproducible platform signature on {source.name}")
