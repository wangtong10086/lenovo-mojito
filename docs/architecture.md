# 系统结构和代码入口

[首页](../README.md) · [从源码编译](build.md) · [离线组装](assembly.md) · [验证范围](testing.md)

## 一份代码，三条路径

如果只想在电脑上生成镜像，可以从中间的“签名清单和预编译组件”开始。要改某一层的代码，沿左边的构建路径重新编译，并使用自己的签名身份。图中的虚线表示只留在本机的输入。

```mermaid
flowchart TD
    source["上游固定提交和本仓库的补丁"] --> build["Android、内核、KDE 和 Darling 构建"]
    stock["用户自备的国行原厂包"] -.-> local["核对版本并在本机提取"]
    local -.-> build
    build --> review["分类审查与本地签名验证"]
    review --> release["GitHub Releases<br/>签名清单和预编译组件"]
    release --> tools["电脑端校验与组装"]
    local -.-> tools
    tools --> project["精确复现项目签名版本"]
    tools --> self["使用自己的密钥签名"]
    build --> self
    project --> output["本机 14 个镜像与验证记录"]
    self --> output
```

**发布范围**由[输入清单](../extract/inputs.json)和[打包规则](../tools/rom/producer.py)共同决定。发布程序按文件内容、安装路径与 Soong 模块来源分类。原厂文件在配方中仅记录本机来源和摘要。可公开的相同内容按 SHA-256 合并，避免两种签名模式重复下载。对应源码和许可证也随版本提供，见[来源说明](sources.md)。

**签名边界**由[身份管理](../tools/rom/identity.py)、[签名记录](../tools/rom/signatures.py)和[验证器](../tools/rom/verify.py)实现。Ed25519 公钥用于验证下载清单。Android 软件包证书和 AVB 公钥用于验证系统。项目签名只能复现对应版本的固定内容，修改后应走[自签流程](signing.md)。带有本机提取文件的结果请保留在本机。主机组装到这里结束，工具没有连接设备或写分区的步骤。

## Android 与工作站

系统设计面向国行 TB522FU。下表描述代码路径，实机验收状态请看[测试记录](testing.md)。

| 要解决的问题 | 从哪里开始 | 先检查什么 |
| --- | --- | --- |
| 产品配置或分区尺寸 | [产品继承](../device/lenovo/mojito/device.mk) · [BoardConfig](../device/lenovo/mojito/BoardConfig.mk) | 目标机型、原厂基线和动态分区空间 |
| 恢复环境或显示初始化 | [恢复环境](../device/lenovo/mojito/recovery/root/init.recovery.qcom.rc) · [镜像检查](../tools/rom/verify.py) | 内核与 ramdisk 分工、背光设备就绪顺序 |
| 键盘、笔、灯效和电源 | [设备设置](../device/lenovo/mojito/parts/) · [键盘服务](../device/lenovo/mojito/folio-daemon/) | 设备节点、输入事件、对应服务和 SELinux 拒绝记录 |
| 应用隐私和网络规则 | [策略核心](../privacy/core/) · [系统服务](../privacy/service/) · [接口](../privacy/aidl/) | 身份归属、规则优先级、缓存失效和失败处理 |
| 首次点击 Linux | [终端应用补丁](../patches/packages--modules--Virtualization.patch) · [服务入口](../workstation/init/init.mojito.workstation.rc) | 请求合并、可用空间、镜像状态和上次退出结果 |
| Linux 镜像、挂载和桌面恢复 | [首装程序](../device/lenovo/mojito/installer/) · [环境准备](../workstation/scripts/mojito-linux-setup) · [桌面生命周期](../workstation/scripts/start-mojito-gui.sh) | 区分首装、加载现有工作站和恢复桌面会话 |
| 帧提交、窗口、输入和剪贴板 | [KWin 后端](../workstation/chroot_src/kwin_hwc/) · [输入汇集](../workstation/chroot_src/input_mux/) · [显示策略](../workstation/display_hint/) | 分别核对输入时间、应用提交与实际呈现，保留空闲降频 |
| Linux 音频、电量和蓝牙 | [PipeWire 与 AAudio](../workstation/chroot_src/pipewire_aaudio/) · [D-Bus 桥接](../workstation/chroot_src/dbus_bridges/) | Android 端设备状态、总线事件与桌面端状态是否一致 |
| macOS 应用兼容性 | [Darling 构建](../workstation/tools/build-darling) · [运行时补丁](../workstation/tools/darling-patches/) | 先用最小 Mach-O 命令检查启动，再用多个真实应用验证交互 |
| 内核、SD 卡和视频忙碌统计 | [内核工具](../kernel/tools/) · [模块源码](../kernel/tools/video-busy/) | 内核接口、原厂模块匹配和虚拟设备故障测试 |

Debian 13 arm64 以 chroot 方式共享设备内核。Darling 在这个 Linux 环境中提供 macOS 兼容运行时。Android 负责系统服务、权限和设备生命周期。KWin、输入和音频桥连接桌面与 Android。这里的 chroot 不能提供独立虚拟机那样的安全隔离。仅运行你信任的软件。

## 首装和已有数据

- Android 的准备服务可以加载已有工作站。首次离线展开通过单独的 `--provision` 路径触发。仅安装 Android 时不会直接展开 24 GiB 文件系统。
- [安装器](../device/lenovo/mojito/installer/install_linux.cpp)取得目录锁，核对压缩文件摘要，使用稀疏写入并保留空间余量，在同步后提交。工作站已经存在时保留原文件。升级离线载荷不会重新安装现有工作站。
- [首装回归](../device/lenovo/mojito/installer/test.sh)用临时目录模拟截断、空间不足、配额、写入和同步错误。想验证真正的桌面运行时，参见[内核和客机验证](workstation.md)。
