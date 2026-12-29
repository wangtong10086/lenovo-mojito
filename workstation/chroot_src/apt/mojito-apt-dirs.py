#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""Keep Debian's downloader and its parent separate on the workstation ext4."""

import errno
import os
from pathlib import Path
import pwd
import stat
import struct
import sys


# Linux POSIX ACL xattr v2. The guest includes Python but not setfacl.
ACCESS = "system.posix_acl_access"
USER_OBJ, USER, GROUP_OBJ, MASK, OTHER = 1, 2, 4, 16, 32
NO_ID = 0xffffffff


def named_acl(mode, uid, permissions):
    group = (mode >> 3) & 7
    entries = (
        (USER_OBJ, (mode >> 6) & 7, NO_ID),
        (USER, permissions, uid),
        (GROUP_OBJ, group, NO_ID),
        (MASK, group | permissions, NO_ID),
        (OTHER, mode & 7, NO_ID),
    )
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *e) for e in entries)


def access_acl(path):
    try:
        return os.getxattr(path, ACCESS, follow_symlinks=False)
    except OSError as error:
        if error.errno != errno.ENODATA:
            raise
        return None


def trusted_parent(parent):
    # Check from / down, before attempting to create anything. APT's own
    # cache cleanup or an image builder can leave lists or archives absent.
    for p in (*reversed(parent.parents), parent):
        if p == parent:
            p.mkdir(mode=0o755, exist_ok=True)
        info = p.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o022:
            raise PermissionError(f"Unsafe APT parent {p}")
    return parent


def prepare_cache(parent, name, uid, mode):
    # Only the trusted parent can replace these directory entries. Never
    # follow links, or change an arbitrary path from APT's command line.
    path = parent / name
    path.mkdir(mode=0o700, exist_ok=True)
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid not in (0, uid):
        raise PermissionError(f"Unexpected APT directory {path}")
    # An owner-only _apt directory also excludes uid 0 here. Make root the
    # owner and give only the sandbox user an additional write grant.
    if (info.st_uid, info.st_gid) != (0, 0):
        os.chown(path, 0, 0, follow_symlinks=False)
    wanted = named_acl(mode, uid, 7)
    if access_acl(path) != wanted:
        os.setxattr(path, ACCESS, wanted, follow_symlinks=False)


def prepare_apt():
    if os.getuid() != 0:
        return
    uid = pwd.getpwnam("_apt").pw_uid
    if uid == 0:
        raise PermissionError("Invalid APT sandbox uid")
    lists = trusted_parent(Path("/var/lib/apt/lists"))
    archives = trusted_parent(Path("/var/cache/apt/archives"))
    prepare_cache(lists, "partial", uid, 0o700)
    prepare_cache(archives, "partial", uid, 0o700)
    prepare_cache(lists, "auxfiles", uid, 0o755)


def prepare_home():
    # Run as the owner, without following user links or recursing into
    # private data. Do not replace any user-managed ACL or set a default ACL.
    user = pwd.getpwnam("droid")
    if os.getuid() != user.pw_uid or user.pw_uid == 0:
        raise PermissionError("Expected desktop user")
    home = Path(user.pw_dir)
    if home != Path("/home/droid") or home.is_symlink():
        raise PermissionError("Unexpected desktop home")
    for path in (home, home / "Downloads", home / "Desktop"):
        try:
            info = path.lstat()
        except FileNotFoundError:
            continue
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != user.pw_uid:
            continue
        if info.st_mode & 5 == 5 or access_acl(path) is not None:
            continue
        os.setxattr(path, ACCESS, named_acl(info.st_mode, 0, 5),
                    os.XATTR_CREATE, follow_symlinks=False)


if __name__ == "__main__":
    if sys.argv[1:] == ["--home"]:
        prepare_home()
    elif len(sys.argv) == 1:
        prepare_apt()
    else:
        sys.exit("Usage: mojito-apt-dirs.py [--home]")
