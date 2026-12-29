# 安全说明与私下报告

本项目目前只有社区预览版。请先阅读[支持范围](docs/device.md)和[已知限制](docs/testing.md)。预览版还不能承担依赖硬件认证、机密数据隔离或随时可恢复的生产用途。

## 报告问题

涉及签名、越权、隔离、数据泄露或任意代码执行时，请使用仓库 **Security → Report a vulnerability** 私下联系维护者，参阅 [GitHub 私密报告指南](https://docs.github.com/en/code-security/how-tos/report-and-fix-vulnerabilities/report-privately)。如该入口不可用，只在公开 Issue 中请求开通私密报告渠道，请勿披露技术细节。

首条报告可提供受影响的版本标签、组件、主机系统、触发条件、实际影响和删去隐私信息的最小复现。请使用虚构样本，避免涉及他人的设备或数据。无需提交完整构建目录或系统转储。

**不要上传或粘贴**原包口令、个人 PIN、锁屏数据、签名材料、解锁文件、序列号、网络地址、ADB 授权文件、厂商分区、工作站镜像、个人文件或原始日志。若发生凭据泄露，请立即停用相关凭据，并单独评估签名身份变化对升级和用户数据的影响。

## 使用与维护

- 只在核对过的标签中使用工具，核实[签名清单及公钥指纹](docs/assembly.md#host)。发生异常时停止使用对应附件，保留不含隐私的文件名、大小与 SHA-256，切勿关闭校验。
- 建议普通用户在隔离的 Linux 环境中操作。组装不需要管理员权限、USB 授权、root 调试或连接平板。运行不熟悉的改版前先审查代码。运行编译器和 Docker 的工作站也必须可信。
- 自签密钥未经额外口令加密，使用文件系统权限和加密存储保护。保存独立加密备份，定期测试可恢复性。仓库代码、发行清单签名密钥、Android 身份与用户数据分开保管。
- 切勿将用户的 Linux 工作站打包用于分发。Linux 与 Android 共用内核，不可信程序可影响当前账户及已授权资源。Darling 兼容层不能作为隔离恶意代码的安全边界。
- 不对其他主机开放调试接口，不在 ROM 内预置信任电脑。只在需要时使用开发者选项及经过授权的 root 调试。不要在没有经过验证的回退路径时做设备实验。

## Reporting in English

Use the repository's private security reporting option for sensitive issues. If unavailable, open a public request for a private channel without details. Share the affected tag and a minimal sanitized reproducer. Never send credentials, keys, factory files, raw logs, device identifiers or user images.
