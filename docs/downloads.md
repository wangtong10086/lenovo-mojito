# 下载与校验 · v0.1.0-preview.1

[中文首页](../README.md) · [组装](assembly.md) · [English](downloads.en.md) · [GitHub Release](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1)

**TB522FU 国行电脑端预览版。附件不能直接刷机。** 需自备符合[哈希要求](assembly.md#factory)的原厂包和口令。

推荐从本标签的源码目录运行下载器，它会自动选择分卷、续传和校验。以下命令只下载项目签名所需的附件。

```bash
bash ./mojito download --list
bash ./mojito download
bash ./mojito download --offline
```

| 选项 | 用途 | 文件数 | 下载量 |
| --- | --- | ---: | ---: |
| `--profile project` | 项目签名，默认 | 15 | 2.59 GiB |
| `--profile self` | 本机自签 | 15 | 2.58 GiB |
| `--profile build` | 源码编译所需的预编译输入 | 11 | 1.49 GiB |
| `--profile sources` | 对应源码、桌面基线、许可 | 28 | 6.03 GiB |
| `--profile all` | 全部附件，各取一次 | 40 | 9.17 GiB |

各组含三个校验文件，下载量不含原厂包和 Git 仓库。多个组合共用的附件只需下载一次。

## 浏览器手动下载

先下载下表中的三个校验文件，再下载所选组合标记的所有分卷。保持文件名，全部放在同一目录。不必手工拼接或解压。请勿把镜像或密钥放入下载目录。

| 校验文件 | SHA-256 |
| --- | --- |
| [manifest.json](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/manifest.json) | `be5644432ed570e97d019d8ca93e01eab105e9f521081346725f264ae9ad4a70` |
| [manifest.sig](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/manifest.sig) | `306e7603934bfcea621fe46c93c333b071e131813ac9b81662ca6c24ad45194e` |
| [SHA256SUMS](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/SHA256SUMS) | `cc5fe36e355c7573a7df3847e8934f2dfd245c7ee8ea34c8ba027239efcf2da6` |

| 组件 | project | self | build | sources | 附件 |
| --- | :---: | :---: | :---: | :---: | --- |
| `notices` | ✓ | ✓ | ✓ | ✓ | [notices.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/notices.tar.zst) |
| `provenance` | ✓ | ✓ | ✓ | ✓ | [provenance.json](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/provenance.json) |
| `sbom` | ✓ | ✓ | ✓ | ✓ | [mojito.spdx.json](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/mojito.spdx.json) |
| `guest` | ✓ | ✓ | ✓ |   | [root_part.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/root_part.zst.part001) · [root_part.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/root_part.zst.part002) · [root_part.zst.part003](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/root_part.zst.part003) · [root_part.zst.part004](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/root_part.zst.part004) |
| `common` | ✓ | ✓ |   |   | [common.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/common.tar.zst.part001) · [common.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/common.tar.zst.part002) |
| `host` | ✓ | ✓ |   |   | [host.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/host.tar.zst) |
| `android-sources` |   |   |   | ✓ | [android-sources.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/android-sources.tar.zst) |
| `avf-kdump` |   |   |   | ✓ | [avf-kdump.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/avf-kdump.tar.zst) |
| `avf-kernel` |   |   |   | ✓ | [avf-kernel.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/avf-kernel.tar.zst) |
| `avf-uboot` |   |   |   | ✓ | [avf-uboot.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/avf-uboot.tar.zst) |
| `build-inputs` |   |   | ✓ |   | [build-inputs.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/build-inputs.tar.zst) |
| `darling-runtime` |   |   |   | ✓ | [darling-runtime.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/darling-runtime.tar.zst.part001) · [darling-runtime.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/darling-runtime.tar.zst.part002) |
| `debian-base` |   |   |   | ✓ | [debian-base.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-base.tar.zst.part001) · [debian-base.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-base.tar.zst.part002) · [debian-base.tar.zst.part003](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-base.tar.zst.part003) |
| `debian-sources` |   |   |   | ✓ | [debian-sources.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part001) · [debian-sources.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part002) · [debian-sources.tar.zst.part003](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part003) · [debian-sources.tar.zst.part004](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part004) · [debian-sources.tar.zst.part005](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part005) · [debian-sources.tar.zst.part006](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part006) · [debian-sources.tar.zst.part007](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part007) · [debian-sources.tar.zst.part008](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part008) · [debian-sources.tar.zst.part009](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part009) · [debian-sources.tar.zst.part010](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/debian-sources.tar.zst.part010) |
| `desktop-sources` |   |   |   | ✓ | [desktop-sources.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/desktop-sources.tar.zst) |
| `gcc-runtime-sources` |   |   |   | ✓ | [gcc-16.2.0.tar.xz](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/gcc-16.2.0.tar.xz) |
| `kernel` |   |   |   | ✓ | [kernel.tar.zst](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/kernel.tar.zst) |
| `project` | ✓ |   |   |   | [project.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/project.tar.zst.part001) · [project.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/project.tar.zst.part002) |
| `self` |   | ✓ |   |   | [self.tar.zst.part001](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/self.tar.zst.part001) · [self.tar.zst.part002](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/self.tar.zst.part002) |

手动下载后，把下例的目录和组合名替换成实际值。后续组装与校验也要指定相同的 `--cache`。

```bash
cache="$HOME/Downloads/mojito"
bash ./mojito download --offline --profile project --cache "$cache"
```

## 项目签名标识

首次信任前，请通过其他可信渠道确认[清单公钥](../trust/release-v1.pub)的 SHA-256。下表用于区分项目签名和自签名，自签名的 Android 密钥应由你自己生成。

| 对象 | SHA-256 |
| --- | --- |
| Ed25519 `release-v1.pub` (PEM) | `f2c89a8d5d3d41501985f44ea849aeae9cca30035adf4ceadc53b3699daf75b7` |
| AVB `boot` (PEM) | `e87ee0499c8d77eca8685ac069ed124bea1c17f35a02b92ab0be18ddfa47a55f` |
| Android `platform` (DER) | `df7934eed3f56c5947e8f76aef311e5a453f19a51fff3438141e880e4faa46bd` |
| AVB `recovery` (PEM) | `2224051f89ab6f2ca89d58abfe5932adf0477afb46469b543b85608959ac9581` |
| Android `releasekey` (DER) | `5227dab858fd2e9294651b63f73df1559aeae469d80b29d34ad873dd4b0786ab` |
| AVB `vbmeta` (PEM) | `470fdce74bbe4bec523ffdc3714a63f0d8dc9228ad155f7849114a69d6d80a56` |
| AVB `vbmeta_system` (PEM) | `d86413a2691b7f4d31a4615f50098deb1d53732029e726ba9d09fee29f9ffe39` |
