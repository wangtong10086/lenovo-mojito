# Debian 文档门户的挂载助手

桌面用 xdg-document-portal 导出单个文件，Debian 的 fusermount3 负责建立和解除 FUSE 挂载。运行目录保留 0700，空挂载点保留 0710 和组 2998。SELinux 继续限制目录访问。更新不授予 DAC 覆盖权限。

系统的 `/etc/mtab` 指向内核提供的挂载表。挂载成功后，助手无需再向这张表请求写权限。文档门户正常卸载后，等候退出的助手先确认原用户仍然拥有对应挂载，再用该用户的文件系统身份查找目录。异常退出仍需通过原有挂载类型、断开状态和属主检查，实际卸载仍保留 NOFOLLOW 和锁内复查。补丁只编译进助手。其余文件来自原版 Debian arm64 包，包维护脚本和本地配置处理沿用 Debian 的做法。

## 在构建机复现

输入来自 Debian trixie 13.8 的 2026 年 11 月 21 日签名索引。主机对 InRelease 验签后，通过 Sources 与 amd64、arm64 的 Packages 索引核对了文件名和 SHA-256。使用 [Debian 源包目录](https://deb.debian.org/debian/pool/main/f/fuse3/) 内的完整源包和 Debian 补丁集。其他输入在 pool/main 下的 g/gcc-14、g/glibc、l/linux、m/meson 和 n/ninja-build 中，确切文件名和摘要见 [SHA256SUMS](SHA256SUMS)。

从 Android 源码根目录运行，`inputs` 指向只读缓存，输出目录应为新的 ext4 路径。

```sh
tools=vendor/mojito/workstation/tools/fuse3
"$tools/build" "$inputs" out/fuse3-rebuild
cmp out/fuse3-rebuild/fuse3_3.17.2-3+mojito1_arm64.deb vendor/mojito/workstation/prebuilt/mojito-fuse3.deb
python3 -IB vendor/mojito/workstation/tools/test_fuse3_update.py
```

构建器先校验所有下载文件，在临时目录解出 sysroot、Meson 和 Ninja。交叉编译使用源码树中的 Clang。构建后再次核对 ARM64 程序与完整 deb 的 SHA-256。保留源包、补丁与构建脚本以供复核。

## 首次更新和回退

工作站挂载时仅匹配未修改的 Debian 13 arm64 版 fuse3 3.17.2-3。包被 hold、管理员设置了权限覆盖或文件转移、存在待处理的其他包、二进制或配置已修改时保留现状。管理员可提前建立 `/etc/mojito-fuse3.disabled` 跳过更新。只在桌面启动之前运行一次 dpkg，安装时不联网。首次安装离线镜像还会完成 GLU 留下的 ldconfig 触发器。

回退时先关闭使用文档门户的程序和图形桌面。在 Debian 中校验原包与清单一致，再用 dpkg 安装原包。检查 `dpkg --verify fuse3` 与 `dpkg --audit`，成功更新留下的 `/var/lib/mojito-fuse3-1.applied` 允许保留回退结果。若更新因管理员设置被跳过，先检查原因，保留已有设置。不要放宽目录权限或手工设置特权位。

验证时在真实桌面通过文档门户选择测试文件。除正常启动、退出和再次启动外，意外终止门户的测试只在一次性安装环境中执行。确认旧挂载已消失，第二次导出、读写中文和撤销均通过。
