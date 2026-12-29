# SPDX-License-Identifier: Apache-2.0
"""No Android device, credentials, local factory files, network or GitHub account required."""
import copy
import io
import os
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/rom"))
import assembly
import bundle
import catalog
import delivery
import hostkit
import identity
import producer
import provenance
import signatures
import verify


def sha(s):
    return identity.hash_bytes(s.encode())


class Scratch(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name).resolve()
        self.cache = self.root / "cache"
        self.cache.mkdir()
        self.file = self.root / "input"
        self.file.write_bytes(b"unit test material\n" * 103)


class PublishGuard(unittest.TestCase):
    def test_binary_parser_literals_cannot_include_a_key_body(self):
        for path, literals in producer.PARSER_LITERALS.items():
            for literal in literals:
                with self.subTest(path=path, length=len(literal)):
                    producer.safety(literal, path)
                    with self.assertRaisesRegex(ValueError, "credential"):
                        producer.safety(literal[:-1] + b"\nencoded\n\x00", path)
                    with self.assertRaisesRegex(ValueError, "credential"):
                        producer.safety(literal, "OTHER")

    def test_openssh_parser_literal_has_no_key_body(self):
        marker = b"-----BEGIN OPENSSH " + b"PRIVATE KEY-----\n"
        path = "PRODUCT/lib64/libssh.so"
        literal = b"\x00" + marker + b"\x00"
        producer.safety(literal, path)
        for subject, file in ((literal, "PRODUCT/lib64/other.so"),
                              (marker, path),
                              (b"\x00" + marker + b"content\n\x00", path),
                              (literal + marker + b"content\n", path)):
            with self.subTest(file=file, length=len(subject)):
                with self.assertRaisesRegex(ValueError, "credential"):
                    producer.safety(subject, file)


class RecoveryProperties(unittest.TestCase):
    def test_merged_recovery_matches_both_inputs(self):
        rows = (b"ro.config.alarm_alert=a\nro.config.alarm_alert=b\n"
                b"ro.build.fingerprint=value\nro.adb.secure=1\n")
        sources = {"ro.config.alarm_alert": {"a", "b"}}
        self.assertEqual(verify.properties(rows, recovery_sources=sources)["ro.adb.secure"], "1")
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            verify.properties(rows)
        with self.assertRaisesRegex(ValueError, "disagree"):
            verify.properties(rows + b"ro.config.alarm_alert=other\n", recovery_sources=sources)
        with self.assertRaisesRegex(ValueError, "disagree"):
            verify.properties(rows, recovery_sources={})

    def test_debug_and_identity_conflicts_always_fail(self):
        for key in ("ro.build.fingerprint", "ro.adb.secure", "persist.sys.usb.config"):
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                verify.properties(f"{key}=a\n{key}=b\n".encode(), recovery_sources={})


class SigningDescriptor(Scratch):
    def test_relocate_only_the_staged_descriptor(self):
        public = self.root / "public"
        store = self.root / "local"
        firmware = self.root / "descriptor.img"
        rows = []
        flag = "--include_descriptors_from_image "
        for part in identity.AVB:
            rows.append(f"avb_{part}_key_path={store}/avb-{part}.pem")
            rows.append(f"avb_{part}_algorithm=SHA256_RSA4096")
            arg = "args" if part.startswith("vbmeta") else "add_hash_footer_args"
            value = flag + str(firmware) if part == "vbmeta_system" else "--prop name:value"
            rows.append(f"avb_{part}_{arg}={value}")
        text = "\n".join(rows)
        record = signatures.public_misc(text, store, firmware)
        self.assertNotIn(str(self.root), record)
        self.assertEqual(record.count("@FIRMWARE@"), 1)
        local = self.root / "local-firmware"
        configured = signatures.configure(record, public, local, self.root / "helper")
        self.assertIn(flag + str(local) + " ", configured)
        for wrong in ("other.img", "descriptor.img.copy", "descriptor.img " + flag + "other.img"):
            with self.assertRaisesRegex(ValueError, "firmware descriptor"):
                signatures.public_misc(text.replace("descriptor.img", wrong), store, firmware)


class HostTools(Scratch):
    def test_checkout_paths_rejected_even_inside_wrappers(self):
        payload = str(self.root / "folder" / "source.go").encode()
        self.file.write_bytes(payload)
        with self.assertRaisesRegex(ValueError, "Local checkout"):
            hostkit.check_artifact(self.file, self.root)
        with zipfile.ZipFile(self.file, "w", compression=zipfile.ZIP_DEFLATED) as z:
            z.writestr("helper", payload)
        self.assertNotIn(payload, self.file.read_bytes())
        with self.assertRaisesRegex(ValueError, "Local checkout.*!helper"):
            hostkit.check_artifact(self.file, self.root)


class Provenance(Scratch):
    def test_known_generated_packages_only(self):
        records = provenance.soong(self.file)
        self.assertEqual(len(records), 4)
        for name in verify.MANIFESTS.values():
            self.assertEqual(records[name], records[name + ".idsig"])
            self.assertEqual(records[name][0][0], "build/make/core")
            producer.eligible("hash", name, records[name], "kernel")
        other = "SYSTEM/priv-app/Untracked/BuildManifest.apk"
        with self.assertRaisesRegex(ValueError, "Unattributed"):
            producer.eligible("hash", other, records.get(other, []), "kernel")

    def test_soong_cannot_shadow_make_ownership(self):
        self.file.write_text("LOCAL_SOONG_INSTALLED_MODULE := out/community/target/product/"
                             "mojito/system/etc/security/fsverity/BuildManifest.apk\n")
        with self.assertRaisesRegex(ValueError, "Review new"):
            provenance.soong(self.file)


class Policy(Scratch):
    def setUp(self):
        super().setUp()
        self.android = mock.Mock(temp=self.root)

        def analyze(tool, path, command):
            self.assertEqual((tool, command), ("sepolicy-analyze", "permissive"))
            return path.read_text()

        self.android.run.side_effect = analyze

    def test_directory_checks_both_policies(self):
        for name in verify.POLICIES:
            p = self.root / name
            p.parent.mkdir(parents=True)
            p.write_text("su\n")
        verify.check_policy(self.android, self.root)
        self.assertEqual(self.android.run.call_count, 2)
        (self.root / verify.POLICIES[1]).write_text("su\nrecovery\n")
        with self.assertRaisesRegex(ValueError, "Unexpected permissive domain"):
            verify.check_policy(self.android, self.root)

    def test_archive_does_not_trust_an_extra_vendor_domain(self):
        with zipfile.ZipFile(self.root / "target.zip", "w") as z:
            z.writestr(verify.POLICIES[0], b"vendor_logkit_app\nsu\n")
            z.writestr(verify.POLICIES[1], b"su\n")
        with zipfile.ZipFile(self.root / "target.zip") as z:
            with self.assertRaisesRegex(ValueError, "vendor_logkit_app"):
                verify.check_policy(self.android, z)


class Cache(Scratch):
    def test_offline_verifies_order_without_joining(self):
        desc = delivery.split(self.file, "parts", self.cache, 104)
        self.assertEqual(len(catalog.checked_group(self.cache, desc)), len(desc["parts"]))
        desc["parts"].reverse()
        with self.assertRaisesRegex(ValueError, "Aggregate"):
            catalog.checked_group(self.cache, desc)

    def test_split_and_restore(self):
        desc = delivery.split(self.file, "workspace.zst", self.cache, 123)
        self.assertGreater(len(desc["parts"]), 3)
        catalog.join(self.cache, desc, self.root / "joined")
        self.assertEqual(self.file.read_bytes(), (self.root / "joined").read_bytes())
        desc["parts"].reverse()
        with self.assertRaises(ValueError):
            catalog.join(self.cache, desc, self.root / "reordered")
        self.assertFalse((self.root / "reordered").exists())

    def test_corrupt_single_part(self):
        desc = delivery.split(self.file, "guest.zst", self.cache, 100)
        path = self.cache / desc["parts"][0]["asset"]
        path.write_bytes(b"x" * path.stat().st_size)
        with self.assertRaises(ValueError):
            catalog.join(self.cache, desc, self.root / "joined")
        self.assertFalse((self.root / "joined").exists())

    def test_no_overwrite(self):
        desc = delivery.split(self.file, "guest.zst", self.cache, 300)
        existing = self.root / "original"
        existing.write_bytes(b"safe")
        with self.assertRaises(ValueError):
            catalog.join(self.cache, desc, existing)
        self.assertEqual(existing.read_bytes(), b"safe")
        with self.assertRaises(FileExistsError):
            delivery.split(self.file, "guest.zst", self.cache, 300)

    def test_untrusted_cache(self):
        link = self.cache / "alias"
        link.symlink_to(self.file)
        with self.assertRaises(ValueError):
            catalog.stored(self.cache, link.name)
        os.link(self.file, self.cache / "other")
        with self.assertRaises(ValueError):
            catalog.stored(self.cache, "other")
        with self.assertRaises(ValueError):
            catalog.stored(self.cache, "../unexpected")

    def test_list_fetches_only_metadata(self):
        data = {"tag": bundle.RELEASE, "components": {"test": {
            "profiles": ["project"], "parts": [{"asset": "piece", "size": 42}], "size": 42}}}
        (self.cache / "SHA256SUMS").write_bytes(b"test")
        with (mock.patch.object(catalog, "load", return_value=data),
              mock.patch.object(catalog, "sums", return_value=b"test"),
              mock.patch.object(catalog, "fetch_one") as get):
            self.assertEqual(catalog.download(self.cache, "project", listing=True), data)
            self.assertEqual([call.args[1] for call in get.call_args_list], list(catalog.CONTROL))

    def test_offline_missing_never_contacts_github(self):
        with mock.patch.object(catalog, "_request", side_effect=AssertionError):
            with self.assertRaises(ValueError):
                catalog.download(self.cache, "project", offline=True)

    def test_tampered_signature(self):
        private = self.root / "temporary"
        public = self.root / "public"
        sig = self.root / "sig"
        subprocess.run(["openssl", "genpkey", "-algorithm", "ed25519", "-out", private], check=True)
        subprocess.run(["openssl", "pkey", "-in", private, "-pubout", "-out", public], check=True)
        subprocess.run(["openssl", "pkeyutl", "-sign", "-rawin", "-inkey", private, "-in", self.file,
                        "-out", sig], check=True)
        catalog.verify_signature(self.file, sig, public)
        with self.assertRaises(subprocess.CalledProcessError):
            catalog.verify_signature(self.file, sig)
        self.file.write_bytes(self.file.read_bytes() + b" ")
        with self.assertRaises(subprocess.CalledProcessError):
            catalog.verify_signature(self.file, sig, public)

    def test_snapshot_survives_cache_change(self):
        manifest = self.cache / "manifest.json"
        manifest.write_bytes(b'{"version":1}')
        signature = self.cache / "manifest.sig"
        signature.write_bytes(b"A" * 64)

        def change_cache(data, proof):
            self.assertEqual(data.read_bytes(), manifest.read_bytes())
            self.assertEqual(proof.read_bytes(), signature.read_bytes())
            manifest.write_bytes(b'{"version":2}')
            signature.write_bytes(b"B" * 64)

        with (mock.patch.object(catalog, "verify_signature", side_effect=change_cache),
              mock.patch.object(catalog, "validate", side_effect=lambda x: x)):
            self.assertEqual(catalog.load(self.cache), {"version": 1})

    def test_signed_data_model(self):
        dist = delivery.Distribution(self.cache, 1798500000, limit=1000)
        for item in set().union(*catalog.MANDATORY.values()):
            profiles = [name for name, group in catalog.MANDATORY.items() if item in group]
            dist.component(item, self.file, profiles, filename=item + ".zst")
        self.assertEqual(catalog.validate(dist.data), dist.data)
        for prop in ("tag", "factory", "model", "stage", "repository"):
            with self.subTest(prop=prop), self.assertRaises(ValueError):
                catalog.validate(dict(dist.data, **{prop: "other"}))
        for bad in ("../file", "..", "manifest.sig", "guest.zst.part001", "file.partial"):
            data = copy.deepcopy(dist.data)
            data["components"]["self"]["parts"][0]["asset"] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                catalog.validate(data)
        for name in catalog.MANDATORY:
            data = copy.deepcopy(dist.data)
            del data["components"][next(iter(catalog.MANDATORY[name]))]
            with self.subTest(profile=name), self.assertRaises(ValueError):
                catalog.validate(data)

    def test_redirect_guards(self):
        for url in ("http://github.com/...", "https://nonexistent.invalid/path",
                    "https://github.com.fake.invalid/", "https://github.com@fake.invalid/"):
            with self.subTest(redirect=url), self.assertRaises(ValueError):
                catalog.GithubRedirects().redirect_request(None, None, 302, "", {}, url)

    def test_resume_and_full_response(self):
        class Response(io.BytesIO):
            def __init__(self, code, data, header):
                super().__init__(data)
                self.status = code
                self.headers = {"Content-Range": header}
        tmp = self.cache / "small.partial"
        for code, rest in ((206, b"defg"), (200, b"abcdefg")):
            tmp.write_bytes(b"abc")
            with mock.patch("urllib.request.build_opener") as make:
                make.return_value.open.return_value = Response(code, rest, "bytes 3-6/7")
                catalog._request("small", tmp, 7, 7)
                req = make.return_value.open.call_args.args[0]
                self.assertEqual(req.headers["Range"], "bytes=3-")
                self.assertEqual(tmp.read_bytes(), b"abcdefg")
        tmp.write_bytes(b"abc")
        for header in ("bytes 0-3/7", "bytes 3-6/70", "bytes 3-7/7", "bytes 3-2/7"):
            with (self.subTest(header=header), mock.patch("urllib.request.build_opener") as make,
                  self.assertRaises(ValueError)):
                make.return_value.open.return_value = Response(206, b"defg", header)
                catalog._request("small", tmp, 7, 7)
            self.assertEqual(tmp.read_bytes(), b"abc")

    def test_truncated_metadata_never_published(self):
        class Short(io.BytesIO):
            status = 200
            headers = {"Content-Length": "20"}

        with (mock.patch("urllib.request.build_opener") as make, mock.patch("time.sleep"),
              self.assertRaisesRegex(OSError, "Truncated")):
            make.return_value.open.side_effect = lambda *a, **kw: Short(b"short")
            catalog.fetch_one(self.cache, "manifest.json", False)
        self.assertFalse((self.cache / "manifest.json").exists())
        self.assertEqual((self.cache / "manifest.json.partial").read_bytes(), b"short")
        self.assertEqual(make.return_value.open.call_count, 5)

    def test_completed_partial_is_not_downloaded_twice(self):
        (self.cache / "part.partial").write_bytes(b"abc")
        with mock.patch.object(catalog, "_request", side_effect=AssertionError):
            catalog.fetch_one(self.cache, "part", False, {"sha256": sha("abc"), "size": 3})
        self.assertEqual((self.cache / "part").read_bytes(), b"abc")
        self.assertFalse((self.cache / "part.partial").exists())

    def test_range_rejected_retries_without_offset(self):
        tmp = self.cache / "part.partial"
        tmp.write_bytes(b"a")

        def request(name, path, limit, size):
            if path.stat().st_size:
                raise catalog.urllib.error.HTTPError(catalog.BASE, 416, "range", {}, None)
            path.write_bytes(b"abc")

        with mock.patch.object(catalog, "_request", new=request), mock.patch("time.sleep"):
            catalog.fetch_one(self.cache, "part", False, {"sha256": sha("abc"), "size": 3})
        self.assertEqual((self.cache / "part").read_bytes(), b"abc")

    def test_bad_partial_recovers(self):
        responses = iter((b"bad", b"abc"))
        def request(name, tmp, limit, size):
            self.assertTrue(not tmp.exists() or tmp.stat().st_size == 0)
            tmp.write_bytes(next(responses))
        with mock.patch.object(catalog, "_request", new=request), mock.patch("time.sleep"):
            catalog.fetch_one(self.cache, "part", False, {"sha256": sha("abc"), "size": 3})
        self.assertEqual((self.cache / "part").read_bytes(), b"abc")

    def test_tar_roundtrip(self):
        packed = self.root / "archive.zst"
        delivery.archive({"host/bin/a": self.file, "top/data": self.file}, packed, 1798500000)
        desc = delivery.split(packed, packed.name, self.cache, 59)
        desc["format"] = "tar.zst"
        catalog.unpack(self.cache, desc, self.root)
        a = self.root / "host/bin/a"
        self.assertTrue(os.access(a, os.X_OK))
        self.assertEqual(a.read_bytes(), self.file.read_bytes())
        self.assertFalse(os.access(self.root / "top/data", os.X_OK))
        desc["sha256"] = sha("bad")
        with self.assertRaises(ValueError):
            catalog.unpack(self.cache, desc, self.root)

    def test_unpack_uses_verified_bytes(self):
        packed = self.root / "archive.zst"
        delivery.archive({"host/bin/a": self.file}, packed, 1798500000)
        desc = delivery.split(packed, packed.name, self.cache, 59)
        desc["format"] = "tar.zst"
        first = self.cache / desc["parts"][0]["asset"]
        start = subprocess.Popen

        def change_cache(*args, **kwargs):
            first.write_bytes(b"changed after validation")
            return start(*args, **kwargs)

        with mock.patch.object(subprocess, "Popen", side_effect=change_cache):
            catalog.unpack(self.cache, desc, self.root)
        self.assertEqual((self.root / "host/bin/a").read_bytes(), self.file.read_bytes())
        with (mock.patch.object(subprocess, "Popen", side_effect=AssertionError),
              self.assertRaises(ValueError)):
            catalog.unpack(self.cache, desc, self.root)

    def test_bad_tar(self):
        for name, kind in (("safe", tarfile.SYMTYPE), ("safe", tarfile.LNKTYPE),
                           ("safe", tarfile.CHRTYPE), ("../outside", tarfile.REGTYPE),
                           ("/outside", tarfile.REGTYPE)):
            with self.subTest(name=name, kind=kind):
                stream = io.BytesIO()
                with tarfile.open(fileobj=stream, mode="w") as t:
                    item = tarfile.TarInfo(name)
                    item.type = kind
                    item.linkname = "secret"
                    t.addfile(item)
                stream.seek(0)
                with tarfile.open(fileobj=stream, mode="r|") as t, self.assertRaises(ValueError):
                    catalog._regular(t, self.cache)
        self.assertEqual(list(self.cache.iterdir()), [])


def receipt(epoch=1798500000):
    names = [*identity.PLATFORM, *("avb-" + i for i in identity.AVB), "container-example"]
    pins = {n: sha("public-" + n) for n in names}
    return {
        "schema": 1, "mode": "self", "device": "TB522FU",
        "fingerprint": "Lenovo/lineage_mojito/mojito:17/CP2A.260605.016/" +
                       str(epoch) + ":userdebug/release-keys",
        "images": {n: {"size": 42, "sha256": sha(n)} for n in bundle.PARTITIONS},
        "keys": dict({n: pins["avb-" + n] for n in identity.AVB},
                     releasekey=sha("releasekey"), platform=sha("platform")),
        "signing_roles": pins,
        "rollback": {n: 120 for n in identity.AVB},
        "android_signers_sha256": sha("signers"), "offline_sha256": sha("linux"),
    }


class Continuity(unittest.TestCase):
    def setUp(self):
        self.old = receipt()
        self.new = receipt(1798500001)

    def test_same_trust(self):
        self.assertEqual(assembly.compare(self.old, self.old), "same-build")
        self.new["rollback"]["boot"] += 1
        self.assertEqual(assembly.compare(self.old, self.new), "same-key-upgrade")

    def test_different_keys(self):
        for section in ("keys", "signing_roles"):
            for name in self.new[section]:
                changed = copy.deepcopy(self.new)
                changed[section][name] = sha("other")
                with self.subTest(section=section, name=name), self.assertRaises(ValueError):
                    assembly.compare(self.old, changed)

    def test_role_removed(self):
        for role in self.new["signing_roles"]:
            changed = copy.deepcopy(self.new)
            del changed["signing_roles"][role]
            with self.subTest(role=role), self.assertRaises(ValueError):
                assembly.compare(self.old, changed)

    def test_mode_or_device_change(self):
        for k, v in (("mode", "project"), ("device", "other"), ("schema", 2)):
            with self.subTest(k=k), self.assertRaises(ValueError):
                assembly.compare(self.old, dict(self.new, **{k: v}))

    def test_rollback(self):
        for index in identity.AVB:
            for value in (119, -1, 1 << 64, "121", True):
                changed = copy.deepcopy(self.new)
                changed["rollback"][index] = value
                with self.subTest(name=index, value=value), self.assertRaises(ValueError):
                    assembly.compare(self.old, changed)
        with self.assertRaises(ValueError):
            assembly.compare(self.new, self.old)

    def test_reused_build(self):
        for changed in ("offline_sha256", "android_signers_sha256"):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                assembly.compare(self.old, dict(self.old, **{changed: sha("different")}))

    def test_reused_identifier_with_changed_image(self):
        second = copy.deepcopy(self.old)
        second["images"]["boot"]["sha256"] = sha("changed header")
        with self.assertRaises(ValueError):
            assembly.compare(self.old, second)

    def test_missing_partition(self):
        for n in bundle.PARTITIONS:
            changed = copy.deepcopy(self.new)
            del changed["images"][n]
            with self.subTest(n=n), self.assertRaises(ValueError):
                assembly.compare(self.old, changed)

    def test_avb(self):
        fp = self.new["fingerprint"]
        info = ("Algorithm: SHA256_RSA4096\nFlags: 0\nRollback Index: 28\n"
                "Rollback Index Location: 0\nDescriptors:\n    Hash descriptor:\n"
                "      Partition Name: boot\n      Flags: 0\n      Hash Algorithm: sha256\n"
                "    Prop: com.android.build.boot.fingerprint -> '" + fp + "'\n")
        self.assertEqual(verify.descriptor_policy("boot", info, fp), 28)
        for before, after in (("Flags: 0", "Flags: 1"), ("RSA4096", "RSA2048"),
                              ("boot", "vendor_boot"), ("sha256", "sha1"),
                              ("release-keys", "test-keys"), ("Location: 0", "Location: 9")):
            with self.subTest(after=after), self.assertRaises(ValueError):
                verify.descriptor_policy("boot", info.replace(before, after), fp)


class Boundaries(Scratch):
    def test_archive_path_safety(self):
        for value in ("", "/META", "../etc", "META/../foo", "META/.", r"META\misc_info.txt",
                      "IMAGES/boot.img", "PRODUCT/etc/authorized_keys", "META/keybox.xml",
                      "SYSTEM/foo.pk8", "DATA/file", "SYSTEM//x", "SYSTEM/\nbad"):
            with self.subTest(name=value), self.assertRaises(ValueError):
                bundle.target_path(value)

    def test_symlink_parent(self):
        names = [{"path": "SYSTEM/lib", "mode": 0o120777, "link": "/outside"},
                 {"path": "SYSTEM/lib/sub", "mode": 0o40755}]
        with self.assertRaises(ValueError):
            bundle.check_layout(names)
        with self.assertRaises(ValueError):
            bundle.check_layout([names[1], names[1]])

    def test_adb_keys(self):
        valid = {"path": "ROOT/adb_keys", "mode": stat.S_IFLNK | 0o777,
                 "link": "/product/etc/security/adb_keys"}
        bundle.check_layout([valid])
        for item in (dict(valid, link="/different"), dict(valid, path="PRODUCT/etc/security/adb_keys"),
                     dict(valid, mode=stat.S_IFREG | 0o644, size=0, sha256=sha(""))):
            with self.assertRaises(ValueError):
                bundle.check_layout([item])

    def test_unsafe_key_store(self):
        with mock.patch.object(Path, "home", return_value=self.root):
            for name in ("../x", "x/y", "foo.bar", "key;", "n" * 49):
                with self.subTest(name=name), self.assertRaises(ValueError):
                    identity.store_path(name)
            (self.root / ".git").mkdir()
            with self.assertRaises(ValueError):
                identity.store_path("test")
        self.file.chmod(0o644)
        with self.assertRaises(ValueError):
            identity._check_mode(self.file)
        self.file.chmod(0o600)
        identity._check_mode(self.file)
        os.link(self.file, self.root / "other")
        with self.assertRaises(ValueError):
            identity._check_mode(self.file)

    def test_factory_exclusion(self):
        for name in (*producer.ALLOWED_APKS, *producer.APP_NAMES, *producer.NO_DELIVERY,
                     producer.LOCAL_APEX, "firmware.bin", "a.ko", "my.img"):
            path = "VENDOR/firmware/" + name if name == "firmware.bin" else "SYSTEM/app/" + name
            with self.subTest(path=path), self.assertRaises(ValueError):
                producer.eligible(sha("file"), path, [("packages/apps/Test", "Test", "app")], sha("module"))
        with self.assertRaises(ValueError):
            producer.eligible(sha("file"), "VENDOR/bin/example",
                              [("vendor/lenovo/mojito", "test", "binary")], sha("module"))
        with self.assertRaises(ValueError):
            producer.eligible(sha("file"), "VENDOR/lib64/test.so", [], sha("module"))

    def test_json_duplicates(self):
        with self.assertRaises(ValueError):
            identity.unique_json(b'{"schema":1,"schema":2}')

    def test_module_update_only_once(self):
        line = b"/system/lib/modules/hid-uclogic-test.ko: /system/lib/modules/kunit.ko\n"
        result = bundle.modules_dep(line)
        self.assertEqual(result, line + b"/vendor/lib/modules/mojito_video_busy.ko:\n")
        with self.assertRaises(ValueError):
            bundle.modules_dep(result)
