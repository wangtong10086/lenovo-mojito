# SPDX-License-Identifier: Apache-2.0
"""Read-only comparison of Repo checkouts, excluding separately verified patches and inputs."""
from collections import Counter
import hashlib
import os
import re
import stat
import subprocess

from identity import require


def git(directory, *args):
    env = dict(LANG="C", PATH="/usr/bin:/bin", GIT_CONFIG_NOSYSTEM="1",
               GIT_CONFIG_GLOBAL="/dev/null", GIT_NO_LAZY_FETCH="1", GIT_OPTIONAL_LOCKS="0",
               GIT_TERMINAL_PROMPT="0", GIT_ALLOW_PROTOCOL="file", GIT_NO_REPLACE_OBJECTS="1")
    return subprocess.check_output(
        ["git", "-C", directory, "-c", "core.hooksPath=/dev/null", "-c", "gc.auto=0", *args],
        stdin=subprocess.DEVNULL, env=env)


def crlf_checkout(directory, revision, name, oid, file):
    """Allow only a CRLF conversion specified at the pinned revision. Never run a checkout filter."""
    keys = ("eol", "filter", "working-tree-encoding", "ident", "text")
    fields = git(directory, "check-attr", "--source=" + revision, "-z", *keys, "--", name)
    rows = fields.removesuffix(b"\0").split(b"\0")
    attrs = dict(zip(rows[1::3], rows[2::3]))
    if (len(rows) != 3 * len(keys) or set(rows[::3]) != {os.fsencode(name)}
            or attrs.get(b"eol") != b"crlf" or attrs.get(b"text") == b"unset"
            or any(attrs.get(k.encode()) != b"unspecified" for k in keys[1:4])):
        return False
    raw = git(directory, "cat-file", "blob", oid)
    return (b"\0" not in raw and b"\r\n" not in raw
            and file.read_bytes() == raw.replace(b"\n", b"\r\n"))


def path_id(name):
    # Storing just the identifier bounds memory for large Android trees.
    require(name and not name.startswith("/") and ".." not in name.split("/"),
            "Invalid checkout entry " + name)
    return hashlib.sha256(os.fsencode(name)).digest()


def inventory(top, skip, reviewed):
    paths = set()

    def stop(error):
        raise error

    for folder, dirs, files in os.walk(top, onerror=stop):
        base = os.path.relpath(folder, top)
        prefix = "" if base == "." else base + "/"
        for name in dirs.copy():
            if prefix + name in skip:
                dirs.remove(name)
            elif os.path.islink(os.path.join(folder, name)):
                files.append(name)
                dirs.remove(name)
        for name in files:
            relative = prefix + name
            if relative not in skip and relative not in reviewed:
                paths.add(path_id(relative))
    return paths


def check_blob(directory, project, revision, name, file, mode, oid, prepare, counts):
    info = file.lstat()
    label = project + "/" + name
    if mode == b"120000":
        require(stat.S_ISLNK(info.st_mode), "Expected a symlink at " + label)
        target = os.readlink(os.fsencode(file))
        digest = hashlib.sha1(b"blob %d\0" % len(target) + target)
        require(digest.hexdigest() == oid, "Changed symlink " + label)
        counts["symlinks"] += 1
        return
    require(stat.S_ISREG(info.st_mode) and mode in (b"100644", b"100755") and
            bool(info.st_mode & stat.S_IXUSR) == (mode == b"100755"), "Changed file mode " + label)
    webview = project in prepare["WEBVIEW"] and name == "webview.apk"
    if webview:
        expected, size = prepare["pointer_info"](git(directory, "cat-file", "blob", oid))
        require(size == info.st_size, "Wrong LFS size " + label)
        digest = hashlib.sha256()
    else:
        expected = oid
        digest = hashlib.sha1(b"blob %d\0" % info.st_size)
    with os.fdopen(os.open(file, os.O_RDONLY | os.O_NOFOLLOW), "rb") as src:
        while data := src.read(1 << 20):
            digest.update(data)
    if digest.hexdigest() != expected:
        require(not webview and crlf_checkout(directory, revision, name, oid, file),
                "Content differs from the pinned object " + label)
        counts["crlf"] += 1
    counts["lfs" if webview else "regular"] += 1


def check(reference, top, projects, prepare, reviewed):
    """Check every installed path outside of Repo metadata, Android out/ and the five overlays."""
    skip = {".repo", "out", *prepare["OVERLAYS"].values()}
    skip.update(node.get("path", node.get("name")) + "/.git" for node in projects)
    pending = inventory(top, skip, reviewed)
    counts = Counter()

    def consume(path):
        key = path_id(path)
        require(key in pending, "Missing or repeated checkout file " + path)
        pending.remove(key)
        return top / path

    for i, node in enumerate(projects, 1):
        project = node.get("path", node.get("name"))
        revision = node.get("revision")
        require(re.fullmatch("[0-9a-f]{40}", revision), "Unpinned project " + project)
        directory = prepare["within"](reference, project)
        prepare["within"](top, project)
        tree = git(directory, "ls-tree", "-rz", revision)
        for line in tree.split(b"\0"):
            if not line:
                continue
            entry, raw = line.split(b"\t", 1)
            mode, kind, oid = entry.split()
            name = os.fsdecode(raw)
            relative = project + "/" + name
            if (kind, mode) == (b"commit", b"160000"):
                # Gitlinks describe another repository, not files to install.
                counts["gitlinks"] += 1
            elif relative not in reviewed:
                require(kind == b"blob", "Unexpected Git entry " + relative)
                check_blob(directory, project, revision, name, consume(relative), mode,
                           oid.decode("ascii"), prepare, counts)
        for rule in node:
            target = consume(rule.attrib["dest"])
            source = top / project / rule.attrib["src"]
            if rule.tag == "linkfile":
                require(target.is_symlink() and target.resolve() == source.resolve(),
                        "Changed Repo link " + str(target))
            else:
                require(rule.tag == "copyfile" and not target.is_symlink() and target.is_file()
                        and target.read_bytes() == source.read_bytes(), "Changed Repo copy " + str(target))
            counts[rule.tag] += 1
        if i % 100 == 0:
            print("Compared", i, "of", len(projects), "projects", flush=True)
    require(not pending, f"{len(pending)} unexpected checkout files. Use a clean working tree.")
    print("Verified unchanged upstream paths", dict(counts), flush=True)
    return counts
