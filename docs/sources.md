# 源码、许可与发布复核

[首页](../README.md) · [NOTICE](../NOTICE) · [许可原文](../LICENSES/) · [从源码构建](build.md) · [维护者步骤](#publishing)

## 获取同一版本的源文件

源代码入口包括本仓库的版本标签、对应 [Release](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1) 的源码附件和上游固定版本。无需原厂包或设备即可取得这些资料。GitHub 自动产生的源码 ZIP 只包含本仓库。

```bash
./mojito download --profile sources --list
./mojito download --profile sources
./mojito sources --out "$HOME/mojito-local/sources"
```

`sources` 将分卷校验后恢复为下表中的独立文件。必须使用新的输出目录。若额外需要 Linux 安装载荷，先运行 `./mojito download --profile build`，再给 `sources` 增加 `--with-guest`。下载器会按档案选择内容，无需手工拼接。

| 文件 | 包含的材料 | 与标签内文件的关系 |
| --- | --- | --- |
| `android-sources.tar.zst` | Android 及主机工具的上游源码补充 | [项目列表](../manifests/corresponding.txt)、[完整提交清单](../manifests/default.xml)与[本版差异](../patches/series.json) |
| `kernel.tar.zst` | Android Common Kernel 6.6 对应提交的源码 | [内核补丁、配置生成、模块与检查脚本](../kernel/tools/) |
| `avf-kernel.tar.zst`、`avf-kdump.tar.zst`、`avf-uboot.tar.zst` | Android 虚拟机的两个客户机内核和 U-Boot | [二进制输入与源码对应关系](../manifests/avf-sources.json)及[客户机构建目标](#avf) |
| `debian-sources.tar.zst` | Debian 源码包、dsc、上游原包和发行版修改 | [软件包锁](../workstation/locks/debian-packages.json)与[对应源码锁](../workstation/locks/debian-sources.json) |
| `debian-base.tar.zst` | 经清理的 Debian arm64 基础文件系统，供本地重建桌面使用 | 包含二进制文件。与源码包分开存放，含各包版权文本 |
| `darling-runtime.tar.zst` | Darling 运行时、子项目、FEX 与 Tcl 的上游源码补充 | [提交锁](../workstation/locks/runtime-repos.json)、[补丁及顺序](../workstation/tools/darling-patches/SERIES) |
| `desktop-sources.tar.zst` | Mesa、libva、btop、Swift 解符号部分、Python 等源文件 | [上游版本](../tools/rom/disclosures.py)和[构建工具](../workstation/tools/) |
| `gcc-16.2.0.tar.xz` | GCC 上游源码，涵盖兼容环境所用的 GCC 运行库 | [GNU GCC 发行目录](https://ftp.gnu.org/gnu/gcc/gcc-16.2.0/)与[运行库例外](https://www.gnu.org/licenses/gcc-exception-3.1.html) |
| `mojito.spdx.json` | SPDX 2.3 组件清单、上游位置和版本关系 | `NOASSERTION` 表示未作统一判断，请查具体许可 |
| `provenance.json` | 主机工具、组件来源、组装方法与分区摘要 | 只使用逻辑路径、哈希与公开元数据 |
| `notices.tar.zst` | Android 构建元数据、版权与第三方许可文本 | 同时保留分区内的声明及 Debian 的 `/usr/share/doc/*/copyright` |

源码补充包为便于审核提供。完整开发时应使用锁定的上游 Git 树并依序应用社区修改。打包工具将不参与构建的测试材料、示例媒体、私钥夹具、部分预编译文件及符号链接与常规源文件分开处理。Android、桌面和 Darling 补充包记录 `links.json`、`omissions.json` 与上游版本。内核归档排除了 x86 SGX 自测密钥，arm64 内核构建不依赖该文件。Debian 源包按原始摘要逐一保留。

### 查找 Android 组件的源代码

从 `notices.tar.zst` 读取 `index.json` 可按项目名定位 Soong 许可记录。在同一归档的 `android-source-links.json` 里查同名项目。`url` 指向上游指定提交，`in_source_supplement` 表示该项目是否另有源码补充。出现 `patch` 时请同时取本仓库对应版本的补丁并核对 `patch_sha256`。例如查看 Eigen 和框架改动的来源，可在已还原的源码附件目录运行以下命令。

```bash
tar --zstd -xOf notices.tar.zst android-source-links.json | python3 -c '
import json, sys
links = json.load(sys.stdin)
for path in ("external/eigen", "frameworks/base"):
    row = links[path]
    print(path, row["url"], row.get("patch", ""))
'
```

上游仓库有时是工具链或预编译输入。请配合相应项目中的源码说明和组件自带的许可记录阅读。受 [MPL](https://www.mozilla.org/en-US/MPL/2.0/FAQ/) 约束的文件仍按其原许可提供。FDK AAC 对应的 `external/aac` 源码及许可文本随 Android 源码补充包提供。

<a id="avf"></a>
### Android 虚拟机组件

Android 虚拟化框架包含独立的客户机组件。它们仅在虚拟机内部使用。下表中的 U-Boot 不能写入平板引导分区。原生 Debian 桌面直接使用平板内核。

| 源码附件 | 构建号 | 上游规则与目标 |
| --- | --- | --- |
| `avf-kernel` | 14720466 | [Microdroid 6.6](https://android.googlesource.com/kernel/common/+/de6599b4455987adbc19e4d5a7269aaf015a4d6b/BUILD.bazel) · `//common:kernel_aarch64_microdroid_dist` |
| `avf-kdump` | 14882719 | [崩溃转储 6.12](https://android.googlesource.com/kernel/common/+/9d9c7472ef9e4400d2d360e19df0fade98591607/BUILD.bazel) · `//common:kernel_aarch64_crashdump_dist` |
| `avf-uboot` | 15108624 | [crosvm U-Boot](https://android.googlesource.com/platform/external/u-boot/+/3fe9647575890b846172e546201eff7614c8cb59/BUILD.bazel) · `//u-boot:crosvm_aarch64_dist` |

检查器比对三个预编译输入的 SHA-256、内嵌提交前缀和构建号。发布前分别从 Android 构建服务取回了 [Microdroid 内核](https://ci.android.com/builds/submitted/14720466/kernel_microdroid_aarch64/latest/raw/Image)、[崩溃转储内核](https://ci.android.com/builds/submitted/14882719/kernel_crashdump_aarch64/latest/raw/Image)与 [U-Boot](https://ci.android.com/builds/submitted/15108624/u-boot_crosvm_aarch64/latest/raw/u-boot.bin)，逐字节比对三项输入。未独立重编这三个客户机二进制。

每份附件各有独立目录，含对应的 `build/kernel` 规则和客户机源码。U-Boot 附件还包含同次构建的 `libxbc` 和 `external/dtc`，以保留上游相对链接。附件排除了其他开发板或自测环境中的密钥样本和需要独立工具链的外部链接。如需完整工具链清单，请取对应构建的 [14720466](https://ci.android.com/builds/submitted/14720466/kernel_microdroid_aarch64/latest/raw/manifest_14720466.xml)、[14882719](https://ci.android.com/builds/submitted/14882719/kernel_crashdump_aarch64/latest/raw/manifest_14882719.xml) 或 [15108624](https://ci.android.com/builds/submitted/15108624/u-boot_crosvm_aarch64/latest/raw/manifest_15108624.xml) 清单，与 `manifest_sha256` 比对。

### 许可和本地输入

- 本仓库贡献者有权授权的新增独立代码采用 [Apache License 2.0](../LICENSE)。已有文件、上游修改与第三方组件分别遵循原始许可。详见 [NOTICE](../NOTICE) 和 [Android 上游许可说明](https://source.android.com/docs/setup/about/licenses)。
- [Linux 内核](https://spdx.org/licenses/GPL-2.0-only.html)、[Darling](https://github.com/darlinghq/darling)、[Debian 软件包](https://www.debian.org/social_contract) 等包含不同许可。维护派生版本时保留原始声明，提供对应源码、更改、构建与替换步骤。动态库和本地组件可以在源码构建中修改并自行签名。
- 本版不提供 [Google 移动服务](https://www.android.com/gms/)。厂商硬件文件由使用者在自己的电脑从有权使用的原厂输入提取。提取清单、路径、长度、转换方式和摘要均可审查。没有获得相关权利时，不得将原厂归档、提取目录、组装输出或本地签名的完整镜像当作开源附件上传。
- `manifest.sig` 用于认证发行清单。组件哈希和清单签名不证明所有软件均可任意转授权，也不等同于硬件厂商认证。发现来源、署名或许可文件有误，可按[贡献指南](../CONTRIBUTING.md)反馈组件名和版本。

<a id="publishing"></a>
## 维护者怎样构建可分发目录

以下为复核当前标签和维护派生版本的流程。工具只在本地生成文件。请先进行代码评审，检查所有新增依赖的许可和对应源码，使用自己控制的签名机。**公开流程不需要原作者或使用者提供任何私钥。**

### 1. 版本及输入

依照[构建说明](build.md)生成已审核的 Android 输出。复核 [原厂映射](../extract/inputs.json)、[可独立提供的构建输入](../manifests/build-inputs.json)、[主机工具清单](../tools/rom/hostkit.py)、[签名政策](../tools/rom/identity.py)与[载荷分类](../tools/rom/producer.py)。运行 `tools/ci`。确保没有开发电脑授权、厂商密钥、系统转储、真实用户目录和本地测试记录。

派生版请更换 `bundle.RELEASE`、`catalog.SLUG`、文档链接、各版本锁与 `trust/release-v1.pub`，生成独立的清单密钥并从可信渠道公开新公钥指纹。不要沿用他人的发布身份。构建和密钥目录必须位于源码之外。下面假设工作树根目录是 `$android`，原厂提取目录是 `$factory`，`$lab`、`$supp`、`$assets` 指向独立目录。`$manifest_key` 为受权限保护的 Ed25519 私钥文件路径。

### 2. 生成与复验两套组装输入

```bash
umask 077
publisher=(python3 -IB tools/rom/author.py --checkout "$android" \
    --factory "$factory" --work "$lab" --identity maintainer-v1)
"${publisher[@]}" prepare
"${publisher[@]}" --create sign verify record replay
```

首次生成身份时才使用 `--create`。签名后验证 APK、APEX、fs-verity、VINTF 和 AVB，提取本版用到的公开证书、内容摘要及签名响应，再从分发对象和本地原厂文件独立还原。还原的 14 个镜像必须逐字节匹配。`$lab` 中仍有私有输入、完整镜像和内部日志，不得直接分发。

### 3. 准备对应源码与物料清单

```bash
mkdir "$supp"
epoch=1798520179
python3 -IB tools/rom/source_inputs.py --checkout "$android" \
    --pack "$supp/build-inputs.tar.zst" --epoch "$epoch"
python3 -IB tools/rom/corresponding.py --out "$supp/android-sources.tar.zst" \
    android --checkout "$android"
python3 -IB tools/rom/source_archives.py kernel --from "$GKI_WORK/common" \
    --out "$supp/kernel.tar.zst"
avf="$lab/guest-sources"
mkdir "$avf"
python3 -IB -c '
import json
for name, row in json.load(open("manifests/avf-sources.json")).items():
    print(name, row["project"], row["revision"])
    for directory, dep in row["dependencies"].items():
        print(directory, dep["project"], dep["revision"])
' > "$avf/revisions"
while read -r name project rev; do
    git init --bare "$avf/$name"
    git -C "$avf/$name" fetch --no-tags --depth=1 \
        "https://android.googlesource.com/$project" "$rev"
done < "$avf/revisions"
for name in avf-kernel avf-kdump avf-uboot; do
    python3 -IB tools/rom/source_archives.py "$name" --from "$avf/$name" \
        --out "$supp/$name.tar.zst"
done
workstation/tools/debian-inputs sources "$deb_src"
python3 -IB tools/rom/source_archives.py debian --from "$deb_src" \
    --epoch "$epoch" --out "$supp/debian-sources.tar.zst"
workstation/tools/runtime-sources --work "$MOJITO_DARLING_WORK" \
    --pack "$supp/darling-runtime.tar.zst"
python3 -IB tools/rom/corresponding.py --out "$supp/desktop-sources.tar.zst" \
    desktop --mesa "$android/external/mesa3d" --libva "$libva" \
    --swift "$swift_src" --python "$python_src" --btop "$btop_src"
```

`$deb_src` 是 Debian 源码缓存，`$libva` 是 Git 工作树，后三个源码包的摘要见 [corresponding.py](../tools/rom/corresponding.py)，[disclosures.py](../tools/rom/disclosures.py) 记录位置。`$GKI_WORK` 和 `$MOJITO_DARLING_WORK` 的准备步骤见[子系统构建](workstation.md)。放入经过审核的 `debian-base.tar.zst` 和 `gcc-16.2.0.tar.xz`，核对[桌面基线摘要](../workstation/locks/debian-base.sha256)与上游校验记录。更新基础系统时，应从干净包集合重新准备并复查用户目录、账户、生成文件与软件包差异，禁止用已经使用的工作站代替。

### 4. 签署分卷目录

```bash
python3 -IB tools/rom/disclosures.py --source "$supp" --lab "$lab" --checkout "$android"
python3 -IB tools/rom/delivery.py --lab "$lab" --output "$assets" \
    --key "$manifest_key" --supplements "$supp/supplements.json" --part-mib 384
./mojito download --profile all --offline --cache "$assets"
```

逐项复查 `provenance.json`、SPDX 文档、许可文本、组件和最终分卷。仅将 `$assets` 里的签名清单、签名、`SHA256SUMS` 和签名清单列出的分卷作为同一 [GitHub 预发布版本](https://docs.github.com/en/repositories/releasing-projects-on-github/about-releases) 的候选附件。分卷上限 1,536 MiB，源码和二进制应同时可得。请在干净环境测试项目签名复装、自签名、损坏与错误身份拒绝，并将**主机结果**和**真机结果**分开记录。镜像组装成功不代表允许直接安装。
