# Downloads and verification · v0.1.0-preview.1

[English guide](../README.en.md) · [中文](downloads.md) · [GitHub Release](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1)

**TB522FU CN offline assembly preview. Keep the release assets off the device.** You need your matching [original factory archive](../README.en.md) and password.

Run the downloader from this tag to select, resume and verify the files. These commands fetch the project-signed profile.

```bash
bash ./mojito download --list
bash ./mojito download
bash ./mojito download --offline
```

| Profile | Purpose | Files | Download |
| --- | --- | ---: | ---: |
| `--profile project` | Project signatures, default | 15 | 2.59 GiB |
| `--profile self` | Personal signing | 15 | 2.58 GiB |
| `--profile build` | Prebuilt inputs for source builds | 11 | 1.49 GiB |
| `--profile sources` | Corresponding source, desktop base, licenses | 28 | 6.03 GiB |
| `--profile all` | Every asset, without duplication | 40 | 9.17 GiB |

The counts include three verification files. Sizes exclude the factory archive and Git checkout. Profiles share files, so keep them in a single cache.

## Manual browser downloads

Download the three verification files and every part marked for your profile. Keep the original filenames in a single folder. The tool reassembles the files. Keep private keys and local images elsewhere.

| File | SHA-256 |
| --- | --- |
| [manifest.json](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/manifest.json) | `be5644432ed570e97d019d8ca93e01eab105e9f521081346725f264ae9ad4a70` |
| [manifest.sig](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/manifest.sig) | `306e7603934bfcea621fe46c93c333b071e131813ac9b81662ca6c24ad45194e` |
| [SHA256SUMS](https://github.com/wangtong10086/lenovo-mojito/releases/download/v0.1.0-preview.1/SHA256SUMS) | `cc5fe36e355c7573a7df3847e8934f2dfd245c7ee8ea34c8ba027239efcf2da6` |

| Component | project | self | build | sources | Assets |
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

Set the cache directory and profile to match your selection. Use the same `--cache` when assembling and verifying.

```bash
cache="$HOME/Downloads/mojito"
bash ./mojito download --offline --profile project --cache "$cache"
```

## Project identity

Confirm the SHA-256 of the [manifest public key](../trust/release-v1.pub) through another trusted channel. The Android fingerprints below identify this project build. Personal builds use your own keys.

| Object | SHA-256 |
| --- | --- |
| Ed25519 `release-v1.pub` (PEM) | `f2c89a8d5d3d41501985f44ea849aeae9cca30035adf4ceadc53b3699daf75b7` |
| AVB `boot` (PEM) | `e87ee0499c8d77eca8685ac069ed124bea1c17f35a02b92ab0be18ddfa47a55f` |
| Android `platform` (DER) | `df7934eed3f56c5947e8f76aef311e5a453f19a51fff3438141e880e4faa46bd` |
| AVB `recovery` (PEM) | `2224051f89ab6f2ca89d58abfe5932adf0477afb46469b543b85608959ac9581` |
| Android `releasekey` (DER) | `5227dab858fd2e9294651b63f73df1559aeae469d80b29d34ad873dd4b0786ab` |
| AVB `vbmeta` (PEM) | `470fdce74bbe4bec523ffdc3714a63f0d8dc9228ad155f7849114a69d6d80a56` |
| AVB `vbmeta_system` (PEM) | `d86413a2691b7f4d31a4615f50098deb1d53732029e726ba9d09fee29f9ffe39` |
