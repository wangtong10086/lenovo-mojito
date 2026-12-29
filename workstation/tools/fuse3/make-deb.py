#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Make a local Debian package. Use the original maintainer scripts and config."""
import gzip
import hashlib
import os
from pathlib import Path
import subprocess
import sys

OLD = '3.17.2-3'
NEW = OLD + '+mojito1'
BIN = 'usr/bin/fusermount3'
STOCK = '96a341712e078b819fb341b6cbfdd944abd0fb68e5c0954fb24c0f5097744e44'
TRIXIE = '713b5cb7d1a035a14d8267446796f4de02805381d657c2130cad25769b86894e'
CHANGE = f"""fuse3 ({NEW}) trixie; urgency=medium

  * Rebuild only fusermount3 from the Debian sources for Mojito.
  * Avoid requesting write access to procfs mount tables.
  * Check mount ownership before auto-unmount and traverse as the caller.

 -- Mojito Workstation <workstation@localhost>  Sat, 26 Dec 2026 00:00:00 +0000

"""


def check(test, error):
    if not test:
        raise ValueError(error)


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(*args):
    subprocess.run(args, check=True, stdin=subprocess.DEVNULL)


def package(stock, exe, out):
    check(not out.exists() and out.name == f'fuse3_{NEW}_arm64.deb', 'output')
    check(digest(stock) == TRIXIE and not stock.is_symlink(), 'unexpected input deb')
    elf = exe.read_bytes()
    check(elf[:6] == b'\x7fELF\x02\x01' and elf[16:20] == b'\x03\x00\xb7\x00',
          'expected ARM64 PIE executable')
    root = out.parent / 'package-root'
    check(not root.exists() and not root.is_symlink(), 'use a new build directory')
    run('dpkg-deb', '--raw-extract', stock, root)
    path = root / BIN
    check(digest(path) == STOCK and not path.is_symlink(), 'stock executable changed')
    path.write_bytes(elf)
    path.chmod(0o755)  # The Debian postinst respects local statoverrides.
    conf = root / 'DEBIAN'
    info = conf / 'control'
    lines = info.read_text().splitlines()
    i = lines.index('Version: ' + OLD)
    lines[i] = 'Version: ' + NEW
    i = next(i for i, v in enumerate(lines) if v.startswith('Maintainer: '))
    lines[i:i+1] = ['Maintainer: Mojito Workstation <workstation@localhost>',
                    'Original-' + lines[i], 'Source: fuse3 (' + OLD + ')']
    log = root / 'usr/share/doc/fuse3/changelog.Debian.gz'
    log.write_bytes(gzip.compress(CHANGE.encode() + gzip.decompress(log.read_bytes()), mtime=0))
    size = sum(1 if p.is_dir() and not p.is_symlink() else (p.lstat().st_size+1023)//1024
               for p in root.rglob('*') if p != conf and conf not in p.parents)
    lines[lines.index('Installed-Size: 185')] = 'Installed-Size: ' + str(size)
    info.write_text('\n'.join(lines) + '\n')
    sums = conf / 'md5sums'
    names = [e.split('  ', 1)[1] for e in sums.read_text().splitlines()]
    check(BIN in names and str(log.relative_to(root)) in names, 'missing Debian manifest entry')
    # Debian package metadata format only. Source and delivery checks use SHA-256.
    sums.write_text(''.join(hashlib.md5((root/n).read_bytes(), usedforsecurity=False).hexdigest()
                            + '  ' + n + '\n' for n in names))
    os.environ['SOURCE_DATE_EPOCH'] = '1798243200'
    for p in [root, *root.rglob('*')]:
        os.utime(p, (1798243200, 1798243200), follow_symlinks=False)
    run('dpkg-deb', '--root-owner-group', '--threads-max=1', '-Zxz', '-z6',
        '--build', root, out)
    print(digest(exe), ' fusermount3')
    print(digest(out), ' ' + out.name)


if __name__ == '__main__':
    package(*map(Path, sys.argv[1:]))
