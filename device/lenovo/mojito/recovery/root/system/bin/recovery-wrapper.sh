#!/system/bin/sh
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Mandatory ktz8869b backlight-bias probe wait guard for Lenovo TB522FU (mojito).
#
# Root cause (verified in oxygen-pure/YARP-TB522FU on kernel 6.6.139-android15-8-ab16023396):
# The stock ktz8869b.ko backlight-bias driver hits a NULL I2C client dereference
# (lcd_bl_bias_write_byte -> dev_warn -> __dev_printk, x28=0xc0debeef -> CrashDump loop)
# if recovery issues its first DRM crtc_commit / dsi_panel_set_backlight before the
# ktz8869b I2C client finishes binding on cold boot.
# Waiting for /sys/class/leds/ktz8869b (max 15s) + 0.3s settle eliminates the race.
#

i=0
while [ ! -d /sys/class/leds/ktz8869b ] && [ "$i" -lt 150 ]; do
    sleep 0.1
    i=$((i + 1))
done
sleep 0.3
exec /system/bin/recovery "$@"
