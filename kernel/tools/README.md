# TB522FU workstation kernel

`Image` is the original 2.5.10.076 arm64 GKI. `Image-pidns` is the default
LineageOS 24.0 kernel selected in the device BoardConfig. The Android build
uses the original DTB, DTBO, UAPI and driver modules, with one additional
vendor module for video statistics. For a stock-kernel build
set `MOJITO_USE_STOCK_GKI=true` in the build environment. The stock GKI
cannot supply PID/user/IPC namespace isolation, Landlock, or container
networking to the Debian workstation.

## Reproduce the image

Use a dedicated ext4 scratch directory. The commands below start in the
Android source root with an empty `out/mojito-chrome`. They require the
kernel build dependencies, Git, make, OpenSSL, kmod, Python with
`pyelftools` (tested with 0.32), QEMU arm64 and a static arm64 C compiler.
The kernel compiler is the Android clang-r510928 prebuilt, build 11368308.
The platform checkout provides `prebuilts/kernel-build-tools/linux-x86/bin/pahole`
1.25, SHA-256 `03785239d7f5d4f65ef849da5b7369e40850434acad7b64127d68d25ff8e2a13`.

```bash
set -euo pipefail
export GKI_WORK="$PWD/out/mojito-chrome"
kdir="$PWD/device/lenovo/mojito-kernel"
mkdir -p "$GKI_WORK"
touch "$GKI_WORK/.out-dir"
checkout_gki_input() {
    local dest="$GKI_WORK/$1" remote="$2" rev="$3"
    shift 3
    test ! -e "$dest"
    git init -b mojito "$dest"
    git -C "$dest" remote add origin "https://android.googlesource.com/$remote"
    if (( $# )); then
        git -C "$dest" sparse-checkout set --cone "$@"
        git -C "$dest" config remote.origin.promisor true
        git -C "$dest" config remote.origin.partialclonefilter blob:none
    fi
    git -C "$dest" fetch --depth=1 --no-tags origin "$rev"
    git -C "$dest" checkout -B mojito FETCH_HEAD
}
checkout_gki_input common kernel/common 5d4cdf2ffe450963010006be4b2f07e51702995b
checkout_gki_input prebuilt-clang platform/prebuilts/clang/host/linux-x86 \
    refs/tags/android-15.0.0_r1 clang-r510928
sysroot=toolchains/llvm/prebuilt/linux-x86_64/sysroot
checkout_gki_input ndk-r26 toolchain/prebuilts/ndk/r26 \
    abad5cbde7eb9684e37d7569810743a8a34826af \
    "$sysroot/usr/include" "$sysroot/usr/lib/aarch64-linux-android/31"

JOBS=16 "$kdir/tools/build-pid-gki"
cmp "$kdir/Image-pidns" "$GKI_WORK/pid/arch/arm64/boot/Image"
python3 "$kdir/tools/check-pid-gki.py" "$GKI_WORK"
"$kdir/tools/smoke-pid-gki"
"$kdir/tools/smoke-sd-crc"
```

The script checks the input revisions, requires clean tracked sources and
uses a lock in the scratch directory. It applies eight patches during
the build and reverses them on exit. Both vDSOs use the same debug path
map as the kernel and vendor module so build IDs are independent of the
absolute scratch directory. The patches are applied in this order.

1. `arm64-va39-reservations.patch`: VA39 headroom for desktop V8 arenas in child PID namespaces.
2. `mojito-drm-render.patch`: virtual render-only DRM node `/dev/dri/renderD129` (zero collision with `msm_drm` card0/renderD128).
3. `mojito-nftables-kabi.patch`: moves `nf_tables`'s single `u8 gencursor` byte into existing `struct nftables_pernet` (`net_generic`) so `struct net` remains 100% KMI-identical.
4. `mojito-brnf-kabi.patch`: moves `NETFILTER_FAMILY_BRIDGE`'s `hooks_bridge[5]` into `netfilter_net_ops` `pernet` (`net_generic`, hidden from `__GENKSYMS__` in `linux/netfilter.h`) and places `SKB_EXT_BRIDGE_NF` in byte-6 alignment padding of `struct skb_ext` (`sizeof == 8` and all stock offsets unchanged) so `struct net`, `struct netns_nf`, and `struct sk_buff` remain 100% KMI/CRC-identical.
5. `mojito-ipvlan-kabi.patch`: makes `CONFIG_IPVLAN_L3S` opt-in (`default n`) so `CONFIG_IPVLAN=y` provides L2/L3 modes without selecting `CONFIG_NET_L3_MASTER_DEV`.
6. `mmc-sd-ext-crc.patch` retries a CMD48 CRC failure during initial
   detection of a removable UHS card that still reports physical presence.
   It discards partial state and reruns negotiation up to twice, before
   cache enablement or block device publication. No change to mounted I/O.
7. `mmc-sd-tuning-restart.patch` handles a removable host returning 1
   from UHS tuning during initial detection or a suspended card's resume.
   It allows at most two more UHS negotiations with the same card present.
   If the host withdraws all allowed UHS modes, make one final non-UHS
   attempt with S18R cleared, even if a power cycle restores host modes.
   A repeated restart request without a mode reduction still fails at the
   original limit.
   The speed selection keeps the intersection of the host's reduced
   capabilities across init_card callbacks. Resume checks the CID again.
   A later power cycle starts with a fresh limit. The host still controls
   signaling, tuning and fallback. No active block request is retried here.
8. `mmc-sd-first-read.patch` allows one additional negotiation when the
   general-information CMD48 following a tuning restart times out during
   its data phase. It requires removable UHS media, positive card detect
   and the same CID on return. The timeout and CRC retry budgets cannot
   stack. A command error, a later extension timeout, persistent failure,
   or a card change still fails the attach. The helper reports the phase
   inside MMC core without changing the exported ABI.

Do not share this tree with another build. The expected Linux release is
`6.6.139-android15-8-g5d4cdf2ffe45-mojito10-4k`. The expected SHA-256 is
`1ef9b2ade0e5908a06916bff2ba7894bc960c17bb1dc2821b729732ad7bc0cf2`.

`smoke-sd-crc` boots a diskless QEMU virt guest with a synthetic MMC host
and checks 64 attach and runtime PM scenarios plus 21 command controls.
Use `--control` with mojito6, `--previous` with mojito7, `--two-restarts`
with mojito8 and `--fallback` with mojito9, each in its own GKI_WORK.
Run the default `--candidate` with mojito10. The suite checks
CMD48 CRC handling, tuning retries, restored host capabilities, fallback
with and without high-speed support, and refusal of replacement media
after suspend. Cases 51 to 63 exercise transient and persistent CMD48
timeouts after a tuning restart. They separate command, data, specific
extension and mixed errors and check both media identity and the reduced
mode. The lab driver accepts only QEMU virt
and stays outside all ROM module directories. This exercises real MMC core
code with scripted card responses. It does not model the physical PHY.

The extra cases issue a no-data CMD5 during tuning with three retries.
Check that the core stops on the first successful reply. When no reply
arrives, the virtual host observes four attempts. The controls distinguish
an ignored probe result from a fatal tuning error or a later CMD48 failure.
One sequence performs five runtime resumes, probing only on alternating
wakes. The tests also cover mode reduction, reinitialization and changed
media. No real card or proprietary driver is loaded. Logs and the test
module stay under `$GKI_WORK/sd-lab-info/`.

Keep controller command timeouts separate from failed block I/O in the
on-device report. A counter delta alone cannot identify the command.
Check the opcode, retry sequence, tuning interval and subsequent data
requests, and preserve any inconclusive samples.

### Enabled workstation configs (37 audited additions, 0 stock options removed)

- **Namespaces & sandboxing**: `CONFIG_PID_NS=y`, `CONFIG_USER_NS=y`, `CONFIG_IPC_NS=y`, `CONFIG_POSIX_MQUEUE=y`, `CONFIG_POSIX_MQUEUE_SYSCTL=y`, `CONFIG_TMPFS_XATTR=y`, `CONFIG_TMPFS_POSIX_ACL=y`, `CONFIG_SECURITY_PATH=y`, `CONFIG_SECURITY_LANDLOCK=y` (Landlock ABI v3; `CONFIG_LSM` already begins with `landlock,`).
- **Container & VM networking**: `CONFIG_NF_TABLES=y`, `CONFIG_NF_TABLES_INET=y`, `CONFIG_NF_TABLES_IPV4=y`, `CONFIG_NF_TABLES_IPV6=y`, `CONFIG_NFT_{CT,NAT,MASQ,REDIR,COMPAT,REJECT,REJECT_INET,REJECT_IPV4,REJECT_IPV6,LIMIT,LOG,HASH,FIB,FIB_IPV4,FIB_IPV6,FIB_INET}=y`, `CONFIG_NETFILTER_FAMILY_BRIDGE=y`, `CONFIG_BRIDGE_NETFILTER=y`, `CONFIG_NETFILTER_XT_MATCH_ADDRTYPE=y`, `CONFIG_NETFILTER_XT_TARGET_CHECKSUM=y`, `CONFIG_MACVLAN=y`, `CONFIG_IPVLAN=y`, `CONFIG_VXLAN=y`, `CONFIG_VHOST_NET=y`.
- **IPv6 NAT** uses nf_tables. Android FCM 202404 requires the old ip6tables backend (`CONFIG_IP6_NF_NAT`) to stay disabled. The QEMU test creates empty postrouting NAT chains in private network namespaces and queries the committed chains for inet, IPv4 and IPv6. Packet forwarding still needs a hardware check.
- **Module trust anchor**: `CONFIG_MODULE_SIG_KEY="gki-public.pem"` (public DER certificate extracted from the checked stock `Image`). Keep the original modules and their signatures. Never run `modules_install` for this target.

### Intentionally disabled configs (KMI / SELinux / EL2 boundaries)

- `CONFIG_SYSVIPC=n`: globally blocked by AOSP `domain.te:1377` neverallow (`{ shm sem msg msgq }`); `CONFIG_POSIX_MQUEUE=y` + `CONFIG_IPC_NS=y` provides `CLONE_NEWIPC` and `mqueue` cleanly.
- `CONFIG_CGROUP_PIDS=n`, `CONFIG_CGROUP_DEVICE=n`, `CONFIG_NETFILTER_XT_MATCH_CGROUP=n`, `CONFIG_CFS_BANDWIDTH=n`, `CONFIG_FANOTIFY=n`, `CONFIG_CHECKPOINT_RESTORE=n`: alter STG-frozen KMI structs (`cgroup`, `css_set`, `task_group`, `cfs_rq`, `rq`, `user_namespace`, `ucounts`, `fsnotify_group`, `ipc_ids`) used by `sched-walt.ko`, `lenovohyperSched.ko`, and stock DLKM modules. Cgroup v2 device filtering already uses `CONFIG_CGROUP_BPF=y`.
- `CONFIG_SECURITY_YAMA=n`: default `ptrace_scope=1` breaks non-child `gdb`/`strace` attachment and Android debugging tools.
- `CONFIG_GUNYAH_QCOM_PLATFORM=n`: selects built-in `CONFIG_QCOM_SCM`, colliding with `vendor_ramdisk/qcom-scm.ko`. On SM8750P, Qualcomm's Gunyah Type-1 hypervisor owns EL2 permanently (so built-in `CONFIG_KVM=y` has no EL2/HYP mode, while built-in `CONFIG_GUNYAH=y` already exposes `/dev/gunyah` for Android AVF `crosvm_domain`).

## Why the memory placement patch is needed

In a 39-bit address space, a desktop V8 sandbox may reserve a smaller
region and subsequently require shared mappings above it. On the first
PID-enabled build the native top-down search could put the reservation
right below existing mappings. A WebGPU transfer then failed even with
plenty of physical memory available.

The kernel searches for an extra 16 GiB above certain native arm64
reservations in child PID namespaces. The mapping must be private,
anonymous, movable, `MAP_NORESERVE` and `PROT_NONE`, with a 4 GiB aligned
address hint and a power-of-two arena of at least 16 GiB plus 4 GiB
minus one page of alignment padding. Only the requested length is mapped.
This leaves Android's initial PID namespace, compat tasks, ordinary
reservations, fixed mappings, page permissions and ASLR settings unchanged.

## Validation and packaging

The offline checker (`tools/check-pid-gki.py`) verifies:
- All **9,267/9,267** stock exported symbol names, public/GPL tables, and 32-bit CRCs match verbatim (allowing only the 6 strictly additive `CONFIG_USER_NS` `uidgid.h` helpers `from_kgid`, `from_kgid_munged`, `from_kuid`, `from_kuid_munged`, `make_kgid`, `make_kuid`).
- All **10,682** stock named BTF records match with **0** STG ABI diffs (allowlisting only `skb_ext` byte-6 padding at `size == 8` and 5 kernel-internal records absent from `abi_gki_aarch64.stg`: `br_input_skb_cb`, `net_bridge`, `nf_queue_entry`, `security_hook_heads`, `security_list_options`).
- All **95** original `system_dlkm` CMS signatures and all **40,254** versioned imports across **715** stock module copies and the workstation video module resolve with **0** errors. The local module must match the exact kernel release.

The QEMU arm64 smoke test (`tools/smoke-pid-gki`) boots both the stock GKI
(negative control) and candidate `Image` with three original signed GKI
modules (`can.ko`, `can-raw.ko`, `8021q.ko`), validating PID/NET namespaces,
VA39 64/128/256 GiB + fragmented reservations, virtual DRM `renderD129`,
unprivileged `CLONE_NEWUSER` + nested `NEWNS|NEWPID|NEWIPC|NEWNET`,
`POSIX_MQUEUE`, `TMPFS_XATTR`, Landlock ABI v3 enforcement, `nf_tables`
inet/ip/ip6 NAT creation and lookup, `macvlan`/`ipvlan`/`bridge`/`br_netfilter`, and `vhost-net`.

## Known boundaries

The stock kernel has `CONFIG_MODULE_ALLOW_BTF_MISMATCH=y`. The rebuilt
base BTF changes type IDs and string offsets. Existing signed modules
load normally while their split BTF is rejected, so some per-module
tracing metadata is unavailable.

## Iris video queue counters

Run `tools/build-video-busy` from this kernel directory after building the
matching mojito10 GKI as described above. It compares the built Image with
`Image-pidns` and builds `vendor_dlkm/mojito_video_busy.ko` using that
kernel's configuration and symbol versions. The existing vendor module
list loads it after the display and codec drivers.

Reading `/sys/kernel/mojito_video_busy` returns three decimal values in
nanoseconds, sampled under one lock. The first is monotonic time, followed
by cumulative decode and encode input-queue busy time. Use the difference
between two snapshots. A direction counts once while one or more accepted
nonempty input buffers are owned by the driver. This measures queue
occupancy, including driver and firmware latency. It provides no per-client
information and does not count software codecs. The V4L2 minors come from
the Iris platform device. Missing video nodes yield ENODEV.

The module uses the built-in VB2 and V4L2 tracepoints. It retains at most
256 outstanding input records and exposes only aggregate times. Extremely
short jobs completed before QBUF returns and excess submissions at capacity
can be undercounted. No tracing session or debugfs access is required.
