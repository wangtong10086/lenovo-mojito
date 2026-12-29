/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.widget.Toast;

import com.lenovo.settings.R;
import com.lenovo.settings.lightring.Aw22xxxController;
import com.lenovo.settings.thermal.ThermalProfileManager;

/**
 * Receives internal explicit broadcasts from {@link PenKeyHandler} (running inside
 * {@code system_server}) and performs hardware toggles inside {@code LenovoParts}
 * ({@code system_app}).
 */
public class PeripheralActionReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || intent.getAction() == null) {
            return;
        }
        switch (intent.getAction()) {
            case PenButtonActions.ACTION_CYCLE_THERMAL_PROFILE: {
                int next = ThermalProfileManager.cycleProfile(context);
                String label = ThermalProfileManager.getProfileLabel(context, next);
                Toast.makeText(context,
                        context.getString(R.string.thermal_profile_toast, label),
                        Toast.LENGTH_SHORT).show();
                break;
            }
            case PenButtonActions.ACTION_TOGGLE_TOUCHPAD: {
                boolean enabled = KeyboardController.toggleTouchpad(context);
                Toast.makeText(context,
                        enabled ? R.string.keyboard_touchpad_enabled_toast
                                : R.string.keyboard_touchpad_disabled_toast,
                        Toast.LENGTH_SHORT).show();
                break;
            }
            case PenButtonActions.ACTION_TOGGLE_FN_LOCK: {
                boolean enabled = KeyboardController.toggleFnLock(context);
                Toast.makeText(context,
                        enabled ? R.string.keyboard_fnlock_enabled_toast
                                : R.string.keyboard_fnlock_disabled_toast,
                        Toast.LENGTH_SHORT).show();
                break;
            }
            case PenButtonActions.ACTION_CYCLE_KB_BACKLIGHT: {
                int level = KeyboardController.cycleBacklightLevel(context);
                String[] labels = context.getResources().getStringArray(
                        R.array.keyboard_backlight_entries);
                String label = (level >= 0 && level < labels.length)
                        ? labels[level] : Integer.toString(level);
                Toast.makeText(context,
                        context.getString(R.string.keyboard_backlight_toast, label),
                        Toast.LENGTH_SHORT).show();
                break;
            }
            case PenButtonActions.ACTION_TOGGLE_LIGHTRING: {
                Aw22xxxController.toggle(context);
                break;
            }
            default:
                break;
        }
    }
}
