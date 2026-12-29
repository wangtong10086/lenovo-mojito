#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Device configuration for Lenovo Legion Y900 13 (TB522FU / mojito, SM8750P / sun)
# Pure-native LineageOS 24.0 (Android 17) tablet configuration — NO Magisk / NO LSPosed.
#

# Tablet flag (used by shared QCOM/LineageOS makefiles)
TARGET_IS_TABLET := true

# Core Android tablet hardware/software features (app_widgets, PiP, autofill, backup,
# print, device_admin, managed_users, etc. — Wi-Fi-only, no compass/cellular/GPS/NFC)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/permissions/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml

# Proprietary vendor blobs (required, generated locally)
$(call inherit-product, vendor/lenovo/mojito/mojito-vendor.mk)

# Add common definitions for Qualcomm CAF
$(call inherit-product, hardware/qcom-caf/common/common.mk)

# Virtual A/B with vendor ramdisk & generic ramdisk allowlist
$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch_with_vendor_ramdisk.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/generic_ramdisk.mk)

# Storage (project quotas + casefolding, no sdcardfs)
$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)

# Dalvik heap (16 GB RAM 4K@144Hz flagship tablet)
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.heapstartsize=16m \
    dalvik.vm.heapgrowthlimit=512m \
    dalvik.vm.heapsize=1024m \
    dalvik.vm.heaptargetutilization=0.5 \
    dalvik.vm.heapminfree=8m \
    dalvik.vm.heapmaxfree=32m

# AOT speed-profile/speed dexpreopt for core interactive UI apps
PRODUCT_DEXPREOPT_SPEED_APPS += \
    Settings \
    LenovoParts \
    Launcher3QuickStep \
    MojitoExtDisplay \
    SystemUI

# Virtualization / pKVM (VmTerminalApp base for Phase 4 native Debian workstation port)
$(call inherit-product, packages/modules/Virtualization/apex/product_packages.mk)

# DebugFS restrictions (SELinux Enforcing)
PRODUCT_SET_DEBUGFS_RESTRICTIONS := true

# Shipping API levels (verified live on TB522FU: ro.board.api_level=202404, first_api_level=36)
BOARD_SHIPPING_API_LEVEL := 202404
PRODUCT_SHIPPING_API_LEVEL := 36

# AAPT / Screen (3840x2560 landscape @ 400 dpi)
PRODUCT_AAPT_CONFIG := normal large xlarge
PRODUCT_AAPT_PREF_CONFIG := xhdpi
TARGET_SCREEN_HEIGHT := 2560
TARGET_SCREEN_WIDTH := 3840

# Dynamic partitions
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# Release config (Android 17 CP2A overrides)
PRODUCT_RELEASE_CONFIG_MAPS += $(LOCAL_PATH)/configs/release/release_config_map.textproto

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    hardware/lenovo \
    vendor/qcom/opensource/usb/etc

# A/B postinstall
AB_OTA_POSTINSTALL_CONFIG += \
    RUN_POSTINSTALL_system=true \
    POSTINSTALL_PATH_system=system/bin/otapreopt_script \
    FILESYSTEM_TYPE_system=ext4 \
    POSTINSTALL_OPTIONAL_system=true

AB_OTA_POSTINSTALL_CONFIG += \
    RUN_POSTINSTALL_vendor=true \
    POSTINSTALL_PATH_vendor=bin/checkpoint_gc \
    FILESYSTEM_TYPE_vendor=ext4 \
    POSTINSTALL_OPTIONAL_vendor=true

PRODUCT_PACKAGES += \
    checkpoint_gc \
    otapreopt_script \
    update_engine \
    update_engine_sideload \
    update_verifier

PRODUCT_PACKAGES_DEBUG += \
    update_engine_client

PRODUCT_VIRTUAL_AB_COMPRESSION_METHOD := lz4

# Audio (Qualcomm SM8750 AudioReach AIDL v2 + 6 speakers wcd939x/wsa884x/aw882xx + Dolby Atmos)
# Note: audiohalservice.qti, soundfx/*.so, card-defs.xml, usecaseKvManager.xml, and
# stock audio configs are extracted via extract/inputs.json (frozen GRF 202404 ABI).
PRODUCT_PACKAGES += \
    audio.bluetooth.default \
    audio.r_submix.default \
    audio.usb.default \
    audioadsprpcd \
    libagm_compress_plugin \
    libagm_mixer_plugin \
    libagm_pcm_plugin \
    libagmclient \
    libagmipcservice \
    libaudio_aidl_conversion_common_ndk \
    libaudio_aidl_conversion_common_ndk.vendor \
    libaudioaidlcommon.vendor \
    libaudiochargerlistener \
    libaudiohalvendorextn \
    libaudioutils_shim \
    libbatterylistener \
    libcustomva_intf \
    libfmpal \
    libhfp_pal \
    libmediautils_vendor.vendor \
    libmemunreachable.vendor \
    libpalclient \
    libpaleventnotifier \
    libpalipcservice \
    libsndcardparser \
    libsoundtriggerhal.qti \
    libtinyalsav2.vendor \
    qtiaudiohalvendorextn \
    android.hardware.audio.common-V3-ndk \
    android.hardware.audio.core-V2-ndk \
    android.hardware.audio.core-V2-ndk.vendor \
    android.hardware.audio.core.sounddose-V1-ndk.vendor \
    android.hardware.audio.core.sounddose-V2-ndk.vendor \
    android.hardware.audio.effect-V2-ndk.vendor \
    android.hardware.bluetooth.audio-V4-ndk \
    android.media.audio.common.types-V3-ndk.vendor \
    android.media.audio.common.types-V4-ndk.vendor \
    libalsautilsv2.vendor

# Share the V4 provider between GRF offload and software entry points.
# Keep the audio.core Bluetooth module on the matching QTI session.
PRODUCT_PACKAGES += libmojito_btaudio

AUDIO_HAL_DIR := hardware/qcom-caf/sm8750/audio/primary-hal

PRODUCT_COPY_FILES += \
    vendor/lenovo/mojito/proprietary/vendor/etc/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    vendor/lenovo/mojito/proprietary/vendor/etc/audio/sku_sun/audio_effects_config.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_sun/audio_effects_config.xml \
    $(AUDIO_HAL_DIR)/configs/sun/vendor_audio_interfaces.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/vendor_audio_interfaces.xml \
    $(AUDIO_HAL_DIR)/configs/common/codec2/media_codecs_c2_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2_audio.xml \
    $(AUDIO_HAL_DIR)/configs/common/codec2/service/1.0/c2audio.vendor.base-arm64.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/c2audio.vendor.base-arm64.policy \
    $(AUDIO_HAL_DIR)/configs/common/codec2/service/1.0/c2audio.vendor.ext-arm64.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/c2audio.vendor.ext-arm64.policy \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration.xml \
    frameworks/native/data/etc/android.hardware.audio.low_latency.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.low_latency.xml \
    frameworks/native/data/etc/android.hardware.audio.pro.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.pro.xml \
    frameworks/native/data/etc/android.software.midi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.midi.xml

# Keep software Codec2 component store on AIDL alongside vendor Dolby/QTI AIDL Codec2 services
PRODUCT_VENDOR_PROPERTIES += \
    media.c2.hal.selection=aidl

# Dolby Atmos permissions (daxService.apk extracted from 2.5.10.076 stock-fs)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/permissions/privapp-permissions-com.dolby.daxservice.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/permissions/privapp-permissions-com.dolby.daxservice.xml

# Biometrics: ArcSoft Face Unlock AIDL v4 (NO fingerprint hardware on TB522FU)
PRODUCT_PACKAGES += \
    android.hardware.biometrics.face-V4-ndk.vendor

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.biometrics.face.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.biometrics.face.xml

# Bluetooth (BT 6.0 / LE Audio + BLE BAS client 0x180F for Tab Pen Pro 2 battery)
PRODUCT_PACKAGES += \
    lib_bt_bundle \
    lib_bt_aptx \
    lib_bt_ble

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml
# Note: 2.5.10.076 stock vendor uses AIDL LE Audio JSON/BFBS under vendor/etc/aidl/le_audio/ (extracted via extract/inputs.json).

# Boot control & Fastbootd
PRODUCT_PACKAGES += \
    android.hardware.boot-service.qti \
    android.hardware.boot-service.qti.recovery \
    android.hardware.fastboot-service.example_recovery \
    fastbootd

# Camera (4x LEVEL_3 QTI CamX AIDL v2: Back 13MP + 2MP macro, Front 8MP + 0.34MP AON)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.concurrent.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.concurrent.xml \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    frameworks/native/data/etc/android.hardware.camera.full.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.full.xml \
    frameworks/native/data/etc/android.hardware.camera.raw.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.raw.xml

# Display & Graphics (Adreno 830 / BOE NT36536E 144Hz / Dolby Vision / DP Alt Mode)
# Note: libgralloc.qti.so, vendor.qti.hardware.display.snapalloc-impl.so, and snapalloc
# *_alignments.json are extracted via extract/inputs.json.
DISPLAY_HAL_DIR := hardware/qcom-caf/sm8750/display

PRODUCT_PACKAGES += \
    android.hardware.graphics.composer3-V4-ndk.vendor \
    android.hardware.graphics.mapper@4.0-impl-qti-display \
    init.qti.display_boot.rc \
    init.qti.display_boot.sh \
    libfilefinder \
    mapper.qti \
    vendor.qti.hardware.display.allocator-service \
    vendor.qti.hardware.display.allocator@4.0.vendor \
    vendor.qti.hardware.display.composer-service.rc \
    vendor.qti.hardware.display.config-V12-ndk.vendor \
    vendor.qti.hardware.display.demura-service

PRODUCT_COPY_FILES += \
    $(DISPLAY_HAL_DIR)/core/config/snapdragon_color_libs_config.xml:$(TARGET_COPY_OUT_VENDOR)/etc/snapdragon_color_libs_config.xml \
    $(LOCAL_PATH)/configs/display/display_id_4630947039571902850.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_id_4630947039571902850.xml \
    $(LOCAL_PATH)/configs/display/display_id_4630947077023927187.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/displayconfig/display_id_4630947077023927187.xml \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.compute-0.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level-1.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version-1_1.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version-1_3.xml \
    frameworks/native/data/etc/android.software.opengles.deqp.level-2024-03-01.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.opengles.deqp.level.xml \
    frameworks/native/data/etc/android.software.vulkan.deqp.level-2024-03-01.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.vulkan.deqp.level.xml

# DRM (Widevine L1 vendor APEX + ClearKey)
PRODUCT_PACKAGES += \
    android.hardware.drm-V1-ndk.vendor \
    android.hardware.drm-service.clearkey

# Health & QSPA (vendor.qti.hardware.memtrack-service extracted via extract/inputs.json)
PRODUCT_PACKAGES += \
    android.hardware.health-service.qti \
    android.hardware.health-service.qti_recovery \
    qspa_vendor.rc \
    vendor.qti.qspa-service

# Input: Pogo Keyboard & Touchpad (17EF:62DA) and Tab Pen Pro 2 (17EF:622E)
# Also stage Vendor_17ef_Product_62da.idc in system_ext/usr/idc/ (higher search
# precedence than vendor/usr/idc/ in InputDevice.cpp) so system+system_ext-only
# updates apply IDC changes without reflashing stock-GRF vendor_a.
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/keylayout/Vendor_17ef_Product_62da.idc:$(TARGET_COPY_OUT_SYSTEM_EXT)/usr/idc/Vendor_17ef_Product_62da.idc \
    $(LOCAL_PATH)/configs/keylayout/Vendor_17ef_Product_62da.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Vendor_17ef_Product_62da.idc \
    $(LOCAL_PATH)/configs/keylayout/Vendor_17ef_Product_62da.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_17ef_Product_62da.kl \
    $(LOCAL_PATH)/configs/keylayout/Vendor_17ef_Product_622e.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_17ef_Product_622e.kl

# Security: KeyMint v3 StrongBox SPU + Weaver v2 + Verified Boot
PRODUCT_PACKAGES += \
    android.hardware.hardware_keystore_V3.xml \
    android.hardware.security.sharedsecret-V2-ndk.vendor

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/permissions/android.hardware.strongbox_keystore.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.strongbox_keystore.xml \
    frameworks/native/data/etc/android.hardware.keystore.app_attest_key.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.keystore.app_attest_key.xml \
    frameworks/native/data/etc/android.software.device_id_attestation.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.device_id_attestation.xml \
    frameworks/native/data/etc/android.software.verified_boot.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.verified_boot.xml

# Overlays (tablet 3840x2560, 144Hz, 13dp corners, Face Unlock v4, 2.5.10.076 brightness & power profile)
PRODUCT_PACKAGES += \
    MojitoFrameworkOverlay \
    MojitoLineageSDKOverlay \
    MojitoSettingsOverlay \
    MojitoSystemUIOverlay

# Power & Thermal
$(call add_soong_config_namespace,qtipower)
$(call add_soong_config_var_value,qtipower,tap_to_wake_node,/proc/gesture_mode)
$(call soong_config_set_bool,qtipower,interaction_boost,true)

PRODUCT_PACKAGES += \
    android.hardware.power-service-qti \
    android.hardware.thermal-service.qti

PRODUCT_COPY_FILES += \
    vendor/qcom/opensource/power/config/sun/powerhint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/powerhint.xml

# Recovery (mandatory ktz8869b 15s wait wrapper + /init.recovery.qcom.rc at ramdisk root)
PRODUCT_PACKAGES += \
    recovery-wrapper.sh.recovery

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/recovery/root/init.recovery.qcom.rc:$(TARGET_COPY_OUT_RECOVERY)/root/init.recovery.qcom.rc

# First-stage mount fstab inside vendor_boot (vendor_ramdisk00/first_stage_ramdisk/fstab.qcom)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/fstab.qcom:$(TARGET_COPY_OUT_VENDOR_RAMDISK)/first_stage_ramdisk/fstab.qcom

# Rootdir, Mountpoints & Firmware Symlinks
PRODUCT_PACKAGES += \
    fstab.qcom \
    fstab.zram \
    init.target.rc \
    ueventd.qcom.rc \
    vendor_firmware_mnt_mountpoint \
    vendor_dsp_mountpoint \
    vendor_bt_firmware_mountpoint \
    firmware_WCNSS_qcom_cfg.ini_symlink \
    firmware_wlan_mac.bin_symlink \
    firmware_wlanmdsp.otaupdate_symlink \
    vndservicemanager

# Sensors (QTI MultiHAL AIDL v2: LSM6DSO IMU, STK6B9X ALS, ADS610X SAR, OCH1909 Hall, OG0VE AON)
PRODUCT_PACKAGES += \
    android.hardware.sensors-service.multihal

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.dynamic.head_tracker.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.dynamic.head_tracker.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepcounter.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepcounter.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepdetector.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepdetector.xml

# USB (USB 3.2 Gen 1 + DP Alt Mode ps5169 + host/accessory)
PRODUCT_PACKAGES += \
    android.hardware.usb-service.qti \
    android.hardware.usb.gadget-service.qti \
    init.qcom.usb.rc \
    init.qcom.usb.sh \
    usb_compositions.conf

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml

# Wi-Fi (Qualcomm Peach v2 Wi-Fi 7 MLO — NO cellular/GNSS/NFC on TB522FU)
PRODUCT_PACKAGES += \
    android.hardware.wifi-service \
    hostapd \
    hostapd_cli \
    libpasn \
    libwifi-hal \
    libwifi-hal-ctrl \
    libwifi-hal-qcom \
    libwpa_client \
    wpa_cli \
    wpa_supplicant \
    wpa_supplicant.conf

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.wifi.aware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.aware.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.hardware.wifi.passpoint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.passpoint.xml \
    frameworks/native/data/etc/android.hardware.wifi.rtt.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.rtt.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.software.ipsec_tunnels.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.ipsec_tunnels.xml

# Wi-Fi Display (libwfdaac_vendor.so & WFD stack extracted via extract/inputs.json)

# Phase 4 P0 Peripherals Parity (pure-native, zero Magisk/root, SELinux Enforcing)
PRODUCT_PACKAGES += \
    LenovoParts \
    folio-daemon \
    vendor.lineage.touch-service.mojito

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/permissions/privapp-permissions-com.lenovo.settings.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/permissions/privapp-permissions-com.lenovo.settings.xml \
    $(LOCAL_PATH)/configs/permissions/privapp-permissions-lenovo-stock.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/permissions/privapp-permissions-lenovo-stock.xml

# Platform privacy controls
TARGET_MOJITO_PRIVACY := true
$(call inherit-product-if-exists, vendor/mojito/privacy/privacy.mk)

# Phase 6 Pure-Native Zero-Magisk Linux Workstation & External Display
$(call inherit-product-if-exists, vendor/mojito/workstation/workstation.mk)
