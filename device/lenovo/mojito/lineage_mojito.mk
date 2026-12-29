#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# LineageOS 24.0 (Android 17) product definition for Lenovo Legion Y900 13 (TB522FU / mojito)
#

# Inherit 64-bit-only base & Wi-Fi-only tablet product configs
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base.mk)

# Inherit mojito device configuration
$(call inherit-product, device/lenovo/mojito/device.mk)

# Inherit common LineageOS Wi-Fi-only tablet configuration
$(call inherit-product, vendor/lineage/config/common_full_tablet_wifionly.mk)

# Keep authenticated adb root available on userdebug. Public images must never
# trust the build host or inherit a development workstation's wireless listener.
PRODUCT_NOT_DEBUGGABLE_IN_USERDEBUG :=
ifneq ($(TARGET_BUILD_VARIANT),userdebug)
$(error The community build requires userdebug)
endif
ifneq ($(strip $(WITH_ADB_INSECURE)),)
$(error Insecure ADB is not allowed in this product)
endif
PRODUCT_ADB_KEYS :=
# The community build has a single OTA identity. Drop the inherited community
# recovery certificates as well as any additional OTA verification keys.
PRODUCT_EXTRA_RECOVERY_KEYS :=
PRODUCT_EXTRA_OTA_KEYS :=
PRODUCT_OTA_PUBLIC_KEYS :=
PRODUCT_SYSTEM_EXT_PROPERTIES += persist.mojito.desktop.adb_migrated=0
PRODUCT_COPY_FILES += \
    device/lenovo/mojito/configs/init.mojito.beta.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.mojito.beta.rc \
    device/lenovo/mojito/configs/mojito-host-updates.xml:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/sysconfig/mojito-host-updates.xml

ifneq ($(filter true,$(WITH_GMS)),)
$(error WITH_GMS is unavailable in this product)
endif

# Device identification
PRODUCT_NAME := lineage_mojito
PRODUCT_DEVICE := mojito
PRODUCT_BRAND := Lenovo
PRODUCT_MODEL := TB522FU
PRODUCT_MANUFACTURER := LENOVO

# Preserve the device and product names across the community upgrades.
PRODUCT_BUILD_PROP_OVERRIDES += \
    DeviceName=TB522FU \
    DeviceProduct=TB522FU_PRC \
    SystemDevice=TB522FU \
    SystemName=TB522FU_PRC
# Use sign_target_files_apks offline. The build tree never holds release keys.
