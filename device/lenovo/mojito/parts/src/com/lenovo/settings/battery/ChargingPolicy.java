/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.battery;

import java.io.IOException;

/** Own only pauses requested here. Positive owners are the active smart limit. */
final class ChargingPolicy {
    static final int NONE = 0;
    static final int MANUAL = -1;
    private static final int HYSTERESIS = 3;

    private ChargingPolicy() {}

    static boolean validLimit(int limit) {
        return limit == 0 || limit == 80 || limit == 85 || limit == 90;
    }

    static int target(boolean manual, int limit, int owner, int plugged, int level, int scale) {
        if (!validLimit(limit) || plugged < 0) {
            throw new IllegalArgumentException("Invalid charge policy or power source");
        }
        if (plugged == 0) return NONE;
        if (limit != 0) {
            if (scale <= 0 || level < 0 || level > scale) {
                throw new IllegalArgumentException("Missing battery level");
            }
            // Keep the automatic hold across service restarts and manual toggles.
            long scaled = 100L * level;
            if (scaled >= (long) limit * scale ||
                    (owner == limit && scaled > (long) (limit - HYSTERESIS) * scale)) {
                return limit;
            }
        }
        return manual ? MANUAL : NONE;
    }

    interface Switch {
        boolean paused() throws IOException;
        void pause(boolean pause) throws IOException;
    }

    static void transition(Switch control, int owner, int target) throws IOException {
        if (owner == NONE && target == NONE) return;
        boolean paused = control.paused();
        if (owner == NONE && paused) {
            // Another power policy already holds the charger. Do not claim or release it.
            throw new IOException("Charging is already paused outside LenovoParts");
        }
        boolean wanted = target != NONE;
        if (paused == wanted) return;
        control.pause(wanted);
        try {
            if (control.paused() != wanted) throw new IOException("Charge state did not change");
        } catch (IOException | SecurityException error) {
            // A failed readback must not leave a newly requested pause behind.
            if (wanted) {
                try {
                    control.pause(false);
                } catch (IOException | SecurityException undo) {
                    error.addSuppressed(undo);
                }
            }
            throw error;
        }
    }
}
