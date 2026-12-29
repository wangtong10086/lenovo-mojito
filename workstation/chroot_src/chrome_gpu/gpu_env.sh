#!/bin/sh
# GPU offload & native Turnip Vulkan environment for Lenovo Legion Y900 13 (mojito, Adreno 830).
# Sourced by start-mojito-gui.sh (owned by Item #3).
# Optional role selector before sourcing:
#   plasma       Wayland Plasma session and its Qt Quick clients
#   compositor   KWin uses GL and selects its own private driver
#   recovery     automatic restart after an unexpected session exit

export MESA_SHADER_CACHE_MAX_SIZE="${MESA_SHADER_CACHE_MAX_SIZE:-2G}"

# KWin inherits the Plasma environment. Strip only the application stack
# we installed, including the GLVND vendor and the private libva search path.
# A second login shell must not keep appending the same directory.
if [ -n "${MOJITO_GPU_RELEASE:-}" ]; then
    _mojito_va="/usr/local/lib/mojito-gpu/$MOJITO_GPU_RELEASE/va"
    case "${LD_LIBRARY_PATH:-}" in
        "$_mojito_va") unset LD_LIBRARY_PATH ;;
        "$_mojito_va":*) export LD_LIBRARY_PATH="${LD_LIBRARY_PATH#"$_mojito_va":}" ;;
    esac
    unset _mojito_va __EGL_VENDOR_LIBRARY_FILENAMES __GLX_VENDOR_LIBRARY_NAME OCL_ICD_VENDORS RUSTICL_ENABLE
    unset LIBVA_DRIVERS_PATH MOJITO_VA_DEFAULT MOJITO_GPU_RELEASE MOJITO_X11_SHM
fi

# Gate Turnip/Zink strictly on a verified Adreno 830 (SM8750P Gen8) KGSL Turnip opt-in marker
# (/etc/mojito-turnip-a830.enabled). Older Adreno 740 / upstream Debian Turnip ICDs fail
# vkEnumeratePhysicalDevices (VK_ERROR_INITIALIZATION_FAILED) on Adreno 830 and crash KWin.
_MOJITO_TURNIP_ICD=""
if [ -f /etc/mojito-turnip-a830.enabled ]; then
    if [ -r /usr/local/lib/mojito-turnip/libvulkan_freedreno.so ] && [ -r /etc/vulkan/icd.d/freedreno_kgsl_icd.json ]; then
        _MOJITO_TURNIP_ICD="/etc/vulkan/icd.d/freedreno_kgsl_icd.json"
    elif [ -r /usr/share/vulkan/icd.d/freedreno_icd.json ]; then
        _MOJITO_TURNIP_ICD="/usr/share/vulkan/icd.d/freedreno_icd.json"
    fi
fi

# Detect Layer 3 unified zero-config GPU stack: virtual DRM renderD129 + GLVND
# 10_mojito.json + Turnip Vulkan ICD + mojito_gbm.so on KGSL.
_mojito_layer3=0
if [ -r /dev/dri/renderD129 ] && [ -w /dev/dri/renderD129 ] &&
   [ ! -d /dev/dri/renderD129 ] && [ ! -e /dev/dri/card0 ] &&
   [ ! -e /dev/dri/renderD128 ] && [ -r /dev/kgsl-3d0 ] &&
   [ -r /etc/glvnd/egl_vendor.d/10_mojito.json ] &&
   [ -r /etc/vulkan/icd.d/freedreno_icd.aarch64.json ] &&
   [ -r /usr/lib/aarch64-linux-gnu/gbm/mojito_gbm.so ] &&
   [ ! -e /etc/mojito-kwin-software ]; then
    _mojito_layer3=1
fi

if [ -n "$_MOJITO_TURNIP_ICD" ]; then
    unset LIBGL_ALWAYS_SOFTWARE GALLIUM_DRIVER MOJITO_HWC_NO_DRM QT_QUICK_BACKEND QMLSCENE_DEVICE
    export ENABLE_MOJITO_DRM_LAYER=1
    export VK_ICD_FILENAMES="$_MOJITO_TURNIP_ICD"
    export MESA_LOADER_DRIVER_OVERRIDE=zink
    export MOJITO_VK_DMABUF_WSI="${MOJITO_VK_DMABUF_WSI:-1}"
    # Set MOJITO_WSI_FORCE_LINEAR=1 during Milestone L1 Adreno 830 Gen8 bring-up if UBWC v5 is not yet enabled
    if [ -n "${MOJITO_WSI_FORCE_LINEAR:-}" ]; then export MOJITO_WSI_FORCE_LINEAR; fi

    # Native Qt6 Quick / Kirigami / Plasma 6 Vulkan RHI directly on Turnip Adreno 830
    # (bypasses Mesa Zink OpenGL->Vulkan CPU translation + zfq0 thread; zero-copy UBWC dmabuf via vk_drm_layer).
    # Any legacy Qt6 app needing OpenGL can opt out with: QSG_RHI_BACKEND=opengl <app>
    if [ "${MOJITO_GPU_ENV_ROLE:-session}" != "compositor" ]; then
        if [ -z "${QSG_RHI_BACKEND:-}" ]; then
            export QSG_RHI_BACKEND=vulkan
        fi
    fi
elif [ "$_mojito_layer3" = 1 ] && [ "${MOJITO_GPU_ENV_ROLE:-session}" != "recovery" ]; then
    # Layer 3 unified zero-config path: EGL (10_mojito.json), GBM (mojito_gbm.so),
    # Vulkan (freedreno_icd.aarch64.json), and VA-API (mojito_drv_video.so) all
    # auto-discover on /dev/dri/renderD129 without Layer 1/2 env overrides.
    unset LIBGL_ALWAYS_SOFTWARE MOJITO_HWC_NO_DRM LP_NUM_THREADS \
          QT_QUICK_BACKEND QMLSCENE_DEVICE \
          ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES VK_DRIVER_FILES \
          __EGL_VENDOR_LIBRARY_FILENAMES MESA_LOADER_DRIVER_OVERRIDE \
          GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI MESA_VK_WSI_DEBUG \
          MOJITO_WSI_DMA MOJITO_X11_SHM LIBGL_KOPPER_DRI2 LIBVA_DRIVERS_PATH
    if [ "${MOJITO_GPU_ENV_ROLE:-session}" = "compositor" ]; then
        unset __GLX_VENDOR_LIBRARY_NAME OCL_ICD_VENDORS RUSTICL_ENABLE \
              MOJITO_VA_DEFAULT MOJITO_GPU_RELEASE
        export QSG_RHI_BACKEND=opengl
    else
        # Keep release metadata, Rusticl OpenCL, private GLX vendor, and patched
        # libva transport path from active/env.sh while stripping legacy Layer 1/2 overrides.
        if [ -r /usr/local/lib/mojito-gpu/active/env.sh ]; then
            . /usr/local/lib/mojito-gpu/active/env.sh
            unset LIBGL_ALWAYS_SOFTWARE MOJITO_HWC_NO_DRM LP_NUM_THREADS \
                  QT_QUICK_BACKEND QMLSCENE_DEVICE \
                  ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES VK_DRIVER_FILES \
                  __EGL_VENDOR_LIBRARY_FILENAMES MESA_LOADER_DRIVER_OVERRIDE \
                  GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI MESA_VK_WSI_DEBUG \
                  MOJITO_WSI_DMA MOJITO_X11_SHM LIBGL_KOPPER_DRI2 LIBVA_DRIVERS_PATH
        fi
        # Native Qt6 Quick / Kirigami / Plasma 6 Vulkan RHI directly on Turnip Adreno 830
        # via zwp_linux_dmabuf_v1 v4 (bypasses Mesa Zink GL->VK translation).
        if [ -e /etc/mojito-qt-software ]; then
            export QSG_RHI_BACKEND=opengl
        elif [ -z "${QSG_RHI_BACKEND:-}" ] || [ "${MOJITO_GPU_ENV_ROLE:-}" = "plasma" ]; then
            export QSG_RHI_BACKEND=vulkan
        fi
    fi
else
    # Ordinary EGL clients need llvmpipe on this Debian version. In particular,
    # the distro EGL driver can report Zink and still commit black wl_shm buffers.
    unset ENABLE_MOJITO_DRM_LAYER VK_ICD_FILENAMES MESA_LOADER_DRIVER_OVERRIDE GALLIUM_DRIVER MOJITO_VK_DMABUF_WSI LIBGL_KOPPER_DRI2
    export LIBGL_ALWAYS_SOFTWARE=1
    export MOJITO_HWC_NO_DRM=1
    export LP_NUM_THREADS="${LP_NUM_THREADS:-4}"
    export QSG_RHI_BACKEND=opengl
    # A failed panel and a failed desktop are different recovery domains.
    # Tag only the automatic panel fallback on a working compositor. Use a
    # distinct Mesa boolean spelling so a later explicit =1 still wins.
    if [ "${MOJITO_PLASMA_ONLY_RESTART:-}" = 1 ] &&
       [ "${MOJITO_GPU_ENV_ROLE:-}" = recovery ] && [ "$_mojito_layer3" = 1 ]; then
        export LIBGL_ALWAYS_SOFTWARE=true
        export MOJITO_PANEL_SOFTWARE=1
    fi
    case "${MOJITO_GPU_ENV_ROLE:-}" in
        compositor|recovery|plasma)
            unset VK_DRIVER_FILES MESA_VK_WSI_DEBUG MOJITO_WSI_DMA
            ;;
    esac
    # A compositor ICD by itself is not an activated application stack.
    # Without active/env.sh, LIBGL_ALWAYS_SOFTWARE stays set, Turnip rejects
    # vkCreateInstance and Qt Quick cannot create a Vulkan scene graph.
    # Keep the OpenGL fallback on first-install failure or explicit rollback.
    _mojito_kgsl=/usr/local/lib/mojito-kwin-kgsl
    if [ "${MOJITO_GPU_ENV_ROLE:-}" = plasma ] && [ "${XDG_SESSION_TYPE:-}" = wayland ] &&
        [ "${QT_QPA_PLATFORM:-}" = wayland ] && [ ! -e /etc/mojito-qt-software ] &&
        [ ! -e /etc/mojito-kwin-software ] && [ ! -e /dev/dri/card0 ] &&
        [ ! -e /dev/dri/renderD128 ] && [ -r /dev/kgsl-3d0 ] &&
        [ -r "$_mojito_kgsl/icd.json" ] && [ -r "$_mojito_kgsl/libvulkan_freedreno.so" ] &&
        [ -r /usr/local/lib/mojito-gpu/active/env.sh ]; then
        export VK_DRIVER_FILES="$_mojito_kgsl/icd.json"
        export MESA_VK_WSI_DEBUG=sw
        # Only this private Wayland driver understands shared transfer buffers.
        # The heap and Vulkan import can each fall back to ordinary wl_shm.
        if [ ! -e /etc/mojito-qt-copy ]; then
            export MOJITO_WSI_DMA=1
        fi
        unset QT_QUICK_BACKEND QMLSCENE_DEVICE
        export QSG_RHI_BACKEND=vulkan
        # Only a deliberately selected desktop release may override client GL.
        # Compositor and recovery sessions retain their own EGL selection.
        . /usr/local/lib/mojito-gpu/active/env.sh
    fi
    unset _mojito_kgsl
fi
unset _MOJITO_TURNIP_ICD _mojito_layer3 MOJITO_PLASMA_ONLY_RESTART

# The Plasma and D-Bus session entry points run with clean environments.
# Select the private Qt Quick ABI only for the accelerated guest desktop.
# A Debian upgrade between boot and login disables the override too.
mojito_quick_dir() (
    root=/usr/local/lib/mojito-qt
    abi=/usr/lib/aarch64-linux-gnu
    name=libQt6Quick.so.6
    [ -f "$root/active" ] && [ ! -L "$root/active" ] &&
        [ "$(stat -c '%u:%g:%a' "$root/active")" = 0:0:644 ] || exit 1
    read -r stock patched extra < "$root/active" || exit 1
    case "$stock$patched" in *[!0-9a-f]*) exit 1;; esac
    [ "${#stock}" = 64 ] && [ "${#patched}" = 64 ] && [ -z "$extra" ] && [ "$stock" != "$patched" ] || exit 1
    dir="$root/$patched"
    [ "$(readlink -f "$dir")" = "$dir" ] &&
        [ "$(stat -c '%u:%g:%a' "$root")" = 0:0:755 ] &&
        [ "$(stat -c '%u:%g:%a' "$dir")" = 0:0:755 ] &&
        [ -f "$dir/$name" ] && [ ! -L "$dir/$name" ] &&
        [ "$(stat -c '%u:%g:%a' "$dir/$name")" = 0:0:644 ] || exit 1
    [ "$(readlink "$abi/$name")" = "$name.8.2" ] &&
        [ -f "$abi/$name.8.2" ] && [ ! -L "$abi/$name.8.2" ] || exit 1
    printf '%s  %s\n' "$stock" "$abi/$name.8.2" "$patched" "$dir/$name" |
        sha256sum --status -c - || exit 1
    printf '%s\n' "$dir"
)
if [ "${MOJITO_GPU_ENV_ROLE:-}" = plasma ] && [ "${XDG_SESSION_TYPE:-}" = wayland ] &&
        [ "${LIBGL_ALWAYS_SOFTWARE:-0}" = 0 ] && [ "${QSG_RHI_BACKEND:-}" = vulkan ] &&
        [ -r /usr/local/lib/mojito-qt/active ] &&
        _mojito_quick=$(mojito_quick_dir); then
    export LD_LIBRARY_PATH="$_mojito_quick${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    # The verified desktop bundle also gates the Wayland guest defaults.
    # Inherit them through both Plasma and D-Bus, including the direct
    # non-root launcher. Keep explicit zeroes and the fallback paths.
    export DARLING_WAYLAND_DAMAGE_REGIONS="${DARLING_WAYLAND_DAMAGE_REGIONS:-1}"
    export DARLING_WAYLAND_CPU_UPLOAD="${DARLING_WAYLAND_CPU_UPLOAD:-1}"
    export DARLING_WAYLAND_DMA_HEAP="${DARLING_WAYLAND_DMA_HEAP:-1}"
    export DARLING_APPKIT_EARLY_WHEEL="${DARLING_APPKIT_EARLY_WHEEL:-1}"
    export DARLING_WAYLAND_WHEEL_CLOCK="${DARLING_WAYLAND_WHEEL_CLOCK:-1}"
    export DARLING_APPKIT_PIXEL_TAIL="${DARLING_APPKIT_PIXEL_TAIL:-1}"
fi
unset _mojito_quick
unset -f mojito_quick_dir

# Disable AT-SPI accessibility IPC churn on Qt/GTK toolkits
export NO_AT_BRIDGE=1
export QT_LINUX_ACCESSIBILITY_ALWAYS_ON=0
