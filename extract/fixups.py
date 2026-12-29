# SPDX-License-Identifier: Apache-2.0
"""File operations for a pinned local factory image. No APK modifications."""
import os
import re
import subprocess
from pathlib import Path


class BlobFixup:
    def __init__(self):
        self.operations = []

    def call(self, handler):
        self.operations.append(handler)
        return self

    def regex_replace(self, pattern, replacement):
        def apply(path):
            data = path.read_bytes().decode()
            path.write_bytes(re.sub(pattern, replacement, data).encode())
        return self.call(apply)

    def add_line_if_missing(self, line):
        def apply(path):
            data = path.read_bytes().decode()
            if line not in data.splitlines():
                path.write_bytes((data + (line + '\n' if data.endswith('\n') else '\n' + line)).encode())
        return self.call(apply)

    def elf(self, *args):
        def apply(path):
            subprocess.run([os.environ.get("MOJITO_PATCHELF", "patchelf"), *args, path],
                           check=True)
        return self.call(apply)

    def replace_needed(self, old, new):
        return self.elf("--replace-needed", old, new)

    def remove_needed(self, name):
        return self.elf("--remove-needed", name)

    def clear_symbol_version(self, name):
        return self.elf("--clear-symbol-version", name)

    def run(self, path: Path):
        if path.suffix.lower() in (".apk", ".apex", ".capex"):
            raise ValueError("Package must remain unmodified during extraction")
        for operation in self.operations:
            operation(path)


def tune_display_boosts(path):
    """Set the Sun scroll boosts through the resource list, retaining the OEM XML layout."""
    from xml.etree import ElementTree as ET
    targets = {"0x00001080", "0x00001087"}
    overrides = {"0x4280C000": "607", "0x42834000": "1", "0x40800000": "1500",
                 "0x40800200": "1800", "0x40CAC000": "30"}

    def edit(match):
        data = match[0]
        if 'Target="sun"' not in data or 'Resources="' not in data:
            return data
        attrs = ET.fromstring(data).attrib
        if attrs.get("Id") not in targets:
            return data
        resources = [v.strip() for v in attrs["Resources"].split(",")]
        if len(resources) % 2:
            raise ValueError("Invalid perf resource list")
        pairs = dict(zip(resources[::2], resources[1::2]))
        if len(pairs) * 2 != len(resources):
            raise ValueError("Duplicate perf resource")
        pairs.update(overrides)
        value = ", ".join(part for pair in pairs.items() for part in pair)
        return re.sub(r'Resources="[^"]+"', f'Resources="{value}"', data)
    text = re.sub(r'<Config\s[^>]+/>', edit, path.read_text())
    ET.fromstring(text)
    path.write_text(text)
