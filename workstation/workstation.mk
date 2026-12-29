#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Pure-native zero-Magisk Linux Workstation & External Display integration
# for Lenovo Legion Y900 13 / Yoga Tab Plus Gen 2 (TB522FU / mojito).
#
# Include from device/lenovo/mojito/device.mk:
#   $(call inherit-product-if-exists, vendor/mojito/workstation/workstation.mk)
#

WORKSTATION_PATH := vendor/mojito/workstation

PRODUCT_SOONG_NAMESPACES += \
    $(WORKSTATION_PATH)

# Community builds include the complete rendering stack.
PRODUCT_PACKAGES += mojito-display-hint
# Keep the tested late composition window if Android selects 90 Hz.
# Use 120 Hz during a short pause. Drop the request after 9 seconds
# and leave interactive refresh and visible animation cadence unchanged.
PRODUCT_VENDOR_PROPERTIES += debug.sf.late.sf.duration.90=3150000
PRODUCT_SYSTEM_EXT_PROPERTIES += \
    debug.mojito.hwc.resthz=120 \
    debug.mojito.hwc.holdms=20 \
    debug.mojito.hwc.pausems=9000 \
    debug.mojito.hwc.sparse=1 \
    debug.mojito.hwc.plane=3
PRODUCT_COPY_FILES += \
    $(foreach f,manifest libQt6Quick.so.6,\
        $(WORKSTATION_PATH)/offline/qt-quick/$(f):$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/qt-quick/$(f))

# ---------------------------------------------------------------------------
# Android Virtualization Framework (AVF) APEX (bundles VmTerminalApp + liblinux_hwc_jni
# via RELEASE_AVF_SUPPORT_CUSTOM_VM_WITH_PARAVIRTUALIZED_DEVICES=true)
# ---------------------------------------------------------------------------
PRODUCT_PACKAGES += \
    com.android.virt

PRODUCT_COPY_FILES += \
    packages/modules/Virtualization/build/apex/permissions/features_com.android.virt.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/permissions/android.software.virtualization_framework.xml

# ---------------------------------------------------------------------------
# Pure-native system_ext daemons, helpers, UI, and init scripts (ZERO Magisk)
# ---------------------------------------------------------------------------
PRODUCT_PACKAGES += \
    init.mojito.workstation.rc \
    mojito-linux-setup \
    mojito-tfcard \
    start-mojito-gui.sh \
    mojito-hotkey \
    mojito-dp-guard \
    mojito-dock-ctl \
    mojito-extdisplay-daemon \
    dock_quirks.conf \
    mojito_extdisplay_helper \
    mojito_sysctrl_helper \
    MojitoExtDisplay

PRODUCT_PACKAGES += mojito-install-linux
# Non-versioned artifacts from the clean Debian builder. Missing inputs fail
# the image build. Never source a personal or mounted root_part here.
PRODUCT_COPY_FILES += \
    $(WORKSTATION_PATH)/offline/root_part.zst:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/root_part.zst \
    $(WORKSTATION_PATH)/offline/root_part.zst.sha256:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/root_part.zst.sha256

# ---------------------------------------------------------------------------
# Prebuilt Debian 13 arm64 chroot artifacts (/system_ext/share/mojito-linux/)
# Populated by vendor/mojito/workstation/tools/build-linux-workstation.sh
# ---------------------------------------------------------------------------
MOJITO_LINUX_PREBUILT_DIR := $(WORKSTATION_PATH)/prebuilt
# The matched binaries are staged alongside the normal workstation so a
# Debian update or an interrupted copy can still use the original binaries.
PRODUCT_COPY_FILES += \
    $(foreach f,manifest libkwin.so.6 kwin_wayland_mojito mojito-input-mux,\
        $(WORKSTATION_PATH)/offline/kwin-pair/$(f):$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/kwin-pair/$(f))
# Older local staging directories may still contain the old Wayland interposer.
MOJITO_LINUX_PREBUILT_FILES := $(filter-out %/libMojitoDrmSyncFix.so,$(wildcard $(MOJITO_LINUX_PREBUILT_DIR)/*))
ifneq ($(MOJITO_LINUX_PREBUILT_FILES),)
PRODUCT_COPY_FILES += \
    $(foreach f,$(MOJITO_LINUX_PREBUILT_FILES),$(f):$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/$(notdir $(f)))
endif

# Always install text/config/script Debian artifacts that do not require arm64 compilation
PRODUCT_COPY_FILES += \
    $(WORKSTATION_PATH)/chroot_src/apt/mojito-fuse3.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-fuse3.sh \
    $(WORKSTATION_PATH)/chroot_src/apt/mojito-apt-dirs.py:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-apt-dirs.py \
    $(WORKSTATION_PATH)/chroot_src/apt/90mojito-directories:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/90mojito-directories \
    $(WORKSTATION_PATH)/chroot_src/kwin_hwc/Xwayland:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-xwayland-launch \
    $(WORKSTATION_PATH)/chroot_src/kwin_hwc/mojito-kwin-icd.json:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-kwin-icd.json \
    $(WORKSTATION_PATH)/chroot_src/kwin_hwc/mojito-kwin-pipewire.conf:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-kwin-pipewire.conf \
    $(WORKSTATION_PATH)/chroot_src/kwin_hwc/mojito-plasma-pipewire.conf:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-plasma-pipewire.conf \
    $(WORKSTATION_PATH)/chroot_src/dbus_bridges/battery/metadata.json:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/battery/metadata.json \
    $(WORKSTATION_PATH)/chroot_src/dbus_bridges/battery/contents/ui/main.qml:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/battery/contents/ui/main.qml \
    $(WORKSTATION_PATH)/chroot_src/dbus_bridges/mojito_dbus_bridge.py:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-dbus-bridge.py \
    $(WORKSTATION_PATH)/chroot_src/dbus_bridges/mojito-bridges.conf:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-bridges.conf \
    $(WORKSTATION_PATH)/chroot_src/dbus_bridges/50-mojito-droid.rules:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/50-mojito-droid.rules \
    $(WORKSTATION_PATH)/chroot_src/vk_drm_layer/mojito_drm.json:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito_drm.json \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-gpu:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-gpu \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/check-egl.c:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/check-egl.c \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/check-opencl.c:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/check-opencl.c \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/check-prime.c:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/check-prime.c \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/check-vidc.py:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/check-vidc.py \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-gpu-work.py:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-gpu-work.py \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/gpu_env.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/gpu_env.sh \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-chrome-egl.json:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-chrome-egl.json \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-chrome-env.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-chrome-env.sh \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-chrome-icd.json:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-chrome-icd.json \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/mojito-google-chrome:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-google-chrome \
    $(WORKSTATION_PATH)/chroot_src/chrome_gpu/google-chrome.desktop:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/google-chrome.desktop \
    $(WORKSTATION_PATH)/chroot_src/bwrap/mojito-codex:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-codex \
    $(WORKSTATION_PATH)/chroot_src/bwrap/mojito-codex-env.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-codex-env.sh \
    $(WORKSTATION_PATH)/chroot_src/darling/mojito-darling:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-darling \
    $(WORKSTATION_PATH)/chroot_src/darling/mojito-darling-env.sh:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-darling-env.sh \
    $(WORKSTATION_PATH)/chroot_src/darling/mojito-darling-launch:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/mojito-darling-launch \
    $(WORKSTATION_PATH)/chroot_src/darling/org.darlinghq.Darling.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/org.darlinghq.Darling.xml \
    $(WORKSTATION_PATH)/chroot_src/darling/org.darlinghq.Darling.AppBundle.desktop:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/org.darlinghq.Darling.AppBundle.desktop \
    $(WORKSTATION_PATH)/chroot_src/darling/org.darlinghq.Darling.MachOBinary.desktop:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/org.darlinghq.Darling.MachOBinary.desktop \
    $(WORKSTATION_PATH)/chroot_src/darling/95-mojito-macos-fonts.conf:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/95-mojito-macos-fonts.conf \
    $(WORKSTATION_PATH)/chroot_src/scaling/kitty_zoom_persist.py:$(TARGET_COPY_OUT_SYSTEM_EXT)/share/mojito-linux/kitty_zoom_persist.py

# ---------------------------------------------------------------------------
# Workstation & SurfaceFlinger 144Hz BOE 3840x2560 native properties
# (Replaces legacy 10-sheng-sf-props.sh resetprop hack with build-time props)
# ---------------------------------------------------------------------------
PRODUCT_SYSTEM_EXT_PROPERTIES += \
    persist.mojito.linux.backend=chroot \
    persist.mojito.linux.autostart=0 \
    persist.mojito.desktop.backend=wayland-hwc \
    debug.sf.use_phase_offsets_as_durations=1 \
    debug.sf.late.app.duration=13666666 \
    debug.sf.late.sf.duration=10500000 \
    debug.sf.early.app.duration=13666666 \
    debug.sf.early.sf.duration=10500000 \
    debug.sf.earlyGl.app.duration=13666666 \
    debug.sf.earlyGl.sf.duration=12000000 \
    debug.sf.late.sf.duration.90=12000000 \
    debug.sf.early.sf.duration.90=12000000 \
    debug.sf.earlyGl.sf.duration.90=13500000 \
    debug.sf.auto_latch_unsignaled=1 \
    debug.sf.disable_client_composition_cache=0 \
    debug.sf.predict_hwc_composition_strategy=0 \
    debug.sf.enable_gl_backpressure=0 \
    debug.sf.frame_rate_multiple_threshold=144 \
    ro.surface_flinger.set_touch_timer_ms=500
