# SPDX-License-Identifier: Apache-2.0
"""Validate the local FUSE update without running its installer on the host."""
import hashlib
import io
from pathlib import Path
import re
import subprocess
import tarfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DEB = ROOT / 'prebuilt/mojito-fuse3.deb'
SCRIPT = (ROOT / 'chroot_src/apt/mojito-fuse3.sh').read_text()
BUILD = (ROOT / 'tools/fuse3/build').read_text()
SETUP = (ROOT / 'scripts/mojito-linux-setup').read_text()


def get(file, member):
    return file.extractfile('./' + member).read()


def payload(option):
    data = subprocess.check_output(['dpkg-deb', option, DEB])
    return tarfile.open(fileobj=io.BytesIO(data), mode='r:')


class FuseUpdateTest(unittest.TestCase):
    def test_deb_and_executable(self):
        with payload('--fsys-tarfile') as data:
            executable = get(data, 'usr/bin/fusermount3')
            self.assertEqual(executable[0:6], b'\x7fELF\x02\x01')
            self.assertEqual(executable[16:20], b'\x03\x00\xb7\x00')
            for member in data:
                self.assertEqual((member.uid, member.gid), (0, 0))
                self.assertEqual(member.mode & 0o6000, 0)
            self.assertEqual(data.getmember('./usr/bin/fusermount3').mode, 0o755)
        for label, binary in [('deb', DEB.read_bytes()), ('built', executable)]:
            digest = hashlib.sha256(binary).hexdigest()
            self.assertIn(label + '=' + digest + '\n', SCRIPT)
            self.assertIn(digest, BUILD)

    def test_maintainer_scripts(self):
        with payload('--ctrl-tarfile') as control:
            info = get(control, 'control').decode()
            self.assertIn('Version: 3.17.2-3+mojito1\n', info)
            self.assertIn('Architecture: arm64\n', info)
            self.assertIn('libfuse3-4 (= 3.17.2-3)', info)
            self.assertNotIn('./prerm', control.getnames())
            for member in ('preinst', 'postinst', 'postrm'):
                digest = hashlib.sha256(get(control, member)).hexdigest()
                self.assertIn('info/fuse3.' + member + ')" = ' + digest, SCRIPT)

    def test_startup(self):
        self.assertIn('3<"$STAGE_DIR/mojito-fuse3.deb" <"$STAGE_DIR/mojito-fuse3.sh"', SETUP)
        self.assertLess(SCRIPT.index('sha "$d/update.deb"'), SCRIPT.index('dpkg --force-confold'))
        self.assertIn('[ ! -e "$stamp" ] && [ ! -L "$stamp" ] || exit 0', SCRIPT)
        self.assertIn('dpkg-statoverride --list', SCRIPT)
        self.assertIn('dpkg-divert --list', SCRIPT)
        self.assertNotIn('chmod ', SCRIPT)
        first = SETUP.partition("<<'FIRST_INSTALL'")[2].partition('\nFIRST_INSTALL')[0]
        self.assertIn('dpkg --triggers-only libc-bin', first)
        self.assertIn('Triggers-Pending: ldconfig', first)
        self.assertEqual(SETUP.count('dpkg --triggers-only'), 1)
        self.assertNotRegex(SETUP, r'getprop\s+["\x27]?net\.dns')

    def test_rebuild_inventory(self):
        pins = (ROOT / 'tools/fuse3/SHA256SUMS').read_text().splitlines()
        self.assertTrue(all(re.fullmatch(r'[a-f0-9]{64}  [\w.+-]+', p) for p in pins))
        names = [p.split()[1] for p in pins]
        self.assertEqual(len(set(names)), len(names))
        for name in ('fuse3_3.17.2-3_arm64.deb', 'fuse3_3.17.2-3.dsc',
                     'fuse3_3.17.2.orig.tar.gz', 'fuse3_3.17.2-3.debian.tar.xz'):
            self.assertIn(name, names)


if __name__ == '__main__':
    unittest.main()
