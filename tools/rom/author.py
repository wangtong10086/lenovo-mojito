#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build both publisher and self-signing recipes in an untracked, private staging area."""
import argparse
import os
from pathlib import Path
import shutil
import sys
import zipfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import assembly
import bundle
import hostkit
import identity
import producer
import provenance
import runtime
import signatures
import verify
from identity import canonical, digest, require, unique_json


def save(path, data):
    with path.open("xb") as f:
        f.write(canonical(data))


def read(path):
    return unique_json(path.read_bytes())


def public_certs(keys, plan, destination):
    destination.mkdir()
    for group, ext in (("certs", ".x509.pem"), ("raw", ".pub")):
        for k in plan[group]:
            path = keys / (k + ext)
            data = path.read_bytes()
            require(hostkit.CERT.fullmatch(data) if group == "certs" else
                    data.startswith(b"-----BEGIN PUBLIC KEY-----") and not hostkit.PEM.search(data),
                    "Unexpected key material")
            shutil.copyfile(path, destination / path.name)


class Publisher:
    def __init__(self, top, factory, lab, identity_name):
        self.top = runtime.linux_path(top.resolve(strict=True))
        self.lab = runtime.linux_path(lab.resolve(strict=True))
        require(not self.lab.is_relative_to(bundle.REPO) and not self.lab.is_relative_to(self.top),
                "Keep local staging outside all source trees")
        self.factory = runtime.linux_path(factory.resolve(strict=True))
        self.store = lab / "bundle"
        self.identity_name = identity_name
        self.out = top / "out/community"
        self.host = self.out / "host/linux-x86"
        self.product = self.out / "target/product/mojito"
        self.tf = self.product / "obj/PACKAGING/target_files_intermediates/lineage_mojito-target_files"
        self.kit = self.lab / "kit"
        self.input = self.lab / "unsigned-local.zip"
        self.output = self.lab / "signed-local.zip"
        self.images = self.lab / "signed-images"

    def android(self, step):
        path = self.lab / step
        path.mkdir(mode=0o700)
        return runtime.Android(path, self.kit / "host", self.kit / "top")

    def plan(self):
        plan = read(self.store / "keyplan.json")
        producer.validate_plan(plan)
        return plan

    def prepare(self):
        require(not (self.top / "vendor/gapps").exists(), "Unexpected Google bundle")
        self.store.mkdir()
        self.kit.mkdir()
        tmp = self.lab / "inspect"
        tmp.mkdir()
        android = runtime.Android(tmp, self.host, self.top)
        verify.check_policy(android, self.tf)
        plan = identity.inspect(self.tf, self.host, android.env, android.temp)
        producer.validate_plan(plan)
        print("Checked Android signing policies:", {k: len(v) for k, v in plan.items()
              if k != "schema"}, flush=True)
        save(self.lab / "tools.json", hostkit.stage(self.host, self.top, self.kit, plan))
        modules = provenance.soong(self.out / "soong/Android-lineage_mojito.mk")
        save(self.lab / "modules.json", modules)
        builder = producer.Builder(self.store, self.factory, plan, modules, self.top)
        inventory = builder.build(self.tf.with_suffix(".zip"), "self")
        save(self.lab / "self-provenance.json", inventory)
        recipe = bundle.Recipe(self.store, self.factory, "self")
        recipe.unsigned(self.input)
        print("Created the unsigned recipe from classified target files", flush=True)

    def sign(self, create=False):
        plan = self.plan()
        if create:
            identity.create(self.identity_name, plan)
        keys = identity.check(self.identity_name, plan)
        android = self.android("sign")
        android.sign(self.input, self.output, plan, keys, self.factory / bundle.FIRMWARE,
                     self.lab / "sign/log")
        print("Signed Android target files", flush=True)

    def verify(self):
        recipe = read(self.store / "self.json")
        plan = self.plan()
        keys = identity.check(self.identity_name, plan)
        android = self.android("verify")
        result = verify.verify_signed(android, self.output, keys, plan, assembly.pinned(recipe, plan),
                                      assembly.guest(recipe), self.factory, self.images,
                                      self.lab / "verify/log")
        save(self.lab / "verification.json", result)
        print("Verified", len(result["signers"]), "package signatures and all AVB descriptors")

    def record(self):
        plan = self.plan()
        keys = identity.check(self.identity_name, plan)
        checks = read(self.lab / "verification.json")
        require(verify.image_info(self.images) == checks["images"], "Publisher images changed")
        android = self.android("record")
        responses = self.store / "responses"
        responses.mkdir()
        public_certs(keys, plan, self.store / "public")
        signatures.public_avb(self.images, keys, responses / "avb")
        apk = signatures.ApkService(android.host, android.env, android.work, responses / "apk", keys)
        builder = producer.Builder(self.store, self.factory, plan, read(self.lab / "modules.json"),
                                   self.top, resume=True)
        inventory = builder.build(self.output, "project", store=keys, apk=apk,
                                  descriptor=self.lab / "sign" / runtime.DESCRIPTOR)
        save(self.lab / "project-provenance.json", inventory)
        path = self.store / "project.json"
        recipe = read(path)
        recipe["receipt"] = assembly.result_record("project", checks, keys, plan)
        path.write_bytes(canonical(recipe))
        print("Recorded the public-only project recipe", flush=True)

    def replay(self):
        android = self.android("replay")
        images, receipt = assembly.project(android, self.store, self.factory)
        require(verify.image_info(images) == read(self.lab / "verification.json")["images"],
                "Project reconstruction mismatch")
        save(self.lab / "replayed.json", receipt)
        print("The reconstructed project images match the publisher's signed images", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("checkout", "factory", "work"):
        p.add_argument("--" + name, type=lambda s: Path(s).expanduser().resolve(), required=True)
    p.add_argument("--identity", required=True)
    p.add_argument("--create", action="store_true", help="Only once, when creating a new identity")
    steps = ("prepare", "sign", "verify", "record", "replay")
    p.add_argument("steps", nargs="+", choices=steps)
    args = p.parse_args()
    os.umask(0o077)
    args.work.mkdir(mode=0o700, exist_ok=True)
    publisher = Publisher(args.checkout, args.factory, args.work, args.identity)
    for step in args.steps:
        print("Running", step, flush=True)
        if step == "sign":
            publisher.sign(args.create)
        else:
            getattr(publisher, step)()


if __name__ == "__main__":
    main()
