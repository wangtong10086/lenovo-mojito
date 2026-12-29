# Mojito · 联想拯救者 Y900 13

[English](README.en.md) · [下载预览版](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1) · [分卷直链与校验](docs/downloads.md) · [电脑端组装](docs/assembly.md) · [源码构建](docs/build.md) · [验证记录](docs/testing.md)

面向国行 **TB522FU** 的非官方 Android 17 / LineageOS 24.0 移植。系统集成 Debian 13 KDE 桌面，并通过 Darling 提供 macOS 应用兼容环境。代号 `mojito`，平台 SM8750P。

> [!IMPORTANT]
> **v0.1.0-preview.1 是电脑端组装预览版。** 公开签名版本尚未完成平板刷入、启动与回退验证。下载和组装均不操作设备。请勿将任何 Release 附件当作卡刷包或 OTA 使用。

## 下载前先确认

| 你需要准备 | 要求 |
| --- | --- |
| 设备 | TB522FU 国行。其他型号及 ROW 固件不适用 |
| 原厂输入 | 自行合法取得的 `TB522_ZUXOS_2.5.10.076_Tool.7z` 原包和解压口令。[检查版本与哈希](docs/assembly.md#factory) |
| 电脑 | x86-64 Ubuntu 24.04，或 Windows 上的 Ubuntu 24.04 WSL2。工作目录放在 Linux 文件系统 |
| 签名 | 初次使用可选项目签名。希望修改镜像并长期自行维护时，从第一版就使用[自签名](docs/signing.md) |

GitHub Releases 提供已经编译好的 Android 开放组件、内核、Linux 桌面、Darling 和主机工具。组装程序只从你的原包中读取指定文件，在电脑上生成 14 个分区镜像。**无需编译 Android，无需插入平板。** 原厂闭源文件、Google 移动服务、商业 macOS 应用和私钥均不随下载提供。没有上述原厂包时，可阅读源码和运行离线测试。

## 快速开始

默认下载约 **2.59 GiB**，共 15 个文件，含签名与校验清单。命令会自动选取对应分卷并支持断点续传。完整源码等其他附件按需获取。

没有匹配的原厂包也能[单独验证 Linux 首装](docs/testing.md#linux-install)。这项检查在电脑临时目录中运行，结束后会清理展开的镜像。

在 Ubuntu 或 WSL2 内打开终端。需要 OpenJDK 21 和 Ubuntu 24.04 的 `patchelf` 0.18.0。[安装依赖](docs/assembly.md#host)后执行以下命令。

```bash
git clone --depth 1 --branch v0.1.0-preview.1 https://github.com/wangtong10086/lenovo-mojito.git
cd lenovo-mojito
./mojito doctor
./mojito download --list
./mojito download
```

将下方的 `stock` 改为原厂包位置。口令只在本机交互提示中输入。首次使用时，输出目录必须尚不存在。

```bash
stock="$HOME/Downloads/TB522_ZUXOS_2.5.10.076_Tool.7z"
base="$HOME/mojito-local"
./mojito extract --stock "$stock" --out "$base/factory"
./mojito assemble --factory "$base/factory" --out "$base/preview-1"
./mojito verify --factory "$base/factory" --out "$base/preview-1"
```

**Windows** 用户也可[下载对应版本的源码 ZIP](https://github.com/wangtong10086/lenovo-mojito/archive/refs/tags/v0.1.0-preview.1.zip)，解压后从 PowerShell 运行 `.\mojito.ps1 doctor`。见 [PowerShell 完整步骤](docs/assembly.md#windows)。组装后的文件包含从你的原厂包提取的内容，请保留在本地。使用前请阅读[设备限制、升级与恢复](docs/device.md)。

## 仓库导航

[系统结构和代码入口](docs/architecture.md)按功能列出了源码位置、调用关系和排查方法。

| 目录 | 内容 |
| --- | --- |
| [device](device/lenovo/mojito/) | 产品定义、触笔和键盘、面孔解锁、充电、灯效、显示与恢复环境 |
| [kernel](kernel/tools/) | Android 6.6 内核构建、命名空间、存储稳定性修复和视频忙碌统计模块 |
| [workstation](workstation/) | 首次点击 Linux 时离线安装、KWin、硬件图形、音频、输入、剪贴板、蓝牙及 Darling |
| [privacy](privacy/) | 应用隐私策略和网络控制 |
| [manifests](manifests/) · [patches](patches/) | 精确到提交的上游版本与补丁顺序 |
| [extract](extract/) · [tools](tools/) | 原厂文件提取规则、组装、签名、验证和发布工具 |

本版采用 `userdebug` 和独立签名，SELinux 保持强制执行。首次启动默认关闭 USB 与无线调试。手动启用开发者选项、开启相应调试开关并授权电脑后，可使用 `adb root`。项目不提供完整性认证绕过，不承诺商店认证、DRM 或任何单一应用兼容。

## 参与和许可

- [构建 Android](docs/build.md) · [重建桌面和 Darling](docs/workstation.md) · [对应源码、物料清单和上游许可](docs/sources.md)
- [贡献指南](CONTRIBUTING.md) · [安全问题](SECURITY.md) · [已知限制](docs/testing.md)
- 本项目新增的独立代码默认采用 [Apache-2.0](LICENSE)。上游文件及其修改遵循各自许可，详见 [NOTICE](NOTICE)。本项目由社区独立维护。
