# Qt Quick scrolling and animation tests

The ARM64 desktop uses Debian trixie Qt 6.8.2. A Wayland finger scroll
can start and move within the same millisecond. The first pixel packet
must contribute distance even when its velocity is unknown. A recognized
scroll already has an axis, so Flickable can apply that packet without
subtracting the mouse-drag threshold. Unphased wheels retain their usual
line count, acceleration and sign.

During default rebound, the displayed coordinate settles on the edge
once the remaining overshoot is below 1/32 of both a logical and a
physical pixel. The overshoot property follows the original timeline.
Custom rebounds, pixel alignment, bounds clamping and ongoing drags
keep their own placement rules. Test programmatic positioning, magnified
and nested views, visible travel and the final movement state on each build.

In the vsync-paced threaded loop with one window, a regular GUI animation
tick runs before polishing and synchronization. The first painted frame can
then contain a new scroll position. The next update uses the existing
window request mechanism. Exposure, timer-based animation, multiple windows
and unthrottled rendering keep Qt's scheduling. Check the window again after
animation callbacks, which can hide or close it.

Use the native stage of the workstation KWin builder as
`mojito-kwin-builder:k27-native`. Its APT indexes must contain the signed
trixie source record for qt6-declarative 6.8.2+dfsg-7. Build on Linux ext4.

```sh
docker build -t mojito-qt-builder:q28 -f tools/qt-build/Dockerfile tools/qt-build
tools/qt-build/build "$archives" "$guest/libQt6Quick.so.6.8.2" "$new_build"
```

The builder checks the source archives against both a pinned manifest
and the archive-signed Sources index, builds offline and compares both
ELF interfaces with the installed Debian library. The Debian archive
signature authenticates the source package even when the Debian
maintainer key for the separate .dsc signature is unavailable in the
image. Keep the signed archive record, package list, builder image ID,
source archives and emitted hashes with the local build. The builder takes
`SOURCE_DATE_EPOCH` from the signed package's changelog. To reproduce the
build, compare the two `SHA256SUMS` files and the libraries themselves.

Run the following in a disposable ARM64 test directory with the
`ref` and `patched` output directories. The fixture needs the Qt Quick,
QML development and matching runtime modules.

```sh
c++ -std=c++17 -O2 -Wall -Wextra -Werror test-scroll.cpp -o test-scroll \
    $(pkg-config --libs --cflags Qt6Quick Qt6Qml)
export QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QML_DISABLE_DISK_CACHE=1
./test-scroll --standard
LD_LIBRARY_PATH="$PWD/ref" ./test-scroll --standard
LD_LIBRARY_PATH="$PWD/patched" ./test-scroll
```

Check that all three print the same detent distance. In the accelerated
Wayland session use a fresh shell without the offscreen overrides. Exercise
single window, hide, close, two windows, and single window again. Repeat
without an override and with the unmodified reference.

```sh
c++ -std=c++17 -O2 -Wall -Wextra -Werror test-animation.cpp -o test-animation \
    $(pkg-config --libs --cflags Qt6Quick Qt6Qml)
QT_QPA_PLATFORM=wayland QSG_RENDER_LOOP=threaded QSG_RHI_BACKEND=vulkan \
    LD_LIBRARY_PATH="$PWD/patched" ./test-animation --vulkan
```

Package the verified library in a new directory and test its installation
against a disposable Debian layout on the host.

```sh
tools/qt-build/bundle "$new_build" "$bundle"
tools/qt-build/bundle --check "$bundle"
unshare -Ur tools/qt-build/test-install "$bundle" "$guest/libQt6Quick.so.6.8.2"
```

The local development build stages the two bundle files in `offline/qt-quick`.
The session loader selects the private directory for accelerated Plasma
and D-Bus clients after checking the desktop pair and both library digests.
System packages, recovery rendering and the compositor retain the original
library. Repeat the Wayland motion comparison on the target before activation.
