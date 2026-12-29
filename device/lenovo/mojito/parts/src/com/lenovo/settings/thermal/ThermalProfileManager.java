/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.thermal;

import android.content.Context;
import android.util.Log;

import androidx.preference.PreferenceManager;

import com.lenovo.settings.R;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * Controls SM8750P thermal-engine-v2 user-case profiles on TB522FU (mojito).
 *
 * <p>Verified in 2.5.10.076 {@code /vendor/etc/thermal_user_case.conf} and
 * {@code /vendor/bin/thermal-engine-v2}: writing a case ID to
 * {@code /sys/devices/system/cpu/cpu0/thermal/control} switches CPU/GPU/battery
 * thermal envelopes natively without root:
 * <ul>
 *   <li>{@code 0}: Balanced (cpu_0 / gpu_0 / battery_0, 42–50°C stepped)</li>
 *   <li>{@code 700}: Sustained (cpu_4 / gpu_1 / battery_3, 2.43 GHz @ 60°C, 660 MHz GPU)</li>
 *   <li>{@code 100}: Performance (cpu_1 / gpu_2 / battery_1, 60°C headroom + 660 MHz GPU)</li>
 *   <li>{@code 300}: Extreme Gaming (cpu_3 / gpu_2 / battery_3, max thermal envelope)</li>
 * </ul>
 */
public final class ThermalProfileManager {
    private static final String TAG = "ThermalProfileManager";

    public static final String PREF_THERMAL_PROFILE = "thermal_profile_case";

    public static final int CASE_BALANCED = 0;
    public static final int CASE_SUSTAINED = 700;
    public static final int CASE_PERFORMANCE = 100;
    public static final int CASE_EXTREME = 300;

    private static final int[] CYCLE_ORDER = {
        CASE_BALANCED,
        CASE_SUSTAINED,
        CASE_PERFORMANCE,
        CASE_EXTREME,
    };

    private static final String THERMAL_CONTROL_NODE =
            "/sys/devices/system/cpu/cpu0/thermal/control";

    private ThermalProfileManager() {
    }

    public static boolean isValidCase(int caseId) {
        for (int c : CYCLE_ORDER) {
            if (c == caseId) {
                return true;
            }
        }
        return false;
    }

    public static int getSavedProfile(Context context) {
        String raw = PreferenceManager.getDefaultSharedPreferences(context)
                .getString(PREF_THERMAL_PROFILE, String.valueOf(CASE_BALANCED));
        try {
            int val = Integer.parseInt(raw);
            return isValidCase(val) ? val : CASE_BALANCED;
        } catch (NumberFormatException e) {
            return CASE_BALANCED;
        }
    }

    public static int readCurrentProfile(Context context) {
        File node = new File(THERMAL_CONTROL_NODE);
        if (node.exists() && node.canRead()) {
            try {
                String raw = new String(Files.readAllBytes(node.toPath()), StandardCharsets.UTF_8)
                        .trim();
                if (raw.isEmpty()) {
                    return getSavedProfile(context);
                }
                int val = Integer.parseInt(raw);
                if (isValidCase(val)) {
                    return val;
                }
            } catch (IOException | NumberFormatException | SecurityException e) {
                Log.w(TAG, "Unable to read thermal control node; falling back to saved pref", e);
            }
        }
        return getSavedProfile(context);
    }

    public static boolean setProfile(Context context, int caseId) {
        if (!isValidCase(caseId)) {
            return false;
        }
        File node = new File(THERMAL_CONTROL_NODE);
        if (!node.exists() || !node.canWrite()) {
            Log.e(TAG, "Thermal control node unavailable: " + THERMAL_CONTROL_NODE);
            return false;
        }
        try {
            Files.write(node.toPath(), (caseId + "\n").getBytes(StandardCharsets.US_ASCII));
            PreferenceManager.getDefaultSharedPreferences(context)
                    .edit()
                    .putString(PREF_THERMAL_PROFILE, String.valueOf(caseId))
                    .apply();
            Log.i(TAG, "Applied thermal_user_case=" + caseId);
            return true;
        } catch (IOException | SecurityException e) {
            Log.e(TAG, "Failed to write thermal_user_case=" + caseId, e);
            return false;
        }
    }

    public static int cycleProfile(Context context) {
        int current = readCurrentProfile(context);
        int next = CYCLE_ORDER[0];
        for (int i = 0; i < CYCLE_ORDER.length; i++) {
            if (CYCLE_ORDER[i] == current) {
                next = CYCLE_ORDER[(i + 1) % CYCLE_ORDER.length];
                break;
            }
        }
        return setProfile(context, next) ? next : current;
    }

    public static void restoreProfile(Context context) {
        int saved = getSavedProfile(context);
        if (saved != CASE_BALANCED) {
            setProfile(context, saved);
        }
    }

    public static String getProfileLabel(Context context, int caseId) {
        switch (caseId) {
            case CASE_SUSTAINED:
                return context.getString(R.string.thermal_profile_sustained);
            case CASE_PERFORMANCE:
                return context.getString(R.string.thermal_profile_performance);
            case CASE_EXTREME:
                return context.getString(R.string.thermal_profile_extreme);
            case CASE_BALANCED:
            default:
                return context.getString(R.string.thermal_profile_balanced);
        }
    }
}
