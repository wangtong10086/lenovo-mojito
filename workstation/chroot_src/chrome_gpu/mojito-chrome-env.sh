# shellcheck shell=dash
# Sourced only by Debian's Chromium launcher and the Google Chrome wrapper.
# Leave the process environment untouched unless the complete stack is ready.
mojito_chrome_kgsl() {
    local pid runtime="${XDG_RUNTIME_DIR:-}" kwin=/usr/local/lib/mojito-kwin-kgsl
    local mesa=/usr/local/lib/mojito-chrome-mesa manifest=/etc/vulkan/icd.d/freedreno_icd.aarch64.json
    [ "${MOJITO_HWC_NO_DRM:-0}" = 1 ] && [ "${DISPLAY:-}" = :0 ] &&
        [ "${WAYLAND_DISPLAY:-}" = wayland-0 ] && [ -n "$runtime" ] &&
        [ -S "$runtime/wayland-0" ] && [ -S /tmp/.X11-unix/X0 ] &&
        [ -s "${XAUTHORITY:-}" ] && [ -r "${XAUTHORITY:-}" ] &&
        [ ! -e /etc/mojito-kwin-software ] && [ ! -e /etc/mojito-chromium-software ] &&
        [ "${MOJITO_CHROMIUM_SOFTWARE:-0}" != 1 ] &&
        [ ! -e /dev/dri/card0 ] && [ ! -e /dev/dri/renderD128 ] &&
        [ -r /dev/kgsl-3d0 ] && [ -r /dev/dma_heap/system ] &&
        [ -r "$kwin/icd.json" ] && [ -r "$kwin/libvulkan_freedreno.so" ] &&
        [ -r "$manifest" ] && [ "$manifest" -ef "$mesa/icd.json" ] &&
        [ -s "$mesa/libvulkan_freedreno.so" ] && [ -s "$mesa/egl.json" ] &&
        [ -s "$mesa/egl/libEGL_mojito.so.0" ] &&
        [ -s "$mesa/gallium/targets/dri/libgallium-26.1.0-devel.so" ] &&
        [ -f "$runtime/mojito-kwin-kgsl.active" ] &&
        IFS= read -r pid < "$runtime/mojito-kwin-kgsl.active" || return 1
    case "$pid" in ""|*[!0-9]*) return 1 ;; esac
    [ "/proc/$pid/exe" -ef /usr/local/bin/kwin_wayland_mojito ] || return 1

    # Xwayland presents complete pixmaps via SHM. ANGLE uses EGL/Zink,
    # Skia and Dawn use Vulkan directly. Keep Mesa single threaded until
    # the browser has installed its GPU seccomp filter.
    unset VK_ICD_FILENAMES ENABLE_MOJITO_DRM_LAYER MESA_LOADER_DRIVER_OVERRIDE MOJITO_VK_DMABUF_WSI
    unset LIBGL_ALWAYS_SOFTWARE GALLIUM_DRIVER LP_NUM_THREADS __GLX_VENDOR_LIBRARY_NAME
    export VK_DRIVER_FILES="$manifest" MESA_VK_WSI_DEBUG=sw
    export MOJITO_X11_SHM=1 MESA_VK_WSI_PRESENT_MODE=mailbox
    # The ICD negotiates support with Xwayland and falls back per image.
    export MOJITO_X11_DMABUF="${MOJITO_X11_DMABUF:-1}"
    export GTK_IM_MODULE="${GTK_IM_MODULE:-fcitx}" XMODIFIERS="${XMODIFIERS:-@im=fcitx}"
    export __EGL_VENDOR_LIBRARY_FILENAMES="$mesa/egl.json" LIBGL_KOPPER_DRI2=1
    export mesa_glthread=false GALLIUM_THREAD=0 MESA_SHADER_CACHE_DISABLE=true
}
