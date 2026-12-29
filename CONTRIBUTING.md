# 参与开发

欢迎改进 Lenovo TB522FU 国行版的底层适配、桌面、兼容层、构建和验证工具。请把一个可独立审查的问题放在一个变更中。遇到涉及隐私或越权的问题，按[安全说明](SECURITY.md)私下报告。

## 无设备、无原厂文件的检查

在 Ubuntu 24.04 x86-64 上以普通用户运行，命令从仓库根目录开始。安装依赖后测试不需要网络、GitHub 令牌、签名身份、Android 源码树或实体设备。

```bash
sudo apt install build-essential git python3 openssl openjdk-21-jdk-headless \
    zstd e2fsprogs libssl-dev libzstd-dev util-linux junit4 libhamcrest-java
tools/ci
```

也可以使用[固定 Ubuntu 基础镜像](tools/ci.Dockerfile)。以下示例适用于 UID 1000 或允许容器用户访问项目目录的工作区。构建镜像时只把 Dockerfile 传给 Docker，测试时使用只读源码、临时工作目录和关闭网络的容器。

```bash
docker build -t mojito-community-ci:preview - < tools/ci.Dockerfile
docker run --rm --network none --cap-drop ALL --security-opt no-new-privileges \
    --read-only --tmpfs /tmp:rw,exec,nosuid,size=3g \
    -v "$PWD:/code:ro" mojito-community-ci:preview
```

只改动脚本时可以先运行更小的检查集。

```bash
python3 -IB tools/check-tree.py
python3 -IB -m unittest discover -v tests
workstation/tools/build-darling --verify-patches
```

`tools/ci` 还会构建并测试 Linux 首装程序、终端 PTY、输入法修饰键、隐私策略及网络规则。首装程序的存储检查会保留 2 GiB 余量。临时目录需要报告至少 3 GiB 可用空间，测试文件是 64 MiB 稀疏镜像。容器的 `size=3g` 是上限。完整的发布检查另需[构建环境](docs/build.md)和有权使用的[本地原厂输入](docs/assembly.md#factory)。普通贡献者无需上传或复刻发布机。

## 代码约定

- 保持 `mojito` 分支与上游固定提交的关系可追溯。以 `manifests/default.xml` 为基线，补丁在 `patches/series.json` 中登记对应仓库、提交和 SHA-256。新增第三方文件时保留作者、许可和来源。
- Android 的本地产品树与本仓库分开。请只提交可公开的源码、补丁、清单和文档。更新构建输入时同时提供生成步骤和必要的对应源码。避免导入整个上游树、构建缓存、机器路径、设备日志或已有仓库历史。
- 使用 UTF-8、LF，保留脚本执行位。工具需拒绝危险路径、缺失或错误的摘要、空白授权与未知机型。不在测试中使用真实密钥或默认连接设备。
- 优先修复通用层。新增某个应用的特判时请说明无法在上游接口解决的原因。性能对照应说明测量边界、基线、样本与功耗条件。兼容性应描述应用版本和具体操作。
- 任何会改变签名、分区、SELinux、权限或数据迁移的变更都要单列影响和回退安排。不要把已通过的主机检查当作真机通过。

## 提交前

1. 用干净的标签重现问题。记录组件、主机版本、实际与预期行为，删去个人信息。
2. 给出最小修改、相关测试及测试范围。先运行最有可能失败的用例，再运行 `tools/ci`。
3. 检查 `git diff --stat` 和 `git diff --cached`。不要提交原包、提取结果、密钥、工作站、用户应用或未脱敏材料。
4. 向 `mojito` 分支提交 Pull Request。说明改动动机、依赖、验证结果、未测项，以及对现有安装的影响。涉及第三方代码时请说明对应许可。

## English

Target the `mojito` branch. Run `tools/ci` from a clean Linux checkout. Submit source changes with tests, upstream revisions, licensing information and clear disclosure of untested paths. Keep local archives, credentials, system images and raw device data out of issues and commits.
