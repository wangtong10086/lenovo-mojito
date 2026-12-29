# 从源码构建 Android 17

[首页](../README.md) · [仅组装](assembly.md) · [桌面与内核](workstation.md) · [签名](signing.md)

已有匹配原包且只想生成本版镜像时，运行 [`mojito assemble`](assembly.md) 即可。下面的步骤适合修改系统服务、界面、隐私功能、硬件适配或 Linux 启动逻辑的开发者。

## 工作区

使用 x86-64 Linux、大小写敏感的本地文件系统及普通用户。WSL2 请在发行版的 ext4 内构建。避开带空格的路径、网络卷和 Windows 盘符挂载。源码、Android 输出、私有的原厂文件、签名身份和分发目录各自独立。构建前确认宿主物理卷与 Linux 文件系统均有足够空间。

参考 [Android 开发环境](https://source.android.com/docs/setup/start/requirements) 配置 64 GiB 内存。上游建议至少 400 GB 磁盘空间。本项目还有 Linux、签名中间文件和归档，建议为一次完整工作区预留 800 GiB 以上。多套输出、全量历史或本地镜像需另计。

先安装[主机工具](assembly.md#host)，再准备 Repo、Git LFS 及编译依赖。使用 [Repo 官方安装说明](https://source.android.com/docs/setup/download) 中的启动器，配置自己的 Git 用户信息。

```bash
sudo apt install git-lfs gnupg flex bison build-essential curl libc6-dev-i386 \
  lib32z1-dev libgl1-mesa-dev libx11-dev libxml2-utils x11proto-core-dev \
  xsltproc fontconfig libncurses-dev libssl-dev bc rsync libelf-dev \
  python3-protobuf python3-venv
repo version
git lfs version
```

## 取回与检查源码

从检出的本仓库标签根目录开始。以下命令可在同一个 Bash 会话依次执行。若未运行过提取步骤，先按[原包说明](assembly.md#factory)把本人的原包提取至 `$base/factory`。每次准备基线都使用新的 Android 目录。

```bash
set -euo pipefail
code=$(pwd -P)
base="$HOME/mojito-local"
android="$HOME/mojito-android"
test "$(git describe --tags --exact-match)" = v0.1.0-preview.1
mkdir "$android"
cd "$android"
repo init -u https://github.com/wangtong10086/lenovo-mojito.git \
    -b refs/tags/v0.1.0-preview.1 -m manifests/default.xml \
    --git-lfs --no-clone-bundle --partial-clone --clone-filter=blob:limit=10M
repo sync -c --no-tags -j4
cd "$code"
python3 -IB tools/prepare-source.py "$android" --fetch-webview
python3 -IB tools/prepare-source.py "$android" --check
python3 -IB tools/prepare-source.py "$android"
python3 -IB tools/review-sources.py "$android" --compare "$android"
```

[清单](../manifests/default.xml)逐项固定上游 Git 提交。准备脚本检查各项目当前提交和受跟踪文件，再验证[补丁顺序和哈希](../patches/series.json)，最后写入设备、内核、Linux、隐私和提取规则。只在干净目录执行一次。遇到不能获取的提交请核对远端和网络，勿静默改为分支最新版本。局部同步只适合检查单个上游项目。

**同步成功后还要核对 WebView。** 如果系统没有配置 Git LFS 过滤器，`webview.apk` 可能仍是百余字节的指针。`--fetch-webview` 检查四个架构的上游提交，只对未改动的指针执行 Git LFS 下载，并逐份按上游指针记录的长度和 SHA-256 验证。可在网络中断后重跑。若没有 LFS 过滤器，仅在这四个新检出的子仓库中配置过滤器，使 Git 能识别已展开的 APK。这一步不应用补丁，不安装 Git 钩子，也不修改全局 Git 配置。若已有文件内容不符，请先保留本地改动并检查检出目录。离线使用完整缓存时，可直接执行 `--check`。

| 仓库路径 | Android 工作树位置 |
| --- | --- |
| `device/lenovo/mojito` | `device/lenovo/mojito` |
| `kernel` | `device/lenovo/mojito-kernel` |
| `privacy` | `vendor/mojito/privacy` |
| `workstation` | `vendor/mojito/workstation` |
| `extract/build` | `vendor/lenovo/mojito` |

## 准备输入和构建

准备源码时会将 `manifests/default.xml` 复制到设备目录。编译器通过专用规则把这份公开基线装入 `/product/etc/build-manifest.xml`。构建脚本和签名检查都会核对文件内容。你的本地 Repo 远端和附加清单不会被写到这份文件中。若维护派生版本，请一并更新锁定的清单及补丁。

```bash
./mojito doctor
./mojito download --profile build
./mojito prepare-build --checkout "$android" --factory "$base/factory"
python3 -IB "$code/tools/review-sources.py" "$android" --compare "$android" --with-inputs
cd "$android"
export JOBS=3
export SOURCE_DATE_EPOCH=1798520179
"$code/tools/build-android"
python3 -IB "$code/tools/check-dex.py" --checkout "$android"
```

`prepare-build` 验证签名清单、[独立构建输入](../manifests/build-inputs.json)和 Linux 镜像，再放置经过校验的本地厂商文件。内核 UAPI 从 Bionic、仓库源码与摘要固定的头文件生成。首次需要联网获取额外头文件，有缓存后可用 `--offline`。已有同名文件不同会停止。

`--with-inputs` 复核上表中 5 个目录的完整文件清单、补丁、原厂文件、预编译输入和 Linux 载荷，并逐项检查归档中的 1,062 份 UAPI 头文件。请在复现本版时使用。发现额外文件、符号链接或摘要不符会停止，不会删除本地改动。自行重建内核、桌面或离线镜像时，在验证基线后替换对应输入，见[子系统构建](workstation.md)。

如需同时比对所有上游文件，运行[全量检查](testing.md#full-checkout)中的 `--full` 命令。该步骤只读，耗时取决于本地存储。

[构建脚本](../tools/build-android)使用 `lineage_mojito`、`cp2a`、`userdebug` 和 `OUT_DIR=out/community`，产出 `target-files-package` 与 `otatools`。这里固定构建编号方便对照。不同环境与签名可能产生不同字节。开发下一版应使用递增的新构建编号，例如开始一次新构建时记录 `date +%s` 并在重试时沿用。出现失败应先找日志中首个 `FAILED:`，内存不足时降低 `JOBS`。保留现有输出可增量构建。内存紧张时请依次编译内核、Darling 和 Android。Android 构建后期多个 Java 任务和链接任务可能同时占用数 GiB，WSL2 用户还需核对虚拟机内的可用内存和交换空间。

若看到 D8/R8 给出 API 37 支持警告，请保留构建输出。上面的[字节码检查](../tools/check-dex.py)使用锁定版本的 ART 主机工具，对 APK 和 JAR 的每个标准 `classes*.dex` 分别执行结构与校验和检查，也展开 APEX、压缩 APEX 和 gzip 封装的 APK。纯资源包单独计数。默认检查未签名的本机构建，维护者也可指定 `--target-files /path/to/signed-local.zip` 复查自己生成的签名归档。只对受信任的本机构建执行。该检查不能证明调用的系统接口可用。

## 修改和签名

在 Android 工作树内修改对应的模块，重跑构建脚本。若要提交改动，请把源文件或相对原锁定版本的补丁同步回社区仓库，更新对应清单并检查差异。未经审核的构建主机及其 `otatools` 能读取签名时提供的密钥，请在受控的环境内执行。

```bash
cd "$code"
./mojito sign-build --checkout "$android" --factory "$base/factory" \
    --identity my-build --create --out "$base/build-1"
./mojito verify-build --checkout "$android" --factory "$base/factory" \
    --identity my-build --out "$base/build-1"
```

首次建钥才用 `--create`。后续使用同一身份并把 `--previous` 指向已核验的上一版 `receipt.json`。签名工具按本设备的文件映射、组件角色和分区布局进行检查。增加预装模块、改私有文件结构或变更签名角色前，应同步维护映射与测试。请勿用宽泛放行规则绕过失败。

本地 `target_files`、工作树里的 `proprietary/`、已组装的镜像和签名中间文件含本地输入，不应直接作为 Release 附件。另见[维护者的分发步骤](sources.md#publishing)和[升级限制](device.md)。
