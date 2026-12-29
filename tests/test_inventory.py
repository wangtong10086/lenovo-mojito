# SPDX-License-Identifier: Apache-2.0
"""Layout invariants and machine-readable attribution, with no installed ROM or system keys."""
import struct
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/rom"))
import bundle
import disclosures
import verify


class Sparse(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name).resolve()
        self.image = self.folder / "product.img"
        self.header = struct.pack("<I4H4I", 0xed26ff3a, 1, 0, 28, 12, 4096, 3, 3, 0)
        self.raw = struct.pack("<2H2I", 0xcac1, 0, 1, 4108) + bytes(4096)
        self.fill = struct.pack("<2H2I", 0xcac2, 0, 1, 16) + b"fill"
        self.skip = struct.pack("<2H2I", 0xcac3, 0, 1, 12)
        self.good = self.header + self.raw + self.fill + self.skip

    def test_header_and_chunk_accounting(self):
        self.image.write_bytes(self.good)
        self.assertEqual(verify.sparse_size(self.image), 3 * 4096)
        self.image.write_bytes(bytes(4096))
        self.assertIsNone(verify.sparse_size(self.image))
        for invalid in (self.good[:22], self.good[:-2], self.good + b"more",
                        self.header + self.raw[:-8] + self.fill + self.skip,
                        self.header + self.skip * 2 + struct.pack("<2H2I", 0xcac3, 0, 2, 12),
                        self.header + self.skip * 2 + struct.pack("<2H2I", 0x1234, 0, 1, 12)):
            self.image.write_bytes(invalid)
            with self.assertRaises(ValueError):
                verify.sparse_size(self.image)

    def test_bound_group_before_conversion(self):
        for p in verify.LOGICAL:
            blocks = verify.GROUP_BYTES // 4096
            blob = struct.pack("<I4H4I2H2I", 0xed26ff3a, 1, 0, 28, 12, 4096, blocks,
                               1, 0, 0xcac3, 0, blocks, 12)
            (self.folder / (p + ".img")).write_bytes(blob)
        android = mock.Mock()
        with self.assertRaisesRegex(ValueError, "capacity"):
            verify.expand_logical(android, self.folder)
        android.run.assert_not_called()

    def test_failed_conversion_preserves_input(self):
        for p in verify.LOGICAL:
            (self.folder / (p + ".img")).write_bytes(bytes(4096))
        self.image.write_bytes(self.good)
        android = mock.Mock()
        android.run.side_effect = lambda tool, src, dst: dst.write_bytes(bytes(4096))
        with self.assertRaisesRegex(ValueError, "Bad expanded size"):
            verify.expand_logical(android, self.folder)
        self.assertEqual(self.image.read_bytes(), self.good)


class Layout(unittest.TestCase):
    def setUp(self):
        self.head = bytearray(2048)
        self.footer = b"AVBf"

    def test_recovery(self):
        struct.pack_into("<8sII", self.head, 0, b"ANDROID!", 0, 512)
        struct.pack_into("<I", self.head, 40, 4)
        verify.image_header("recovery", 104857600, self.head, self.footer)
        verify.image_header("init_boot", 8388608, self.head, self.footer)
        with self.assertRaises(ValueError):
            verify.image_header("recovery", 104857600 - 4096, self.head, self.footer)
        with self.assertRaises(ValueError):
            verify.image_header("boot", 96 << 20, self.head, self.footer)
        struct.pack_into("<II", self.head, 8, 512, 0)
        verify.image_header("boot", 96 << 20, self.head, self.footer)
        with self.assertRaises(ValueError):
            verify.image_header("recovery", 104857600, self.head, self.footer)

    def test_logical(self):
        self.assertEqual(set(bundle.PARTITIONS),
                         verify.LOGICAL | set(verify.FIXED) | {"vbmeta", "vbmeta_system"})
        for part in sorted(verify.LOGICAL):
            raw = self.head.copy()
            with self.assertRaises(ValueError):
                verify.image_header(part, 4096, raw, self.footer)
            raw[1080:1082] = b"\x53\xef"
            verify.image_header(part, 4096, raw, self.footer)
            for length, tail in ((4100, self.footer), (4096, b"nope")):
                with self.assertRaises(ValueError):
                    verify.image_header(part, length, raw, tail)

    def test_vendor_dtbo_and_avb(self):
        struct.pack_into("<8sII", self.head, 0, b"VNDRBOOT", 4, 4096)
        verify.image_header("vendor_boot", 96 << 20, self.head, self.footer)
        with self.assertRaises(ValueError):
            verify.image_header("vbmeta", 8192, self.head, b"")
        struct.pack_into(">II", self.head, 0, 0xd7b7ab1e, 56000)
        verify.image_header("dtbo", 32 << 20, self.head, self.footer)
        struct.pack_into(">I", self.head, 4, 32 << 20)
        with self.assertRaises(ValueError):
            verify.image_header("dtbo", 32 << 20, self.head, self.footer)
        self.head[:4] = b"AVB0"
        verify.image_header("vbmeta_system", 8192, self.head, b"")
        with self.assertRaises(ValueError):
            verify.image_header("pvmfw", 4096, self.head, self.footer)


class SoftwareInventory(unittest.TestCase):
    def test_guest_sources(self):
        expected = {"avf-kdump", "avf-kernel", "avf-uboot"}
        inputs = disclosures.source_archives.AVF
        self.assertEqual(set(inputs), expected)
        self.assertLessEqual(expected, set(disclosures.SUPPLEMENTS))
        for name, spec in inputs.items():
            self.assertIn(spec["project"], {"kernel/common", "platform/external/u-boot"})
            self.assertRegex(spec["revision"], r"^[0-9a-f]{40}$")
            self.assertRegex(spec["sha256"], r"^[0-9a-f]{64}$")
            self.assertRegex(spec["build"], r"^[0-9]{8}$")
            self.assertRegex(spec["target"], r"^//(common|u-boot):[a-z0-9_]+_dist$")
            self.assertIn("arm64" if name != "avf-uboot" else "aarch64", spec["input"])
            self.assertRegex(spec["manifest_sha256"], r"^[0-9a-f]{64}$")
            self.assertTrue(spec["target"].startswith("//" + spec["path"] + ":"))
            for key, dep in spec["dependencies"].items():
                self.assertRegex(key, r"^avf-[a-z-]+$")
                self.assertEqual(dep["path"], bundle.safe_relative(dep["path"]))
                self.assertRegex(dep["project"], r"^(platform/bootable/libbootloader|platform/external/dtc|kernel/build)$")
                self.assertRegex(dep["revision"], r"^[0-9a-f]{40}$")
            self.assertIn(name + "-build", spec["dependencies"])
        self.assertEqual(set(inputs["avf-uboot"]["dependencies"]),
                         {"avf-dtc", "avf-libbootloader", "avf-uboot-build"})
        self.assertEqual(len({row["revision"] for row in inputs.values()}), 3)

    def test_unrelated_binaries_omitted_from_sources(self):
        rules = disclosures.corresponding.EXPORT
        for path in ("external/cronet/tot/net/BUILD.gn", "audio.pcm", "stereo.rtp",
                     "external/cronet/stable/net/data/cache_tests/rankings",
                     "darling/src/external/Chess/Resources/Meshes/chess",
                     "darling/src/external/WebKit/Source/ThirdParty/libwebrtc/Source/webrtc/data/clip",
                     "external/crosvm/frames.h264", "system/extras/simpleperf/scripts/bin/darwin/arm64/a",
                     "packages/modules/Virtualization/guest/kernel/android15-6.6/arm64/kernel-6.6-gz",
                     "packages/modules/Virtualization/guest/kdump/kernel/arm64/kernel-6.12"):
            with self.subTest(path=path):
                self.assertTrue(rules["filter_path"](Path(path)))
        self.assertFalse(rules["filter_path"](Path("external/cronet/stable/net/BUILD.gn")))
        self.assertFalse(rules["filter_path"](Path("external/kmod/testsuite/COPYING")))
        self.assertTrue(b"\xca\xfe\xba\xbe".startswith(rules["BINARY"]))

    def test_android_source_access(self):
        sources = disclosures.manifest()
        links = disclosures.android_links(sources)
        self.assertEqual(set(links), set(sources))
        self.assertIn("/+/", links["external/eigen"]["url"])
        self.assertIn("/tree/", links["frameworks/base"]["url"])
        self.assertTrue(links["external/aac"]["in_source_supplement"])
        self.assertEqual(28, sum("patch" in row for row in links.values()))
        for path, row in links.items():
            self.assertTrue(row["url"].endswith("/" + sources[path][1]))
            if "patch" in row:
                self.assertEqual(disclosures.digest(bundle.REPO / row["patch"]), row["patch_sha256"])
        sources["external/eigen"] = ("https://unrelated.invalid/source", "0" * 40)
        with self.assertRaises(ValueError):
            disclosures.android_links(sources)

    def test_package_graph(self):
        inv = disclosures.Inventory(1798520179, "example")
        inputs = disclosures.author.read(bundle.REPO / "manifests/build-inputs.json")
        inv.components("0" * 64, {"SYSTEM/app/Example.apk": "1" * 64}, inputs)
        doc = inv.output()
        ids = {p["SPDXID"] for p in doc["packages"]}
        self.assertGreater(len(ids), 3000)
        self.assertEqual(len(ids), len(doc["packages"]))
        self.assertEqual("SPDX-2.3", doc["spdxVersion"])
        self.assertEqual(set(disclosures.lock("runtime-repos")) -
                         {p["name"].removeprefix("Darling input ") for p in doc["packages"]}, set())
        for rel in doc["relationships"]:
            self.assertTrue(rel["spdxElementId"] in ids or rel["spdxElementId"] == "SPDXRef-DOCUMENT")
            self.assertIn(rel["relatedSpdxElement"], ids)
        self.assertEqual(inv.output(), doc)

    def test_factory_audio_is_local(self):
        index = bundle.factory_index()
        for path in ("vendor/etc/audio_policy_configuration.xml",
                     "vendor/etc/audio/sku_sun/audio_effects_config.xml"):
            self.assertIn(bundle.VENDOR + path, index)
            self.assertFalse((bundle.REPO / "device/lenovo/mojito/configs/audio" / Path(path).name).exists())

    def test_bad_inventory_input(self):
        inv = disclosures.Inventory(1798520179, "example")
        for url in ("file:///test", "https://example@invalid.example/"):
            with self.assertRaises(ValueError):
                inv.add("test", "2", url)
        with self.assertRaises(ValueError):
            inv.add("test", "2", "https://example.org/", sha="123")


if __name__ == "__main__":
    unittest.main()
