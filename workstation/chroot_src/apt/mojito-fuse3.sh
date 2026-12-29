#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run inside Debian before starting clients. FD 3 is a ROM-owned Debian package.
# Do not unpack files over a live package or supersede an admin / distro update.
set -eu
cd /
umask 022
export LC_ALL=C DEBIAN_FRONTEND=noninteractive
stamp=/var/lib/mojito-fuse3-1.applied
bin=/usr/bin/fusermount3
base=96a341712e078b819fb341b6cbfdd944abd0fb68e5c0954fb24c0f5097744e44
built=0ad30374af05969c8629868fdced17a2d849dd8544665f4ba733e32c6b067c1f
deb=9b4aab7971f0a9fe0efa60ed321f8fcfcb320461273998f8a4f165791fab9428
keep() { echo "Keeping Debian fuse3 ($1)" >&2; exit 0; }
sha() { sha256sum "$1" | cut -c1-64; }
clean() {
    result=$("$@") || return 1
    [ -z "$result" ]
}

[ "$(id -u)" = 0 ] && [ "$(dpkg --print-architecture)" = arm64 ] || exit 10
[ ! -e "$stamp" ] && [ ! -L "$stamp" ] || exit 0
[ ! -e /etc/mojito-fuse3.disabled ] && [ ! -L /etc/mojito-fuse3.disabled ] || keep disabled
for d in /usr /usr/bin /var /var/lib /var/lib/dpkg /var/lib/dpkg/info; do
    [ "$(stat -c '%a:%u:%g:%F' "$d")" = 755:0:0:directory ] || keep layout
done
[ ! -L "$bin" ] && [ -f "$bin" ] &&
    [ "$(stat -c '%a:%u:%g:%h' "$bin")" = 4755:0:0:1 ] || keep permissions
version=$(dpkg-query -W -f='${Status} ${Version} ${Architecture}' fuse3) || keep absent
case "$version" in
    'install ok installed 3.17.2-3 arm64') [ "$(sha "$bin")" = "$base" ] || keep modified ;;
    'install ok installed 3.17.2-3+mojito1 arm64') [ "$(sha "$bin")" = "$built" ] || keep modified ;;
    *) keep version ;;
esac
[ ! -e /usr/sbin/update-initramfs ] || keep initramfs
for path in /bin/fusermount3 "$bin"; do
    if dpkg-statoverride --list "$path" >/dev/null; then keep statoverride; else
        [ "$?" = 1 ] || keep statoverride
    fi
    clean dpkg-divert --list "$path" || keep diversion
done
clean dpkg --audit || keep pending
clean dpkg --verify fuse3 || keep modified
[ "$(dpkg-query -W -f='${Status} ${Version}' libfuse3-4)" = 'install ok installed 3.17.2-3' ] || keep library
[ ! -e /var/lib/dpkg/info/fuse3.prerm ] || keep prerm
[ "$(sha /var/lib/dpkg/info/fuse3.preinst)" = 649f885a24469c04b5eb7369a916c86bb531b161fc38344b649ad6ba683a8cf3 ] &&
[ "$(sha /var/lib/dpkg/info/fuse3.postinst)" = 6c147280d7e73270a6297a2a87a603cb665d12f0d0eafee2cb15b73cb5c16b39 ] &&
[ "$(sha /var/lib/dpkg/info/fuse3.postrm)" = 175c634ff8736ad5a1870d8f7be8a99fd08f3cc22bfb0f70c31328f39bc12c39 ] || keep scripts

d=$(mktemp -d /var/lib/.mojito-fuse.XXXXXXXX)
cleanup() { rm -f -- "$d/update.deb" "$d/ok"; rmdir -- "$d"; }
trap cleanup EXIT
if [ "$version" = 'install ok installed 3.17.2-3 arm64' ]; then
    cat <&3 > "$d/update.deb"
    [ "$(sha "$d/update.deb")" = "$deb" ] || exit 11
    # dpkg owns locking, file installation, conffiles and the packaged postinst.
    dpkg --force-confold --install "$d/update.deb" </dev/null 3<&-
fi
[ "$(dpkg-query -W -f='${Status} ${Version}' fuse3)" = 'install ok installed 3.17.2-3+mojito1' ]
[ ! -L "$bin" ]
[ "$(sha "$bin")" = "$built" ]
[ "$(stat -c '%a:%u:%g:%h' "$bin")" = 4755:0:0:1 ]
clean dpkg --verify fuse3
clean dpkg --audit
# A later manual rollback stays in place.
printf '%s\n' "$built" > "$d/ok"
mv -T "$d/ok" "$stamp"
