#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Include from device/lenovo/mojito/BoardConfig.mk:
#   -include vendor/mojito/workstation/workstation_sepolicy.mk
#

WORKSTATION_SEPOLICY_PATH := vendor/mojito/workstation/sepolicy

SYSTEM_EXT_PUBLIC_SEPOLICY_DIRS += $(WORKSTATION_SEPOLICY_PATH)/public
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(WORKSTATION_SEPOLICY_PATH)/private
BOARD_VENDOR_SEPOLICY_DIRS += $(WORKSTATION_SEPOLICY_PATH)/vendor
