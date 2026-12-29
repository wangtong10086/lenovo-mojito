#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
src=$(dirname "$0")
dir=$(mktemp -d)
trap 'rm -rf -- "$dir"' EXIT
unset MOJITO_INSTALL_FAULT
g++ -std=c++17 -Wall -Wextra -Werror -DMOJITO_INSTALLER_HOST_TEST \
    "$src/install_linux.cpp" "$src/test_storage.cpp" -Wl,--wrap=fstatvfs,--wrap=write,--wrap=fsync \
    -lzstd -lcrypto -o "$dir/install"
cd "$dir"
mkdir stage dest tree
printf 'test\n' > tree/marker
truncate -s 64M original
mke2fs -q -t ext4 -d tree original
zstd -q original -o payload
digest() { sha256sum stage/root_part.zst | cut -c1-64 > stage/root_part.zst.sha256; }
reject() {
    local rc=0
    ./install stage dest || rc=$?
    if [[ $rc != "$1" ]]; then
        printf 'Unexpected install result for %s. Expected %s, received %s\n' \
            "${MOJITO_INSTALL_FAULT:-input}" "$1" "$rc" >&2
    fi
    [[ $rc == "$1" && ! -e dest/root_part && ! -e dest/.root_part.mojito-install ]]
}
reject 12
cp payload stage/root_part.zst
digest
printf x >> stage/root_part.zst
reject 12
digest
reject 12
head -c -4 payload >stage/root_part.zst
digest
reject 12
truncate -s 32M bogus
zstd -fq bogus -o stage/root_part.zst
digest
reject 12
cp payload stage/root_part.zst
digest
ln -s ../original dest/root_part
[[ $(./install stage dest || echo "$?") == 11 ]]
test -L dest/root_part
unlink dest/root_part
flock dest bash -c './install stage dest || test "$?" = 10'
test ! -e dest/root_part
for fault in initial-space budget-space write-space write-quota sync-space; do
    MOJITO_INSTALL_FAULT=$fault reject 14
done
for fault in stat-io write-io sync-io; do
    MOJITO_INSTALL_FAULT=$fault reject 13
done
echo 'PASS: low storage, quota and I/O failures before, during and after writing'
printf interruption > dest/.root_part.mojito-install
./install stage dest
cmp original dest/root_part
e2fsck -fn dest/root_part
[[ $(stat -c %a dest/root_part) == 600 ]]
(( $(stat -c %b dest/root_part) * 512 < 32*1024*1024 ))
echo existing-workstation >dest/root_part
./install missing-payload dest
grep -qx existing-workstation dest/root_part
echo 'PASS: sparse install, hash, truncation, trailing bytes, format, links, lock, interruption and existing guest'
