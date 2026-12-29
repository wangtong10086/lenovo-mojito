# 从 Release 到本地分区镜像

[首页](../README.md) · [Windows](#windows) · [验证与排错](#verify) · [自行签名](signing.md)

整个过程在电脑上完成。下载和组装分开运行，原厂归档、口令与本地镜像均无需上传。工具不连接设备。

<a id="factory"></a>
## 1. 确认设备和原厂输入

本版仅支持 **Lenovo TB522FU 国行** 的下列完整线刷原包。请从[联想支持](https://support.lenovo.com.cn/)或你有权使用的设备服务渠道取得。能否获取该历史版本取决于渠道。仓库不提供口令、厂商包下载或解锁文件。

| 字段 | 要求 |
| --- | --- |
| 文件 | `TB522_ZUXOS_2.5.10.076_Tool.7z` |
| 版本 | `TB522FU_CN_OPEN_USER_Q32800.1_A17_ZUXOS_2.5.10.076_ST_261103` |
| 长度 | 13,654,993,187 字节 |
| SHA-256 | `0e7c1d17cbbeb2c1305ea2113d03fb2917cbcd9151a324d13d46ad8d32a2aa8b` |

保留 7z 原文件。重打包、改名后的其他版本、OTA、海外 ROW 包和分区备份均不能替代它。若没有匹配的输入，仍可下载源码和执行[离线检查](../CONTRIBUTING.md)。

<a id="host"></a>
## 2. 准备主机

推荐 x86-64 Ubuntu 24.04。在 Linux 文件系统上预留约 80 GiB 的工作空间，另留原包所需空间。这个数值给临时文件和签名流程留了余量。完整 Android 源码编译另见[构建说明](build.md)。

```bash
sudo apt update
sudo apt install ca-certificates git python3 openssl openjdk-21-jdk-headless 7zip \
  e2fsprogs lz4 patchelf zstd unzip zip file libstdc++6 zlib1g
git clone --depth 1 --branch v0.1.0-preview.1 https://github.com/wangtong10086/lenovo-mojito.git
cd lenovo-mojito
sha256sum trust/release-v1.pub
./mojito doctor
```

请以普通用户运行。Python 至少为 3.11，`javac` 选用 21，`patchelf` 必须与 Ubuntu 24.04 的 0.18.0 一致。不同的 ELF 工具可能产生功能相似但字节不同的文件，组装器会停止。

**信任起点**是你核对过的源码和随附的发布公钥。当前 `trust/release-v1.pub` 文件的 SHA-256 为 `f2c89a8d5d3d41501985f44ea849aeae9cca30035adf4ceadc53b3699daf75b7`。首次使用前建议经独立可信渠道比对指纹。来自同一镜像站的脚本和指纹无法互相证明来源。

## 3. 选择下载内容

[分卷下载表](downloads.md)列出了各种组合的精确文件数、下载量和每一卷的直链。第一次组装建议用默认组合。浏览器手动下载时，记得同时保存表格顶部的三个校验文件。

[GitHub Release](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1) 同时列出不同用途的组件。只下载需要的组合。下载器会先验证 Ed25519 签名，再根据清单下载分卷。首次下载需要 HTTPS 网络。

```bash
./mojito download --list
./mojito download
./mojito download --offline
```

| 参数 | 下载内容 |
| --- | --- |
| `--profile project`（默认） | 项目签名版本，含主机工具、共享对象、签名组件和 Linux |
| `--profile self` | 本机签名所用的主机工具、共享对象、签名前组件和 Linux |
| `--profile build` | 开放的内核和桌面预编译输入、Linux 离线安装包 |
| `--profile sources` | 对应源码补充包、Debian 基础文件系统、许可和物料清单 |
| `--profile all` | 上述全部内容，共享文件只取一次 |

`--list` 只取三份控制文件，并根据本地文件长度估算剩余下载量。重复同一下载命令可续传 `.partial`，已完成的分卷会重新校验。使用 `--offline` 可断网检查每个分卷和按顺序拼接的整体摘要，不额外写入拼接文件。默认目录为 `~/.cache/mojito-community/v0.1.0-preview.1/downloads/`。也可从 Release 手动下载列出的文件和 `manifest.json`、`manifest.sig`、`SHA256SUMS` 到同一个目录。使用自定义目录时，给后续涉及下载文件的每条命令都传入相同的 `--cache DIR`。保留原文件名，按分卷下载，不要自行解压。

<a id="offline"></a>
## 4. 断网组装

准备好归档与下载目录后即可断网。以下路径可自行修改，工作目录使用不含空格的 Linux 绝对路径。原包可位于其他磁盘。首次提取需在目标文件系统有至少 24 GiB 可用空间。

```bash
stock="$HOME/Downloads/TB522_ZUXOS_2.5.10.076_Tool.7z"
base="$HOME/mojito-local"
umask 077
./mojito extract --stock "$stock" --out "$base/factory"
./mojito assemble --factory "$base/factory" --out "$base/preview-1"
./mojito verify --factory "$base/factory" --out "$base/preview-1"
```

口令在归档哈希通过后由终端无回显读取。提取器只处理指定分区，通过 `debugfs` 读取文件，按 [inputs.json](../extract/inputs.json) 核对 2,983 个输入及处理后的哈希。成功后可复用 `factory`。若选用 `assemble --stock FILE` 临时提取，工作目录清理时会移除临时副本，单独运行 `verify` 仍需 `--factory`。

组装程序用已签名的原始数据和本机原厂输入重建文件系统。任何输入、签名或分区哈希不符都会停止。已有的输出目录不会被覆盖。想自行签名或改动代码，请从头按[自签名流程](signing.md)操作。

<a id="windows"></a>
## Windows PowerShell 与 WSL2

1. 准备 [WSL2 和 Ubuntu 24.04](https://learn.microsoft.com/windows/wsl/install)。先在 Ubuntu 中按第 2 步安装依赖。用 `wsl.exe --list --verbose` 查看实际发行版名称。
2. [下载同一标签的源码 ZIP](https://github.com/wangtong10086/lenovo-mojito/archive/refs/tags/v0.1.0-preview.1.zip)，解压后在包含 `mojito.ps1` 的目录打开 PowerShell。若系统策略限制执行下载的脚本，直接在 Ubuntu 内按上文操作即可。
3. 确认下面的发行版名称和原包路径与本机一致。输出、缓存和密钥应留在 WSL 的 Linux 文件系统里。保持在同一发行版和用户下运行后续命令。

```powershell
$env:MOJITO_WSL_DISTRO = 'Ubuntu'
$linuxHome = (wsl.exe -d $env:MOJITO_WSL_DISTRO --exec /usr/bin/printenv HOME).Trim()
$base = "$linuxHome/mojito-local"
$stock = 'D:\Downloads\TB522_ZUXOS_2.5.10.076_Tool.7z'
Get-FileHash -LiteralPath '.\trust\release-v1.pub' -Algorithm SHA256
.\mojito.ps1 doctor
.\mojito.ps1 download --list
.\mojito.ps1 download
.\mojito.ps1 extract --stock $stock --out "$base/factory"
.\mojito.ps1 assemble --factory "$base/factory" --out "$base/preview-1"
.\mojito.ps1 verify --factory "$base/factory" --out "$base/preview-1"
```

若实际发行版名为 `Ubuntu-24.04`，将第一行的值换成该名称。PowerShell 启动器只转换路径并转交给同一套 Linux 工具。请等待每一步结束再继续。可从 WSL 终端进入 `~/mojito-local/preview-1` 检查输出。

<a id="verify"></a>
## 5. 验证和排错

结果目录应包含 14 个 `.img`、`receipt.json`、`SHA256SUMS` 和 `LOCAL-ONLY.txt`。保留凭据文件供后续本地比对，切勿上传含原厂数据的镜像。可另行检查磁盘拷贝后的完整性。

```bash
(cd "$base/preview-1" && sha256sum -c SHA256SUMS)
```

| 现象 | 处理 |
| --- | --- |
| 归档校验失败 | 比对原包字节数、SHA-256 和区域，获取正确版本 |
| 接受口令后仍提取失败 | 确认是完整原包，使用交互终端和 Ubuntu 的 7-Zip |
| `patchelf` 输出不符 | 核实 `patchelf --version` 和 CPU 平台，换新目录提取 |
| 签名失败或文件校验失败 | 停止使用这份缓存。检查公钥和下载来源，用全新缓存重试 |
| 目录不安全、符号链接或路径错误 | 使用自己的普通账号和 Linux 本地目录，避免软链接与共享工作目录 |
| 输出已存在 | 选择新目录，保留上一份已验证的结果 |
| `checkvintf`、AVB 或镜像哈希失败 | 不要写入设备。记录版本和首条错误，按[安全指南](../SECURITY.md)脱敏 |

**到这里即完成本版的主机验收。** 请阅读[设备与恢复边界](device.md)。
