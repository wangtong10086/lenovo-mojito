# SPDX-License-Identifier: Apache-2.0
# Lenovo Legion Y900 13 (TB522FU / mojito) — Pure-Native Privacy Control (Stage 3A).
#
# Opt-in makefile fragment. Include from device/lenovo/mojito/device.mk when
# TARGET_MOJITO_PRIVACY := true:
#   $(call inherit-product-if-exists, vendor/mojito/privacy/privacy.mk)

ifeq ($(TARGET_MOJITO_PRIVACY),true)

PRODUCT_SYSTEM_EXT_PROPERTIES += \
    ro.mojito.native_environment=true \
    ro.mojito.privacy.bpf_lsm=0

PRODUCT_COPY_FILES += \
    vendor/mojito/privacy/init.mojito.privacy.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.mojito.privacy.rc

endif
