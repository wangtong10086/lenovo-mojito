# Linux 桌面、Darling 与内核

[Android 源码构建](build.md) · [对应源码](sources.md) · [测试范围](testing.md)

只改 Android UI 或系统服务时，可以直接用 `prepare-build` 恢复本版输入。要替换下面任何一个组件，先完成该步骤，随后在**本地开发工作树**替换构建输入并自行签名。不要修改已经发布的签名清单。

## 组件边界

| 子系统 | 源码及入口 | 运行时位置或作用 |
| --- | --- | --- |
| Linux 6.6 | [GKI 说明](../kernel/tools/README.md) | 命名空间、虚拟渲染节点、SD 卡恢复和视频统计 |
| Android 侧服务 | [workstation](../workstation/) 与 [设备树](../device/lenovo/mojito/) | init、SELinux、启动与停止、离线安装、输入与显示 |
| KDE 与 Qt | [桌面源码](../workstation/chroot_src/) · [构建工具](../workstation/tools/) | KWin、Qt Quick、终端、音频、硬件加速和 btop |
| Debian | [版本锁](../workstation/locks/) | arm64 用户空间、软件包与许可文本 |
| Darwin 接口 | [补丁系列](../workstation/tools/darling-patches/SERIES) | Darling arm64 主机端、Mach-O 运行库及兼容后端 |

Linux 和 Android 共用内核。首次点开 Linux 时从本机离线载荷准备工作站。此步骤需要额外的数据分区空间。压缩包展开为 24 GiB 的 ext4 镜像，运行及后续扩容还需空间。已有用户目录和工作站镜像不能当作下一版的分发输入。终端在桌面内使用，未随社区构建启动网页终端。Darling 不附带商业 macOS 应用。

## 准备源码与独立目录

以下示例在本仓库根目录开始。建议使用 Linux ext4 上的新工作区和受控 Docker 主机。准备阶段需要网络，运行时构建和镜像组装不需要连接设备。

```bash
set -euo pipefail
code=$(pwd -P)
tool="$code/workstation/tools"
android="$HOME/mojito-android"
lab="$HOME/mojito-desktop"
mkdir "$lab"
sudo apt install fakeroot binutils dpkg-dev gpgv docker.io patch rsync xz-utils
./mojito download --profile sources
./mojito download --profile build
./mojito sources --with-guest --out "$lab/archives"
arc="$lab/archives"
"$tool/debian-inputs" guest "$lab/extra"
"$tool/debian-inputs" guest "$lab/extra" --verify-only
```

`guest` 只取 Bluedevil、GLU、fmt 和六个 GPU 依赖，共九包。若需复查完整 Debian 基线，可使用 `debian-inputs packages "$lab/packages"`。源码包已随 Release 提供。

```bash
mkdir "$lab/deb-src"
tar --zstd -xf "$arc/debian-sources.tar.zst" -C "$lab/deb-src"
"$tool/debian-inputs" sources "$lab/deb-src" --verify-only
```

## 重建内核与视频模块

在已准备的 Android 树中，按[内核脚本说明](../kernel/tools/README.md)的固定提交取回 Android Common Kernel、Clang 和 NDK。主机需安装内核构建依赖、QEMU arm64、kmod 及 pyelftools。用独立 `GKI_WORK`，其中 `common` 是干净 Git 工作树。`kernel.tar.zst` 是随版的源码副本，构建脚本会检查 Git 版本。

```bash
cd "$android"
export GKI_WORK="$android/out/mojito-chrome"
kdir="$android/device/lenovo/mojito-kernel"
JOBS=6 "$kdir/tools/build-pid-gki"
python3 -IB "$kdir/tools/check-pid-gki.py" "$GKI_WORK"
"$kdir/tools/smoke-pid-gki"
"$kdir/tools/smoke-sd-crc" --candidate
"$kdir/tools/build-video-busy" "$GKI_WORK/video.ko"
cmp "$kdir/Image-pidns" "$GKI_WORK/pid/arch/arm64/boot/Image"
cmp "$kdir/vendor_dlkm/mojito_video_busy.ko" "$GKI_WORK/video.ko"
cd "$code"
```

未改源码时用 `cmp` 对照发布输入。自定义内核应单独核查 ABI、模块、恢复环境和启动情况，再替换 Android 树内这两个文件。请保留原厂设备树和恢复路径。QEMU 的虚拟硬件测试无法代替真机，模拟 SD 主机只覆盖指定故障场景。

## 用 QEMU 检查发行版的桌面载荷

完成上面的内核构建后，可以在准备好的 Android 树上运行[桌面启动测试](../tools/smoke-guest)。需要 Ubuntu 的 `qemu-system-arm`、`g++`、`libzstd-dev`、`libssl-dev`、`e2fsprogs`，约 4 GiB 可用内存和能容纳 24 GiB 稀疏文件的 Linux 工作目录。先停止其他高内存编译任务。只使用你信任的本地编译器和内核工具。仅测试[首装程序](testing.md#linux-install)可以跳过内核构建和 QEMU。

```bash
cd "$code"
mkdir -p "$lab/tmp"
TMPDIR="$lab/tmp" python3 -IB tools/smoke-guest \
  --checkout "$android" --kernel-work "$GKI_WORK"
```

工具检查内核、四个本地 VirtIO 模块、桌面二进制和离线载荷的哈希，在临时目录解压并检查 ext4，再启动没有虚拟网卡的 ARM64 虚拟机。QEMU 和客机都以只读方式打开磁盘。运行环境只在虚拟机内存中建立，退出后自动清理。若你修改了内核或桌面文件，测试会提示输入与本版不一致。

检查覆盖 Debian 架构、btop、PipeWire、Fcitx5、Konsole、KWin、Darling 状态以及一个 Mach-O 命令。使用离屏 Qt，不启动完整桌面会话。它不涉及 Android 开机、平板图形驱动、触摸或真实外设。详见[测试范围](testing.md)。

## 重新生成 Darling

在 x86-64 Linux 上使用 Docker。构建主机须允许当前账户运行 Docker。工作目录需能容纳多套交叉编译树。并行度可由 `JOBS` 和 `SUBJOBS` 降低。首次下载耗时，使用上游固定提交，保持子仓库路径不变。

```bash
export MOJITO_DARLING_WORK="$lab/runtime"
rt="$MOJITO_DARLING_WORK"
export JOBS=4 SUBJOBS=2
"$tool/runtime-sources" --work "$rt" --fetch
"$tool/build-darling" --verify-patches
"$tool/build-darling" --apply-patches
"$tool/build-darling" --verify-source
"$tool/prepare-swift" "$rt" "$lab/swift-cache"
"$tool/classic-inputs" "$arc/root_part.zst" "$lab/classic"
docker build -t mojito-darling-builder:trixie-amd64 "$tool/darling-build"
docker build -t mojito-darling-builder:trixie-arm64-cross \
    -f "$tool/darling-build/Dockerfile.arm64-cross" "$tool/darling-build"
"$tool/build-darling" --build-native
"$tool/build-darling" --build-macho
"$tool/build-darling" --build-intel
"$tool/build-darling" --assemble "$rt/tcl8.6.19" "$lab/classic"
runtime="$rt/stage-unified/opt/darling"
python3 -IB "$tool/verify-darling" --stage "$runtime"
```

- `--build-native` 交叉编译 Linux arm64 核心和 FEX。`--build-macho` 与 `--build-intel` 分别构建 Darwin arm64 和兼容旧软件所需的 x86 切片。平板本身使用 arm64。
- 构建脚本在首次运行 CMake 时固定 `CMAKE_SKIP_RPATH=ON`。验证程序逐个架构检查 Mach-O 加载命令，拒绝指向构建容器 `/work/` 目录的搜索路径或库名。若使用旧缓存，请按上面的步骤在新目录重建并复查。
- `prepare-swift` 校验编译器下载及签名。可用 `--offline` 复用已核验的缓存。编译器只用于开发。
- `classic-inputs` 会在临时目录展开本版经核验的工作站载荷，只取出[清单指定的六个上游 Classic 文件](../workstation/tools/darling-build/classic-20261221.sha256)。它们是本流程复用的编译输入。源代码、资源和对应上游项目见 [Darling 清单](../workstation/locks/runtime-repos.json)与[许可说明](../NOTICE)。不使用已启动过的工作站。
- 修改 Darling 时请同步更新补丁、`SERIES` 和相应的校验条件，保留未修改的基线作对照。`--assemble` 需要新的输出目录，默认不构建 Chess 示例。

## 制作本地离线载荷

```bash
"$tool/build-offline-linux" "$runtime" local-1 "$lab/extra" \
    "$lab/desktop-1" "$arc/debian-base.tar.zst"
```

准备好上文的 QEMU 环境后，可以先验证自己的构建。`--local-guest` 从当前构建目录读取压缩和展开后的两份校验值，只用于本人可信的本地输出。内核、驱动和桌面库仍按本版清单检查。此选项不能和 `--install-from-cache` 同时使用。

```bash
cd "$code"
TMPDIR="$lab/tmp" python3 -IB tools/smoke-guest \
  --checkout "$android" --kernel-work "$GKI_WORK" --local-guest "$lab/desktop-1"
```

确认采用该版本后，将载荷复制到自己的派生版构建树，再执行 Android 构建和本机签名。

```bash
dest="$android/vendor/mojito/workstation/offline"
install -m644 "$lab/desktop-1/root_part.zst" "$lab/desktop-1/root_part.zst.sha256" "$dest/"
```

用 `fakeroot` 在普通用户下打包，文件系统创建后执行只读检查。压缩和展开后的 SHA-256 分开记录。镜像时间、UUID 或代码改变都会影响摘要，不应沿用此前的签名记录。只替换新装载荷不会自动把已使用的个人桌面重装一遍。

## KWin、Qt Quick 与图形组件

KWin 和 Qt 的构建分别保留原库、未修改的参考构建和补丁版本，核对 ABI 后再生成私有覆盖目录。需要准备上节的 Docker 交叉工具链。使用从未启动的版本载荷做参考。主机需安装 `dpkg-dev`、`gpgv`、`g++` 和 `binutils`。内存有限时先设 `export JOBS=2`。

```bash
kw="$lab/deb-src/debian/pool/main/k/kwin"
qt="$lab/deb-src/debian/pool/main/q/qt6-declarative"
zstd -d --sparse "$arc/root_part.zst" -o "$lab/reference.ext4"
"$tool/kwin-build/build" "$kw" "$lab/reference.ext4" "$lab/kwin"
ring="$lab/kwin/verify/trustedkeys.gpg"
echo "052303f4083e56def3c82a94b16954e41bbd96b81624fc5a275791d2540bef2d  $ring" | sha256sum -c -
gpgv --keyring "$ring" "$qt/qt6-declarative_6.8.2+dfsg-7.dsc"
debugfs -R "dump /usr/lib/aarch64-linux-gnu/libQt6Quick.so.6.8.2 $lab/libQt6Quick.so.6.8.2" \
    "$lab/reference.ext4"
docker build -t mojito-qt-builder:q28 -f "$tool/qt-build/Dockerfile" "$tool/qt-build"
"$tool/qt-build/build" "$qt" "$lab/libQt6Quick.so.6.8.2" "$lab/qt"
"$tool/qt-build/bundle" "$lab/qt" "$lab/qt-quick"
"$tool/qt-build/bundle" --check "$lab/qt-quick"
```

KWin 脚本会提取并核验 Debian 开发者密钥环。上面的 `gpgv` 复用它验证 Qt 源码描述文件，签名者指纹为 `5F2A9FB82FA6C1E1077007072D191C8843B13F4D`。Qt 构建容器另行验证 Debian 的发行版签名、源码索引和包摘要。容器不带开发者密钥环，`dpkg-source` 解包时可能提示无法核验内联签名。若主机签名验证或容器索引核验失败，请先排查，不要继续使用这些输入。

`build-desktop` 使用 Linux **arm64** Docker 构建环境，需有原生 arm64 构建机，或已具备透明运行 arm64 容器能力的主机。若分开构建，保持对应的工作树、桌面基线、KWin 输出和源码包一致。该脚本将更新开发工作树内的 `prebuilt/`，只在准备好的独立树运行。

```bash
cd "$android"
vendor/mojito/workstation/tools/build-desktop "$arc/debian-base.tar.zst" "$kw" all "$lab/kwin"
```

也可把 `all` 换成 `bridges`、`btop`、`display` 或 `gpu`。`display` 与配套 KWin 构建在 `$lab/kwin/desktop-pair` 生成组合。确认版本及安装检查后，将组合与 `$lab/qt-quick` 分别作为 `offline/kwin-pair` 和 `offline/qt-quick`。勿混用不同版本的库和入口程序。有关滚动、动画和回退测试请参阅 [Qt 验证方法](../workstation/tools/qt-build/README.md)。

完成所需的替换后，回到 [Android 编译和自签流程](build.md)。
