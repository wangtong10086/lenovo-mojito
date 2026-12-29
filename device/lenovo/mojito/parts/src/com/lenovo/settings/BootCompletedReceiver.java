/*
 * SPDX-FileCopyrightText: 2024 Paranoid Android
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.UserHandle;
import android.util.Log;

import com.lenovo.settings.battery.BypassChargingManager;
import com.lenovo.settings.lightring.Aw22xxxController;
import com.lenovo.settings.peripheral.KeyboardController;
import com.lenovo.settings.peripheral.PenUtilsService;
import com.lenovo.settings.thermal.ThermalProfileManager;

public class BootCompletedReceiver extends BroadcastReceiver {

    private static final String TAG = "LenovoParts";

    @Override
    public void onReceive(final Context context, Intent intent) {
        if (intent == null || intent.getAction() == null) {
            return;
        }
        final String action = intent.getAction();
        Log.i(TAG, "Received intent: " + action);

        if (Intent.ACTION_LOCKED_BOOT_COMPLETED.equals(action)
                || Intent.ACTION_BOOT_COMPLETED.equals(action)) {
            onBootCompleted(context);
        }
    }

    private static void onBootCompleted(Context context) {
        // 1. Start Stylus & Novatek digitizer service (/proc/support_pen + /proc/pen_wakeup_switch)
        context.startServiceAsUser(new Intent(context, PenUtilsService.class), UserHandle.CURRENT);

        // 2. Restore battery bypass charging / start Smart Charge Limit service if configured
        BypassChargingManager.restoreState(context);

        // 3. Restore SM8750P thermal-engine profile (/sys/devices/system/cpu/cpu0/thermal/control)
        ThermalProfileManager.restoreProfile(context);

        // 4. Restore Rear AW22xxx RGB lightring state (direct sysfs, zero root)
        Aw22xxxController.restoreFromPrefs(context);

        // 5. Restore Pogo Keyboard backlight / Fn-Lock / touchpad / mute LED state
        KeyboardController.restoreAll(context);
    }
}
