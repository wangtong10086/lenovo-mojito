/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.battery;

import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.os.BatteryManager;
import android.os.UserHandle;
import android.util.Log;

import androidx.preference.PreferenceManager;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.SeekableByteChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardOpenOption;

/** System charging policy for the TB522FU. All calls run on the LenovoParts main thread. */
public final class BypassChargingManager {
    private static final String TAG = "BypassChargingManager";
    private static final String PREF_MANUAL_BYPASS = "bypass_charging_manual";
    static final String PREF_CHARGE_LIMIT = "charge_limit_threshold";
    static final String PREF_OWNER = "charging_pause_owner";

    // Same control and polarity as IBattery v5 setBatteryChargeDisabled. Maintenance
    // mode does not stop charging on this board. USB input must stay enabled.
    private static final Path CHARGING =
            Paths.get("/sys/class/power_supply/battery/charging_enable");
    private static final ChargingPolicy.Switch CONTROL = new ChargingPolicy.Switch() {
        @Override
        public boolean paused() throws IOException {
            String raw = new String(Files.readAllBytes(CHARGING), StandardCharsets.US_ASCII).trim();
            if ("1".equals(raw)) return false;
            if ("0".equals(raw)) return true;
            throw new IOException("Unexpected charging_enable state");
        }

        @Override
        public void pause(boolean pause) throws IOException {
            try (SeekableByteChannel channel =
                    Files.newByteChannel(CHARGING, StandardOpenOption.WRITE)) {
                if (channel.write(ByteBuffer.wrap(new byte[] {(byte) (pause ? '0' : '1')})) != 1) {
                    throw new IOException("Short charging_enable write");
                }
            }
        }
    };

    private BypassChargingManager() {}

    private static SharedPreferences prefs(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context);
    }

    static boolean isPolicyKey(String key) {
        return PREF_OWNER.equals(key) || PREF_MANUAL_BYPASS.equals(key)
                || PREF_CHARGE_LIMIT.equals(key);
    }

    static boolean manual(Context context) {
        return prefs(context).getBoolean(PREF_MANUAL_BYPASS, false);
    }

    static int limit(Context context) {
        try {
            int limit = Integer.parseInt(prefs(context).getString(PREF_CHARGE_LIMIT, "0"));
            return ChargingPolicy.validLimit(limit) ? limit : 0;
        } catch (NumberFormatException ignored) {
            return 0;
        }
    }

    static int owner(Context context) {
        return prefs(context).getInt(PREF_OWNER, ChargingPolicy.NONE);
    }

    static boolean needsService(Context context) {
        return manual(context) || limit(context) != 0 || owner(context) != ChargingPolicy.NONE;
    }

    private static Intent battery(Context context) {
        return context.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
    }

    static boolean update(Context context, boolean manual, int limit, Intent snapshot) {
        if (snapshot == null) return false;
        int previous = owner(context);
        try {
            int target = ChargingPolicy.target(manual, limit, previous,
                    snapshot.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1),
                    snapshot.getIntExtra(BatteryManager.EXTRA_LEVEL, -1),
                    snapshot.getIntExtra(BatteryManager.EXTRA_SCALE, -1));
            ChargingPolicy.transition(CONTROL, previous, target);
            if (target != previous || manual != manual(context) || limit != limit(context)) {
                prefs(context).edit()
                        .putInt(PREF_OWNER, target)
                        .putBoolean(PREF_MANUAL_BYPASS, manual)
                        .putString(PREF_CHARGE_LIMIT, Integer.toString(limit))
                        .apply();
            }
            return true;
        } catch (IOException | SecurityException | IllegalArgumentException error) {
            Log.e(TAG, "Could not apply charge policy", error);
            return false;
        }
    }

    static boolean configure(Context context, boolean manual, int limit) {
        // Use the proposed value before starting the service. Preference callbacks
        // run before AndroidX persists the change.
        if (!update(context, manual, limit, battery(context))) return false;
        Intent service = new Intent(context, BypassChargingService.class);
        if (needsService(context)) {
            context.startServiceAsUser(service, UserHandle.CURRENT);
        } else {
            context.stopServiceAsUser(service, UserHandle.CURRENT);
        }
        return true;
    }

    static void releaseForShutdown(Context context) {
        int current = owner(context);
        if (current == ChargingPolicy.NONE) return;
        try {
            ChargingPolicy.transition(CONTROL, current, ChargingPolicy.NONE);
            // Keep the requested settings for the next boot, but do not block offline charging.
            prefs(context).edit().remove(PREF_OWNER).apply();
        } catch (IOException | SecurityException error) {
            Log.e(TAG, "Could not release charge pause on shutdown", error);
        }
    }

    public static void restoreState(Context context) {
        if (needsService(context)) {
            context.startServiceAsUser(new Intent(context, BypassChargingService.class),
                    UserHandle.CURRENT);
        }
    }
}
