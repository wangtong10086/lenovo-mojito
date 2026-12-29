# Mojito for Lenovo TB522FU

[中文](README.md) · [Preview downloads](https://github.com/wangtong10086/lenovo-mojito/releases/tag/v0.1.0-preview.1) · [Direct links and checksums](docs/downloads.en.md) · [Source map](docs/sources.md) · [Testing](docs/testing.md)

An unofficial Android 17 / LineageOS 24.0 port for the Chinese Legion Y900 13 tablet, with a Debian 13 KDE desktop and a Darling compatibility layer for macOS software. The target is **TB522FU CN, SM8750P**. The [architecture map](docs/architecture.md) links each subsystem to its source files.

> [!IMPORTANT]
> **v0.1.0-preview.1 is an offline assembly preview.** The public build has no on-device boot, upgrade or rollback qualification. The tools never connect to a tablet. The release files are unsuitable for sideload or direct flashing. Keep your current system in place.

## Requirements

- Ubuntu 24.04 x86-64, including Ubuntu on Windows WSL2. Use a Linux filesystem for the workspace. Allow 80 GiB free for the download and assembly, in addition to the original archive.
- A lawfully obtained original **CN** factory archive `TB522_ZUXOS_2.5.10.076_Tool.7z` and its password. Length 13,654,993,187 bytes. SHA-256 `0e7c1d17cbbeb2c1305ea2113d03fb2917cbcd9151a324d13d46ad8d32a2aa8b`. Other releases, ROW images and OTA ZIPs cannot substitute for it.
- The release supplies precompiled open components, a custom kernel, Linux and Darling. Factory drivers and vendor software come from your own archive. Google Mobile Services, commercial applications, unlocking tools, OEM firmware downloads and private keys are excluded.

## Assemble the project-signed preview

The default download is **2.59 GiB** across 15 files, including the signed manifest and checksums. The downloader selects the required parts and resumes interrupted transfers. Other profiles include the corresponding sources and self-signing inputs.

Without the factory archive you can still [test the Linux installer](docs/testing.md#linux-install) using the signed download. This host-only check uses a temporary directory and removes the expanded image on completion.

Run the following commands in an Ubuntu terminal as an ordinary user. Check the release public key before trusting a downloaded copy. The SHA-256 of `trust/release-v1.pub` is `f2c89a8d5d3d41501985f44ea849aeae9cca30035adf4ceadc53b3699daf75b7`.

```bash
sudo apt update
sudo apt install ca-certificates git python3 openssl openjdk-21-jdk-headless 7zip \
  e2fsprogs lz4 patchelf zstd unzip zip file libstdc++6 zlib1g
git clone --depth 1 --branch v0.1.0-preview.1 https://github.com/wangtong10086/lenovo-mojito.git
cd lenovo-mojito
sha256sum trust/release-v1.pub
./mojito doctor
./mojito download --list
./mojito download
```

Only the download needs network access. The client checks an Ed25519 signature and SHA-256 digests. Run the same download command to resume a partial transfer. Set the path to your archive, then type the archive password at the local prompt. Keep the output on this computer.

```bash
stock="$HOME/Downloads/TB522_ZUXOS_2.5.10.076_Tool.7z"
base="$HOME/mojito-local"
./mojito extract --stock "$stock" --out "$base/factory"
./mojito assemble --factory "$base/factory" --out "$base/preview-1"
./mojito verify --factory "$base/factory" --out "$base/preview-1"
```

The result has 14 raw images, a receipt and checksums. Release signatures apply only to the exact build. Never post the output or assume that verification makes a device eligible for installation. For Windows PowerShell, see [Windows commands](docs/assembly.md#windows).

## Choose a personal signing identity

Use this path from your first version if you need control over future builds. After extracting the factory archive above, choose a new identity and a fresh output directory.

```bash
./mojito download --profile self
./mojito assemble --mode self --identity my-tablet --create \
  --factory "$base/factory" --out "$base/personal-1"
./mojito verify --mode self --identity my-tablet \
  --factory "$base/factory" --out "$base/personal-1"
```

Back up `~/.local/share/mojito-community/identities/my-tablet` securely. The key files are protected by filesystem permissions and require separate protection at rest. Never share them. Omit `--create` for later builds. Keep project and personal signing histories separate. Presigned upstream components retain their own identity. [Signing and continuity](docs/signing.md) · [Device constraints](docs/device.md)

## Development

The Android build uses `userdebug`. USB and wireless debugging are off by default. An authorized host can use `adb root` after the owner enables the required developer options. The host checks the compiled SELinux policies for Android and recovery. The only allowed permissive domain is the AOSP debug shell domain `su`. Recovery behavior under the stricter policy still needs hardware testing.

- [Android build](docs/build.md) and [workstation build](docs/workstation.md). Upstream checkouts are pinned in [manifests](manifests/) and [workstation/locks](workstation/locks/). Apply the patches in [series order](patches/series.json).
- Source downloads are available alongside the binaries. Use `./mojito download --profile sources` and `./mojito sources --out "$HOME/mojito-sources"` to verify and join them.
- Run [tools/ci](tools/ci) for offline tests. See [contributing](CONTRIBUTING.md) and [security reporting](SECURITY.md).
- New standalone work uses [Apache-2.0](LICENSE) by default. Upstream works and changes remain under their respective licenses. See [NOTICE](NOTICE). This project is independent of the device manufacturer and upstream projects.
