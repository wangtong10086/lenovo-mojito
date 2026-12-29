# SPDX-License-Identifier: Apache-2.0
"""Offline checks on source selection and the reviewed metadata, using small temporary files."""
import hashlib
import io
import json
from pathlib import Path
import runpy
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/rom"))
import assembly
import bundle
import source_archives
import source_checkout

DEBIAN = runpy.run_path(str(ROOT / "workstation/tools/debian-inputs"))
UPSTREAM = runpy.run_path(str(ROOT / "tools/verify-patches-online.py"))
CHECK_DEX = runpy.run_path(str(ROOT / "tools/check-dex.py"))
PREPARE = runpy.run_path(str(ROOT / "tools/prepare-source.py"))
REVIEW = runpy.run_path(str(ROOT / "tools/review-sources.py"))
GUEST = runpy.run_path(str(ROOT / "tools/smoke-guest"))
DARLING = runpy.run_path(str(ROOT / "workstation/tools/verify-darling"))
LOCK = ROOT / "workstation/locks/debian-packages.json"


class MachOLoaderPaths(unittest.TestCase):
    def image(self, path, *, order="<", wide=True):
        name = path + b"\0"
        width = (12 + len(name) + 7) & ~7
        command = struct.pack(order + "III", 0x8000001c, width, 12) + name.ljust(width - 12, b"\0")
        header = struct.pack(order + "7I", 0xfeedfacf if wide else 0xfeedface, 7, 3, 6, 1, width, 0)
        return header + (bytes(4) if wide else b"") + command

    def test_only_load_commands(self):
        data = self.image(b"@loader_path/../lib") + b"/work/build-arm64/debug-info"
        DARLING["check_load_paths"](data, "allowed")

    def test_other_slice_can_fail(self):
        a = self.image(b"/usr/lib")
        b = self.image(b"/usr/lib:/work/build-x86/tmp", wide=False, order=">")
        fat = (struct.pack(">II", 0xcafebabe, 2) + struct.pack(">5I", 7, 3, 48, len(a), 0)
               + struct.pack(">5I", 18, 0, 48 + len(a), len(b), 0) + a + b)
        with self.assertRaisesRegex(ValueError, "build-only"):
            DARLING["check_load_paths"](fat, "fat")

    def test_truncated_command(self):
        with self.assertRaisesRegex(ValueError, "load table"):
            DARLING["check_load_paths"](self.image(b"@rpath")[:-1], "truncated")


class CheckoutReview(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.top = Path(tmp.name).resolve()
        p = self.top / "example"
        p.mkdir()
        self.project = p
        source_checkout.git(p, "init", "-q", "-b", "mojito")
        (p / ".gitattributes").write_bytes(b"*.txt text eol=crlf\n")
        (p / "line.txt").write_bytes(b"text\r\n")
        (p / "plain").write_bytes(b"plain\n")
        (p / "exe").write_bytes(b"#!/bin/sh\n")
        (p / "exe").chmod(0o755)
        (p / "alias").symlink_to("plain")
        source_checkout.git(p, "add", "--", ".")
        revision = source_checkout.git(p, "write-tree").decode().strip()
        self.node = ElementTree.Element("project", name="example", revision=revision)
        ElementTree.SubElement(self.node, "linkfile", src="exe", dest="link")
        ElementTree.SubElement(self.node, "copyfile", src="plain", dest="copy")
        (self.top / "link").symlink_to("example/exe")
        (self.top / "copy").write_bytes(b"plain\n")

    def review(self):
        return source_checkout.check(self.top, self.top, [self.node], PREPARE, set())

    def test_full_checkout(self):
        (self.top / "out").mkdir()
        (self.top / "out/ignored").touch()
        self.assertEqual(dict(self.review()), dict(regular=4, crlf=1, symlinks=1, linkfile=1, copyfile=1))

    def test_content_drift(self):
        (self.project / "line.txt").write_bytes(b"changed\r\n")
        with self.assertRaisesRegex(ValueError, "Content differs"):
            self.review()

    def test_unapproved_eol(self):
        (self.project / "plain").write_bytes(b"plain\r\n")
        with self.assertRaisesRegex(ValueError, "Content differs"):
            self.review()

    def test_mode_drift(self):
        (self.project / "exe").chmod(0o644)
        with self.assertRaisesRegex(ValueError, "Changed file mode"):
            self.review()

    def test_missing(self):
        (self.project / "plain").unlink()
        with self.assertRaisesRegex(ValueError, "Missing or repeated"):
            self.review()

    def test_extra(self):
        (self.project / "untracked").touch()
        with self.assertRaisesRegex(ValueError, "unexpected checkout files"):
            self.review()

    def test_changed_link(self):
        alias = self.project / "alias"
        alias.unlink()
        alias.symlink_to("exe")
        with self.assertRaisesRegex(ValueError, "Changed symlink"):
            self.review()

    def test_repo_copy(self):
        (self.top / "copy").write_bytes(b"local")
        with self.assertRaisesRegex(ValueError, "Changed Repo copy"):
            self.review()


class HeaderInventory(unittest.TestCase):
    def test_header_members(self):
        name = "usr/include/linux/test.h"
        content = b"/* header */\n"
        expected = {name: hashlib.sha256(content).hexdigest()}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "headers.tar.gz"
            for files in ([name], [name, name], [], ["../test.h"]):
                with tarfile.open(path, "w:gz") as archive:
                    for filename in files:
                        entry = tarfile.TarInfo(filename)
                        entry.size = len(content)
                        archive.addfile(entry, io.BytesIO(content))
                if files == [name]:
                    REVIEW["check_headers"](path, expected)
                    with self.assertRaisesRegex(ValueError, "Changed UAPI"):
                        REVIEW["check_headers"](path, {name: "0" * 64})
                else:
                    with self.subTest(members=files), self.assertRaises(ValueError):
                        REVIEW["check_headers"](path, expected)

    def test_undeclared_overlay(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            folder = root / "device/lenovo/mojito"
            folder.mkdir(parents=True)
            path = folder / "extra.txt"
            path.write_bytes(b"unrelated")
            with self.assertRaisesRegex(ValueError, "Unexpected overlay file"):
                REVIEW["check_inputs"](root, set())
            path.unlink()
            path.symlink_to("absent")
            with self.assertRaisesRegex(ValueError, "Unexpected symlink"):
                REVIEW["check_inputs"](root, set())
            path.unlink()
            with self.assertRaisesRegex(ValueError, "Missing overlay files"):
                REVIEW["check_inputs"](root, set())


class AndroidOrigins(unittest.TestCase):
    def test_public_manifest_is_independent_of_repo_client(self):
        with tempfile.TemporaryDirectory() as d:
            top = Path(d).resolve()
            private = top / ".repo/local_manifests/extra.xml"
            private.parent.mkdir(parents=True)
            private.write_bytes(b"not part of the public product")
            PREPARE["prepare"](top, [])
            exported = top / "device/lenovo/mojito/community_sources.xml"
            self.assertFalse(exported.is_symlink())
            self.assertEqual(exported.read_bytes(), (ROOT / "manifests/default.xml").read_bytes())
            self.assertEqual(private.read_bytes(), b"not part of the public product")

    def test_never_overwrite_an_edited_webview(self):
        with tempfile.TemporaryDirectory() as d:
            project = Path(d).resolve() / "arm64"
            project.mkdir()
            path = project / "webview.apk"
            edited = b"local edits"
            path.write_bytes(edited)
            rev = "3" * 40
            raw = b"version https://git-lfs.github.com/spec/v1\noid sha256:" + b"1" * 64 + b"\nsize 11\n"
            with mock.patch("subprocess.check_output", side_effect=[rev.encode(), raw]), \
                    mock.patch("subprocess.run") as call:
                with self.assertRaisesRegex(ValueError, "mismatch"):
                    PREPARE["webview"](project, rev, fetch=True)
                call.assert_not_called()
            self.assertEqual(path.read_bytes(), edited)
            path.write_bytes(raw)
            with mock.patch("subprocess.check_output", side_effect=[rev.encode(), raw]), \
                    mock.patch("subprocess.run") as call:
                with self.assertRaisesRegex(ValueError, "unfetched"):
                    PREPARE["webview"](project, rev)
                call.assert_not_called()

    def test_webview_pointers(self):
        parse = PREPARE["pointer_info"]
        header = b"version https://git-lfs.github.com/spec/v1\noid sha256:"
        sha = b"1" * 64
        self.assertEqual(parse(header + sha + b"\nsize 1322\n"), ("1" * 64, 1322))
        for data in (header + b"aa\nsize 2\n", header + sha + b"\nsize 0\n",
                     header + sha + b"\nsize 1234567899\n", b"PK\3\4"):
            with self.assertRaises(ValueError):
                parse(data)

    def test_code_archives(self):
        names = CHECK_DEX["dex_names"]
        files = ["classes.dex", "classes2.dex", "classes3.dex"]
        self.assertEqual(names(["AndroidManifest.xml", "res/raw/other.dex"]), [])
        self.assertEqual(names(files + ["assets/example.dex"]), files)
        for bad in (["classes2.dex"], files + ["classes.dex"], files + ["classes0.dex"],
                    files + ["classes04.dex"], files + ["classes5.dex"]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                names(bad)

    def test_manifest_uses_public_commits(self):
        tree = ElementTree.parse(ROOT / "manifests/default.xml")
        sources = {r.get("name"): r.get("fetch").rstrip("/") + "/" for r in tree.findall("remote")}
        primary = tree.find("default").get("remote")
        for entry in tree.findall("project"):
            url, revision = UPSTREAM["origin"](sources, primary, entry)
            self.assertTrue(url.startswith(UPSTREAM["ALLOWED"]))
            self.assertEqual(entry.get("revision"), revision)

    def test_no_redirected_repository_names(self):
        origin = UPSTREAM["origin"]
        sources = {"hub": "https://github.com/"}
        for name in ("LineageOS/../other/repo", "LineageOS//foo", "somebody/repo",
                     "LineageOS/foo#host", "LineageOS/%2e%2e/path"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                origin(sources, "hub", {"name": name, "revision": "1" * 40})
        with self.assertRaises(ValueError):
            origin(sources, "hub", {"name": "LineageOS/android", "revision": "main"})


class SourceControls(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name).resolve()
        self.name = "debian/pool/main/a/aalib/example.dsc"
        self.source = self.root / self.name
        self.source.parent.mkdir(parents=True)
        self.source.write_bytes(b"archive test")
        self.row = {"url": "https://deb.debian.org/" + self.name,
                    "size": self.source.stat().st_size,
                    "sha256": hashlib.sha256(self.source.read_bytes()).hexdigest()}
        self.records = [{"files": [self.row]}]

    def test_export_only_declared_sources(self):
        (self.source.parent / "unrelated.txt").write_text("local file")
        self.assertEqual(source_archives.debian_paths(self.root, self.records),
                         {self.name: self.source})

    def test_reject_replaced_contents(self):
        self.source.write_bytes(b"another test")
        with self.assertRaises(ValueError):
            source_archives.debian_paths(self.root, self.records)

    def test_reject_symlink(self):
        renamed = self.root / "outside"
        self.source.rename(renamed)
        self.source.symlink_to(renamed)
        with self.assertRaises(ValueError):
            source_archives.debian_paths(self.root, self.records)

    def test_reject_unapproved_urls(self):
        for url in ("https://deb.debian.org/debian/pool/main/../extra",
                    "https://deb.debian.org/debian/pool/non-free/a/example",
                    "https://other.invalid/" + self.name,
                    "http://deb.debian.org/" + self.name,
                    "https://deb.debian.org/" + self.name + "?tracking"):
            self.row["url"] = url
            with self.subTest(url=url), self.assertRaises(ValueError):
                source_archives.debian_paths(self.root, self.records)

    def test_guest_inputs(self):
        records = DEBIAN["guest_inputs"](json.loads(LOCK.read_bytes()))
        self.assertEqual(len(records), 9)
        self.assertEqual({item["name"] for item in records},
                         {"bluedevil", "libglu1-mesa", "libfmt10", "clinfo", "libclang-common-19-dev",
                          "libclc-19", "libclc-19-dev", "libllvmspirvlib19.1", "opencl-c-headers"})

    def test_guest_gpu_digest_mismatch(self):
        records = json.loads(LOCK.read_bytes())
        next(i for i in records if i["name"] == "libclc-19")["sha256"] = "0" * 64
        with self.assertRaises(ValueError):
            DEBIAN["guest_inputs"](records)

    def test_guest_missing(self):
        records = [i for i in json.loads(LOCK.read_bytes()) if i["name"] != "bluedevil"]
        with self.assertRaises(ValueError):
            DEBIAN["guest_inputs"](records)

    def test_local_guest_requires_two_hashes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            packed = root / "root_part.zst.sha256"
            expanded = root / "expanded.sha256"
            packed.write_text("1" * 64 + "\n")
            with self.assertRaises(ValueError):
                GUEST["local_digests"](root)
            expanded.write_text("2" * 64 + "\n")
            self.assertEqual(GUEST["local_digests"](root), {"PACKED": "1" * 64, "EXPANDED": "2" * 64})
            expanded.write_text("X" * 64 + "\n")
            with self.assertRaises(ValueError):
                GUEST["local_digests"](root)
            expanded.unlink()
            expanded.symlink_to(packed)
            with self.assertRaises(ValueError):
                GUEST["local_digests"](root)

    def test_local_guest_cannot_mix_with_cache(self):
        with mock.patch.object(sys, "argv", ["smoke-guest", "--install-from-cache", ".", "--local-guest", "."]), \
                mock.patch.object(sys, "stderr", io.StringIO()), self.assertRaises(SystemExit) as error:
            GUEST["main"]()
        self.assertEqual(error.exception.code, 2)

    def test_release_and_guest_match(self):
        record = {"base": bundle.RELEASE, "offline_sha256": "1" * 64}
        assembly.check_release(record, "1" * 64)
        with self.assertRaises(ValueError):
            assembly.check_release(record, "2" * 64)
        record["base"] = "older"
        with self.assertRaises(ValueError):
            assembly.check_release(record, "1" * 64)


if __name__ == "__main__":
    unittest.main()
