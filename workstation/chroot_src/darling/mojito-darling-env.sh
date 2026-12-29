#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Centralized desktop/GPU/Wayland/PipeWire/IME/OOM environment for Darling on mojito.
# Sourced by /usr/local/bin/darling-app (and desktop .app / Mach-O launches).
# Zero per-app hacks: optional caller overrides (DARLING_APPKIT_BACKEND, DPREFIX, etc.) are preserved.

case "${TMPDIR:-}" in
    ""|/data/*) export TMPDIR="/tmp" ;;
    *) [ -d "$TMPDIR" ] || export TMPDIR="/tmp" ;;
esac

if [ -d /opt/darling/bin ]; then
    case ":${PATH:-}:" in
        *:/opt/darling/bin:*) ;;
        *) export PATH="/opt/darling/bin:${PATH:-/usr/local/bin:/usr/bin:/bin}" ;;
    esac
fi

if [ -d /opt/darling/share ]; then
    case ":${XDG_DATA_DIRS:-/usr/local/share:/usr/share}:" in
        *:/opt/darling/share:*) ;;
        *) export XDG_DATA_DIRS="/usr/local/share:/opt/darling/share:/usr/share" ;;
    esac
fi

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/xdg-runtime-droid}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/tmp/xdg-runtime-droid/bus}"
export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
export DISPLAY="${DISPLAY:-:0}"
export XMODIFIERS="${XMODIFIERS:-@im=fcitx}"
export LANG="${LANG:-zh_CN.UTF-8}"
# Default to non-setuid LAUNCHER_MODE_NONROOT under strict SELinux Enforcing
# (zero dac_override / dac_read_search / overlayfs AVCs).
export DARLING_NONROOT="${DARLING_NONROOT:-1}"

# Source unified Mojito GPU env (Turnip Vulkan / Zink / VA-API) when launched from
# non-login contexts (KDE .desktop, Dolphin, KRunner, binfmt_misc) without clobbering
# an already-configured desktop session environment.
# Only discard the supervisor's panel-local fallback. Keep the global
# recovery path and explicit user overrides. Recheck all device gates at
# launch since the selected stack can disappear after the panel started.
if [ "${MOJITO_PANEL_SOFTWARE:-}" = 1 ] && [ "${MOJITO_GPU_ENV_ROLE:-}" = recovery ] &&
   [ "${LIBGL_ALWAYS_SOFTWARE:-}" = true ] && [ "${MOJITO_HWC_NO_DRM:-}" = 1 ] &&
   [ -z "${MOJITO_GPU_RELEASE:-}" ] && [ -z "${GALLIUM_DRIVER:-}" ] &&
   [ -z "${MESA_LOADER_DRIVER_OVERRIDE:-}" ] &&
   [ -r /usr/local/share/mojito/gpu_env.sh ] && [ -r /usr/local/lib/mojito-gpu/active/env.sh ]; then
    unset MOJITO_PANEL_SOFTWARE QSG_RHI_BACKEND
    export MOJITO_GPU_ENV_ROLE=session
    . /usr/local/share/mojito/gpu_env.sh
elif [ -z "${MOJITO_GPU_RELEASE:-}" ] && [ -z "${LIBGL_ALWAYS_SOFTWARE:-}" ] &&
   [ -r /usr/local/share/mojito/gpu_env.sh ]; then
    MOJITO_GPU_ENV_ROLE="${MOJITO_GPU_ENV_ROLE:-session}" . /usr/local/share/mojito/gpu_env.sh
fi

# SELinux Enforcing guard: fuse-overlayfs violates AOSP domain.te:1951 (fuse:file execute).
case "${DARLING_OVERLAY:-}${DARLING_FS_MODE:-}" in
    *fuse*)
        echo "mojito-darling: fuse-overlayfs is unsupported under SELinux Enforcing; using kernel overlayfs" >&2
        unset DARLING_OVERLAY DARLING_FS_MODE
        ;;
esac

# Keep macOS child workloads above KWin (0) and Plasma (100) so memcg OOM reaps runaway
# apps inside mojito_linux_gui before destabilizing the compositor or Android.
if [ -r /proc/self/oom_score_adj ] && [ -w /proc/self/oom_score_adj ]; then
    _darling_oom="$(cat /proc/self/oom_score_adj 2>/dev/null || echo 0)"
    case "$_darling_oom" in
        ''|*[!0-9-]*) _darling_oom=0 ;;
    esac
    if [ "$_darling_oom" -lt 200 ]; then
        printf '200\n' > /proc/self/oom_score_adj 2>/dev/null || true
    fi
    unset _darling_oom
fi
