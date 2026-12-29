# SPDX-License-Identifier: Apache-2.0
# Lenovo Legion Y900 13 (TB522FU / mojito) — Pure-Native Privacy Control SELinux (Stage 3A).
# Included from device/lenovo/mojito/BoardConfig.mk.

SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += \
    vendor/mojito/privacy/sepolicy/public

SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += \
    vendor/mojito/privacy/sepolicy/private
