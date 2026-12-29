# 签名、校验与长期维护

[组装步骤](assembly.md) · [本地源码构建](build.md) · [设备兼容性](device.md)

## 第一次使用就选好签名身份

| 比较项 | `project` 项目签名 | `self` 本机签名 |
| --- | --- | --- |
| 适用情形 | 生成发布者验证过的固定内容 | 维护自己的版本、修改并签名 |
| 下载配置 | `./mojito download` | `./mojito download --profile self` |
| 本机要保存的密钥 | 无 | 一整套本地生成的长期密钥 |
| 结果校验 | 与发布清单逐分区核对，再验证 AVB | 使用本机密钥对应的公钥和本地凭据验证 |
| 后续版本 | 沿用项目签名 | 沿用自己的同一个身份 |

两个模式各自形成独立升级历史。切换模式、遗失密钥、换同名密钥都会影响系统和应用数据兼容性。仅凭引导加载器已解锁或镜像可以写入，无法确认旧数据可以安全迁移。

## 三层检查

1. **发行归档**。下载器用随标签提供的 [Ed25519 公钥](../trust/release-v1.pub) 检查 `manifest.sig`。验签通过才采用 `manifest.json` 中的组件、长度、分片、SHA-256 和项目镜像摘要。控制文件可以单独核对。

   ```bash
   cache="$HOME/.cache/mojito-community/v0.1.0-preview.1/downloads"
   openssl pkeyutl -verify -pubin -inkey trust/release-v1.pub -rawin \
     -in "$cache/manifest.json" -sigfile "$cache/manifest.sig"
   ./mojito download --offline
   ```

2. **Android 组件**。构建流程从实际安装的 APK、APEX 及内嵌包生成签名计划，区分 APK、APEX 容器、APEX 载荷、OTA 和 AVB 角色。应保留的预签组件按原始摘要核对。项目模式用指定输入对应的公开签名数据在本机完成组装。签名响应只适用于匹配的内容。自签模式由本机使用 Android 发布工具完成签名。有关上游机制可参考 [AOSP 发布签名](https://source.android.com/docs/core/ota/sign_builds)。
3. **分区**。检查全部 14 个文件、AVB 描述符、链式公钥和回滚索引。额外核对原厂 `pvmfw` 的描述符，输出目录不包含该固件。项目模式还要求每个镜像和已签清单中的长度、SHA-256 完全一致。独立运行 `verify` 检查现有分区和本机凭据；签名构建阶段还检查组件签名、fs-verity 和 VINTF。

## 使用个人身份

完成[原包提取](assembly.md)后运行。名称使用小写字母开头，可包含小写字母、数字和短横线。不要在名称中使用姓名或序列号。

```bash
base="$HOME/mojito-local"
./mojito download --profile self
./mojito assemble --mode self --identity my-tablet --create \
  --factory "$base/factory" --out "$base/self-1"
./mojito verify --mode self --identity my-tablet \
  --factory "$base/factory" --out "$base/self-1"
```

- 首次创建使用 `--create`。工具拒绝覆盖现有身份。若签名中途失败，先检查目录和错误，保留已有文件。
- 身份目录为 `~/.local/share/mojito-community/identities/my-tablet/`。私钥文件使用本机文件权限保护，不带独立加密口令。请使用加密存储并将整个目录单独加密备份，在隔离环境验证恢复。对目录设为仅本人可访问，文件仅本人可读写，禁止链接或放进版本库。
- 后续沿用同一身份，省略 `--create`。保留每一版验证通过的 `receipt.json` 和本地镜像。更换电脑时，使用加密备份恢复完整目录并保留权限，切勿重新生成同名密钥。
- 项目清单的发布密钥独立于本机签名身份。下载者无需项目私钥，也无需将自签密钥交给他人。

## 比较两个已验证版本

下一版就绪后，在对应标签中使用原身份，给 `assemble` 或 `sign-build` 传入 `--previous "$base/self-1/receipt.json"`。也可对两份已核验的结果单独执行比较。

```bash
./mojito compare "$base/self-1/receipt.json" "$base/self-2/receipt.json"
```

`same-build` 表示构建标识与相关内容一致。`same-key-upgrade` 表示构建编号增加、原签名角色保持一致且回滚索引未降低。相同构建编号搭配不同镜像会触发拒绝。比较命令只读取文件，无法检测设备上的签名状态、加密数据或当前分区布局。本地 JSON 可以被编辑，必须先在可信环境执行 `verify`。任何比较结果都不能代替真机迁移演练。

## 维护者

签名计划和签名调用见 [identity.py](../tools/rom/identity.py) 与 [runtime.py](../tools/rom/runtime.py)，公开签名记录格式见 [signatures.py](../tools/rom/signatures.py)。重新发布时需要自己的发布密钥、公钥指纹、仓库地址、版本和新签名身份。遵循[发布步骤](sources.md#publishing)，只从空输出目录分发审核过的资产。
