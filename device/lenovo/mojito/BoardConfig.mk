#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Board configuration for Lenovo Legion Y900 13 / Yoga Tab Plus Gen 2
# Model: TB522FU | Codename: mojito | SoC: Qualcomm SM8750P (sun)
# Target ROM: LineageOS 24.0 (Android 17 / android-17.0.0_r1 / CP2A)
# Stock Base: TB522FU_CN_OPEN_USER_Q32800.1_A17_ZUXOS_2.5.10.076_ST_261103
#             (A17 system + A15 GRF 202404 vendor + GKI 6.6.139-android15-8)
#

DEVICE_PATH := device/lenovo/mojito
KERNEL_PATH := device/lenovo/mojito-kernel

# Architecture (64-bit only; live abilist32 is empty)
TARGET_ARCH := arm64
TARGET_ARCH_VARIANT := armv8-a-branchprot
TARGET_CPU_ABI := arm64-v8a
TARGET_CPU_VARIANT := generic
TARGET_CPU_VARIANT_RUNTIME := oryon

# A/B Virtual A/B
AB_OTA_UPDATER := true

# Keep standalone module builds out of the OS images, including target-files.
BOARD_TARGET_FILES_USE_PARTITION_LISTS := true

AB_OTA_PARTITIONS += \
    boot \
    dtbo \
    init_boot \
    odm \
    product \
    recovery \
    system \
    system_dlkm \
    system_ext \
    vbmeta \
    vbmeta_system \
    vendor \
    vendor_boot \
    vendor_dlkm

TARGET_OTA_ASSERT_DEVICE := TB522FU

# Audio (Qualcomm AudioReach AIDL v2 + QTI PAL)
AUDIO_FEATURE_ENABLED_DLKM := true
AUDIO_FEATURE_ENABLED_EXTENDED_COMPRESS_FORMAT := true
AUDIO_FEATURE_ENABLED_GKI := true
AUDIO_FEATURE_ENABLED_INSTANCE_ID := true
AUDIO_FEATURE_ENABLED_MCS := true
AUDIO_FEATURE_ENABLED_SVA_MULTI_STAGE := true
BOARD_SUPPORTS_OPENSOURCE_STHAL := true
BOARD_SUPPORTS_SOUND_TRIGGER := true
BOARD_USES_ALSA_AUDIO := true
TARGET_PROVIDES_AUDIO_HAL := true
TARGET_PROVIDES_LIBAR_PAL := true

# Bootloader / Platform
TARGET_BOOTLOADER_BOARD_NAME := sun
TARGET_NO_BOOTLOADER := true
TARGET_USES_UEFI := true
BOARD_USES_QCOM_HARDWARE := true
TARGET_BOARD_PLATFORM := sun

# Display (BOE NT36536E 2560x3840 physical / 3840x2560 ORIENTATION_270 @ 144Hz)
TARGET_SCREEN_DENSITY := 400
TARGET_USES_VULKAN := true
$(call soong_config_set_bool,qtidisplay,prebuilt_composer,true)

# Filesystem & Metadata
BOARD_USES_METADATA_PARTITION := true
TARGET_FS_CONFIG_GEN := $(DEVICE_PATH)/configs/config.fs
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_USE_F2FS := true

# Boot & Init Boot (Header v4, LZ4 ramdisk, 4K kernel page size)
BOARD_BOOT_HEADER_VERSION := 4
BOARD_INIT_BOOT_HEADER_VERSION := 4
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_MKBOOTIMG_INIT_ARGS += --header_version $(BOARD_INIT_BOOT_HEADER_VERSION)
BOARD_RAMDISK_USE_LZ4 := true
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_PAGESIZE := 4096
BOARD_KERNEL_IMAGE_NAME := Image
BOARD_USES_GENERIC_KERNEL_IMAGE := true

# Exact stock vendor_boot cmdline & bootconfig verified from 2.5.10.076 MANIFEST.md
BOARD_KERNEL_CMDLINE := \
    video=vfb:640x400,bpp=32,memsize=3072000 \
    nosoftlockup \
    console=ttynull \
    qcom_geni_serial.con_enabled=0

BOARD_BOOTCONFIG := \
    androidboot.hardware=qcom \
    androidboot.memcg=1 \
    androidboot.usbcontroller=a600000.dwc3 \
    androidboot.load_modules_parallel=true \
    androidboot.hypervisor.protected_vm.supported=true \
    androidboot.vendor.qspa=true \
    androidboot.serialconsole=0

# July r5 GKI with PID namespaces for the workstation's SUID browser sandbox.
# Retain Lenovo's DTs, signed GKI modules and vendor modules. See the adjacent
# mojito-kernel/tools build and ABI checks. Keep the original GKI for recovery.
TARGET_KERNEL_VERSION := 6.6
TARGET_FORCE_PREBUILT_KERNEL := true
ifeq ($(TARGET_FORCE_PREBUILT_KERNEL),true)
ifeq ($(MOJITO_USE_STOCK_GKI),true)
TARGET_PREBUILT_KERNEL := $(KERNEL_PATH)/Image
else
TARGET_PREBUILT_KERNEL := $(KERNEL_PATH)/Image-pidns
endif
TARGET_PREBUILT_KERNEL_HEADERS := $(KERNEL_PATH)/kernel-uapi-headers.tar.gz
BOARD_PREBUILT_DTBIMAGE_DIR := $(KERNEL_PATH)/dtbs
BOARD_PREBUILT_DTBOIMAGE := $(KERNEL_PATH)/dtbo.img
BOARD_INCLUDE_DTB_IN_BOOTIMG := true

BOARD_VENDOR_RAMDISK_KERNEL_MODULES := $(wildcard $(KERNEL_PATH)/vendor_ramdisk/*.ko)
BOARD_VENDOR_RAMDISK_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/vendor_ramdisk/modules.load))
BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/vendor_ramdisk/modules.load.recovery))
BOARD_VENDOR_RAMDISK_KERNEL_MODULES_BLOCKLIST_FILE := $(KERNEL_PATH)/vendor_ramdisk/modules.blocklist

BOARD_VENDOR_KERNEL_MODULES := $(wildcard $(KERNEL_PATH)/vendor_dlkm/*.ko)
BOARD_VENDOR_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/vendor_dlkm/modules.load))
BOARD_VENDOR_KERNEL_MODULES_BLOCKLIST_FILE := $(KERNEL_PATH)/vendor_dlkm/modules.blocklist

BOARD_SYSTEM_KERNEL_MODULES := $(wildcard $(KERNEL_PATH)/system_dlkm/*.ko)
BOARD_SYSTEM_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/system_dlkm/modules.load))
endif

# Partitions (exact verified sizes from live TB522FU lpdump & 2.5.10.076 QFIL MANIFEST.md)
BOARD_PRODUCTIMAGE_MINIMAL_PARTITION_RESERVED_SIZE := false
-include vendor/lineage/config/BoardConfigReservedSize.mk

BOARD_FLASH_BLOCK_SIZE := 262144 # (BOARD_KERNEL_PAGESIZE * 64)
BOARD_BOOTIMAGE_PARTITION_SIZE := 100663296        # 96 MiB
BOARD_INIT_BOOT_IMAGE_PARTITION_SIZE := 8388608    # 8 MiB
BOARD_VENDOR_BOOTIMAGE_PARTITION_SIZE := 100663296 # 96 MiB
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 104857600    # 100 MiB (0x6400000, exact size required)
BOARD_DTBOIMG_PARTITION_SIZE := 33554432           # 32 MiB (LUN4 slot is 50 MiB)
BOARD_PVMFWIMAGE_PARTITION_SIZE := 1048576         # 1 MiB

BOARD_SUPER_PARTITION_SIZE := 24696061952          # 24.70 GB / 23.00 GiB (/dev/block/sda9)
BOARD_SUPER_PARTITION_GROUPS := qti_dynamic_partitions
BOARD_QTI_DYNAMIC_PARTITIONS_PARTITION_LIST := \
    odm \
    product \
    system \
    system_dlkm \
    system_ext \
    vendor \
    vendor_dlkm
BOARD_QTI_DYNAMIC_PARTITIONS_SIZE := 24691867648   # super - 4 MiB

BOARD_PARTITION_LIST := $(call to-upper, $(BOARD_QTI_DYNAMIC_PARTITIONS_PARTITION_LIST))
$(foreach p, $(BOARD_PARTITION_LIST), $(eval BOARD_$(p)IMAGE_FILE_SYSTEM_TYPE := ext4))
$(foreach p, $(BOARD_PARTITION_LIST), $(eval TARGET_COPY_OUT_$(p) := $(call to-lower, $(p))))

# Stock mount point for Lenovo dataext partition (verified in live fstab.qcom)
BOARD_ROOT_EXTRA_FOLDERS += dataext

# Properties
TARGET_ODM_PROP += $(DEVICE_PATH)/configs/properties/odm.prop
TARGET_PRODUCT_PROP += $(DEVICE_PATH)/configs/properties/product.prop
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/configs/properties/system.prop
TARGET_SYSTEM_EXT_PROP += $(DEVICE_PATH)/configs/properties/system_ext.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/configs/properties/vendor.prop

# Recovery (ramdisk-only kernel_size=0, QTI DRM, mandatory ktz8869b probe wait guard)
BOARD_EXCLUDE_KERNEL_FROM_RECOVERY_IMAGE := true
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888
TARGET_RECOVERY_USES_QTI_DRM := true
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.qcom

# Forward TARGET_RECOVERY_USES_QTI_DRM into Soong recovery namespace (per elden-cnb)
SOONG_CONFIG_NAMESPACES += recovery
SOONG_CONFIG_recovery += target_recovery_uses_qti_drm
SOONG_CONFIG_recovery_target_recovery_uses_qti_drm := $(TARGET_RECOVERY_USES_QTI_DRM)
SOONG_CONFIG_TYPE_recovery_target_recovery_uses_qti_drm := bool

# Security & GRF Shipping API (A15 GRF vendor frozen at 202404 / 2025-06-05)
BOARD_SHIPPING_API_LEVEL := 202404
BOOT_SECURITY_PATCH := 2025-06-05
VENDOR_SECURITY_PATCH := 2025-06-05

# SELinux (Enforcing; SM8750 CAF vendor policy + mojito extensions + 202404 compat)
include device/qcom/sepolicy_vndr/SEPolicy.mk
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/public
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/private
-include vendor/mojito/privacy/BoardConfigPrivacy.mk
-include vendor/mojito/workstation/workstation_sepolicy.mk

# Verified Boot (AVB 1.4 topology verified against 2.5.10.076 avbtool info_image)
# Stock split:
#   - vbmeta        : verifies A15 GRF half (vendor, vendor_dlkm, odm, system_dlkm,
#                     dataext, dtbo, vendor_boot) and chains boot (loc 3),
#                     recovery (loc 1), and vbmeta_system (loc 2).
#   - vbmeta_system : verifies A17 half (system, system_ext, product, init_boot, pvmfw).
# Preserve full verification and the stock rollback locations.
BOARD_AVB_ENABLE := true
BOARD_MOVE_GSI_AVB_KEYS_TO_VENDOR_BOOT := true

BOARD_AVB_BOOT_ALGORITHM := SHA256_RSA4096
BOARD_AVB_BOOT_KEY_PATH := external/avb/test/data/testkey_rsa4096.pem
BOARD_AVB_BOOT_ROLLBACK_INDEX := $(PLATFORM_SECURITY_PATCH_TIMESTAMP)
BOARD_AVB_BOOT_ROLLBACK_INDEX_LOCATION := 3

BOARD_AVB_RECOVERY_ALGORITHM := SHA256_RSA4096
BOARD_AVB_RECOVERY_KEY_PATH := external/avb/test/data/testkey_rsa4096.pem
BOARD_AVB_RECOVERY_ROLLBACK_INDEX := $(PLATFORM_SECURITY_PATCH_TIMESTAMP)
BOARD_AVB_RECOVERY_ROLLBACK_INDEX_LOCATION := 1

BOARD_AVB_VBMETA_SYSTEM := system system_ext product
# Match the TB522FU A17 chain. The PC signer includes the verified OEM
# pvmfw descriptor without rebuilding or flashing the firmware partition.
BOARD_AVB_VBMETA_SYSTEM += init_boot
BOARD_AVB_VBMETA_SYSTEM_ALGORITHM := SHA256_RSA4096
BOARD_AVB_VBMETA_SYSTEM_KEY_PATH := external/avb/test/data/testkey_rsa4096.pem
BOARD_AVB_VBMETA_SYSTEM_ROLLBACK_INDEX := $(PLATFORM_SECURITY_PATCH_TIMESTAMP)
BOARD_AVB_VBMETA_SYSTEM_ROLLBACK_INDEX_LOCATION := 2

# VINTF (SKU sun, target-level=202404)
DEVICE_MANIFEST_SKUS := sun
DEVICE_MANIFEST_SUN_FILES := \
    $(DEVICE_PATH)/configs/vintf/manifest_sun.xml \
    hardware/qcom-caf/sm8750/audio/primary-hal/hal/default/manifest_audiocorehal_default.xml \
    hardware/qcom-caf/sm8750/audio/primary-hal/hal/effects/audioeffectservice_qti.xml \
    $(wildcard vendor/lenovo/mojito/proprietary/vendor/etc/vintf/manifest/vendor.qti.hardware.display.composer-service3_v3.xml)

DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE := \
    $(DEVICE_PATH)/configs/vintf/compatibility_matrix.device.xml \
    $(DEVICE_PATH)/configs/vintf/compatibility_matrix.lenovo.xml \
    hardware/qcom-caf/common/vendor_framework_compatibility_matrix.xml

DEVICE_MATRIX_FILE := \
    hardware/qcom-caf/common/compatibility_matrix_aidl.xml

# Wi-Fi (Qualcomm Peach v2 / qca_cld3_peach_v2.ko / Wi-Fi 7 MLO)
BOARD_WLAN_DEVICE := qcwcn
BOARD_HOSTAPD_DRIVER := NL80211
BOARD_HOSTAPD_PRIVATE_LIB := lib_driver_cmd_$(BOARD_WLAN_DEVICE)
BOARD_WPA_SUPPLICANT_DRIVER := $(BOARD_HOSTAPD_DRIVER)
BOARD_WPA_SUPPLICANT_PRIVATE_LIB := $(BOARD_HOSTAPD_PRIVATE_LIB)
BOARD_WPA_SUPPLICANT_PRIVATE_LIB_EVENT := "ON"
WIFI_DRIVER_DEFAULT := qca_cld3
WIFI_DRIVER_STATE_CTRL_PARAM := "/dev/wlan"
WIFI_DRIVER_STATE_OFF := "OFF"
WIFI_DRIVER_STATE_ON := "ON"
WIFI_FEATURE_HOSTAPD_11AX := true
WIFI_HIDL_FEATURE_AWARE := true
WIFI_HIDL_FEATURE_DUAL_INTERFACE := true
WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true
WPA_SUPPLICANT_VERSION := VER_0_8_X

# Vendor BoardConfig from extract/build. The CN binaries come from the local factory input.
-include vendor/lenovo/mojito/BoardConfigVendor.mk
