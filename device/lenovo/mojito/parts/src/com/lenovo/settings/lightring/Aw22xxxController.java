/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.lightring;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.Log;

import androidx.preference.PreferenceManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/**
 * Pure-native AW22xxx rear RGB lightring register controller for TB522FU (mojito).
 *
 * <p>Adapted from {@code Lenovo_TB522FU_LightFlowControl} ({@code LightController.java}) to
 * write directly to {@code /sys/class/leds/aw22xxx_led/{reg,effect,cfg}} as {@code system_app}
 * under SELinux Enforcing ({@code sysfs_aw22xxx}) — ZERO {@code su}/root invocation.
 */
public final class Aw22xxxController {
    private static final String TAG = "Aw22xxxController";
    private static final String BASE = "/sys/class/leds/aw22xxx_led/";

    public static final String PREF_ENABLED = "lightring_enabled";
    public static final String PREF_MODE = "lightring_mode";
    public static final String PREF_BRIGHTNESS = "lightring_brightness";
    public static final String PREF_SPEED = "lightring_speed";
    public static final String PREF_COLOR = "lightring_color";

    public static final int MODE_SPIRAL = 0;
    public static final int MODE_COLOR_CHANGE = 1;
    public static final int MODE_BREATHE = 2;
    public static final int MODE_STEADY = 3;

    private static final Object IO_LOCK = new Object();
    private static final Object QUEUE_LOCK = new Object();
    private static final ScheduledExecutorService IO_EXECUTOR =
            Executors.newSingleThreadScheduledExecutor(task -> {
                Thread t = new Thread(task, "Aw22xxx-io");
                t.setDaemon(true);
                return t;
            });
    private static ScheduledFuture<?> sPendingWrite;

    private static final int[] BRIGHTNESS_CODES = {0x08, 0x09, 0x01, 0x03, 0x04};
    private static final int[] CHANGE_PERIODS = {3000, 1500, 1000};
    private static final int[] BREATHE_PERIODS = {1000, 750, 375};

    private static final int[] SPIRAL_PROGRAM = {
        0x80, 0x00, 0x01, 0x04, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x06, 0x66, 0x00,
        0x09, 0x01, 0x09, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0xFF, 0x0A, 0x00, 0xFF, 0xAA,
        0x00, 0xAA, 0xAA, 0x00, 0x01, 0x20, 0xFF, 0x00, 0x00, 0xFF, 0xB4, 0x00, 0xFF, 0xFF,
        0x00, 0xFF, 0xFF, 0xCC, 0x99
    };

    private Aw22xxxController() {
    }

    public static boolean isAvailable() {
        File reg = new File(BASE + "reg");
        return reg.exists() && reg.canWrite();
    }

    public static boolean isEnabled(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context)
                .getBoolean(PREF_ENABLED, false);
    }

    public static void restoreFromPrefs(Context context) {
        if (!isAvailable()) {
            return;
        }
        if (isEnabled(context)) {
            applyFromPrefsAsync(context);
        } else {
            offAsync();
        }
    }

    public static boolean toggle(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        boolean next = !prefs.getBoolean(PREF_ENABLED, false);
        prefs.edit().putBoolean(PREF_ENABLED, next).apply();
        if (next) {
            return applyFromPrefs(context);
        } else {
            return off();
        }
    }

    public static void applyFromPrefsAsync(Context context) {
        final SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        final int mode = parseInt(prefs.getString(PREF_MODE, "0"), MODE_SPIRAL);
        final int brightness = parseInt(prefs.getString(PREF_BRIGHTNESS, "2"), 2);
        final int speed = parseInt(prefs.getString(PREF_SPEED, "1"), 1);
        final int color = parseHexColor(prefs.getString(PREF_COLOR, "E56DF3"), 0xE56DF3);
        enqueue(() -> apply(mode, brightness, speed, 0, buildColors(color)), 40);
    }

    public static boolean applyFromPrefs(Context context) {
        final SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        final int mode = parseInt(prefs.getString(PREF_MODE, "0"), MODE_SPIRAL);
        final int brightness = parseInt(prefs.getString(PREF_BRIGHTNESS, "2"), 2);
        final int speed = parseInt(prefs.getString(PREF_SPEED, "1"), 1);
        final int color = parseHexColor(prefs.getString(PREF_COLOR, "E56DF3"), 0xE56DF3);
        return apply(mode, brightness, speed, 0, buildColors(color));
    }

    public static void offAsync() {
        enqueue(Aw22xxxController::off, 0);
    }

    private static void enqueue(Runnable operation, long delayMs) {
        synchronized (QUEUE_LOCK) {
            if (sPendingWrite != null) {
                sPendingWrite.cancel(false);
            }
            sPendingWrite = IO_EXECUTOR.schedule(operation, delayMs, TimeUnit.MILLISECONDS);
        }
    }

    public static boolean apply(int mode, int brightnessIndex, int speedIndex,
                                int direction, int[] colors) {
        int brightness = clamp(brightnessIndex, 0, BRIGHTNESS_CODES.length - 1);
        int speed = clamp(speedIndex, 0, 2);
        int[] program;
        switch (clamp(mode, MODE_SPIRAL, MODE_STEADY)) {
            case MODE_SPIRAL:
                program = spiralProgram(direction);
                break;
            case MODE_COLOR_CHANGE:
                program = colorChangeProgram(colors, speed);
                break;
            case MODE_BREATHE:
                program = breatheProgram(colors, speed);
                break;
            default:
                program = steadyProgram(firstColor(colors));
                break;
        }
        return writeProgram(BRIGHTNESS_CODES[brightness], program);
    }

    public static boolean off() {
        synchronized (IO_LOCK) {
            return writeDirect("effect", "0") && writeDirect("cfg", "1");
        }
    }

    private static int[] buildColors(int primary) {
        // Provide a complementary 3-color triad for Color Cycle mode based on primary choice.
        return new int[]{primary, 0x3DCEE0, 0x31A2DC};
    }

    static int[] spiralProgram(int direction) {
        int[] out = SPIRAL_PROGRAM.clone();
        out[6] = direction == 1 ? 0x01 : 0x02;
        return out;
    }

    static int[] colorChangeProgram(int[] colors, int speed) {
        int period = CHANGE_PERIODS[speed];
        int[] out = new int[29];
        int[] header = {
            0x80, 0x00, 0x01, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00,
            period >> 8, period, 0x06, 0x66, 0x01, 0x09, 0x01, 0x03, 0x00, 0x00, 0x00
        };
        copy(header, out, 0);
        for (int i = 0; i < 3; i++) {
            putRgb(out, 20 + i * 3, calibrated(colorAt(colors, i)));
        }
        return out;
    }

    static int[] breatheProgram(int[] source, int speed) {
        int period = BREATHE_PERIODS[speed];
        List<Integer> out = new ArrayList<>();
        add(out, 0x80, 0x01, 0x01, 0x07, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
                0x01, 0x09, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
        for (int i = 1; i <= 8; i++) {
            out.add(i);
        }
        addBreathePhases(out, calibrated(firstColor(source)), period);
        return toArray(out);
    }

    static int[] steadyProgram(int color) {
        int[] out = new int[36];
        int[] header = {
            0x80, 0x01, 0x01, 0x07, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
            0x01, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x03, 0xE8, 0xCC, 0xCC
        };
        copy(header, out, 0);
        putRgb(out, 33, calibrated(color));
        return out;
    }

    private static void addBreathePhases(List<Integer> out, int color, int period) {
        int r = (color >> 16) & 0xFF;
        int g = (color >> 8) & 0xFF;
        int b = color & 0xFF;
        add(out,
                period >> 8, period, 0x00, 0xFF, r, g, b,
                period >> 8, period, 0xFF, 0xFF, r, g, b,
                period >> 8, period, 0xFF, 0x00, r, g, b,
                period >> 8, period, 0x00, 0x00, r, g, b);
    }

    private static boolean writeProgram(int brightnessCode, int[] program) {
        List<int[]> registers = new ArrayList<>();
        addRegister(registers, 0xFF, 0x00);
        addRegister(registers, 0x02, 0x01);
        addRegister(registers, 0x0C, 0x00);
        addRegister(registers, 0x05, 0x01);
        addRegister(registers, 0x04, 0x01);
        addRegister(registers, 0x09, 0x01);
        addRegister(registers, 0x04, 0x03);
        addRegister(registers, 0x0B, brightnessCode);
        addRegister(registers, 0x06, 0x00);
        for (int value : program) {
            addRegister(registers, 0x04, 0x07);
            addRegister(registers, 0x06, value);
        }
        addRegister(registers, 0x04, 0x07);
        addRegister(registers, 0x05, 0x80);

        synchronized (IO_LOCK) {
            return writeRegistersDirect(registers);
        }
    }

    private static boolean writeRegistersDirect(List<int[]> registers) {
        try (FileOutputStream output = new FileOutputStream(BASE + "reg")) {
            for (int[] pair : registers) {
                String value = Integer.toHexString(pair[0]) + " "
                        + Integer.toHexString(pair[1]) + "\n";
                output.write(value.getBytes(StandardCharsets.US_ASCII));
            }
            return true;
        } catch (IOException | SecurityException e) {
            Log.e(TAG, "Direct AW22xxx register write failed", e);
            return false;
        }
    }

    private static boolean writeDirect(String node, String value) {
        try (FileOutputStream output = new FileOutputStream(BASE + node)) {
            output.write((value + "\n").getBytes(StandardCharsets.US_ASCII));
            return true;
        } catch (IOException | SecurityException e) {
            Log.e(TAG, "Direct AW22xxx write failed (" + node + ")", e);
            return false;
        }
    }

    /** Lenovo's LED palette-to-hardware calibration table recovered from the stock HAL. */
    static int calibrated(int color) {
        switch (color & 0xFFFFFF) {
            case 0xE42D2D: return 0xFF0000;
            case 0xEF6742: return 0xFF1400;
            case 0xF6FA24: return 0xE1C800;
            case 0x3DD83D: return 0x00FF00;
            case 0x9FDBFF: return 0x99BEFF;
            case 0x445BCD: return 0x0A20BE;
            case 0x3356D9: return 0x1E0FBE;
            case 0x31A2DC: return 0x0055FF;
            case 0xE56DF3: return 0x8C00C8;
            case 0xFFFFFF: return 0xFFB478;
            case 0xDD6E70: return 0xFF1E0F;
            case 0x41F1EE: return 0x00FF96;
            case 0xE92178: return 0xFF000F;
            case 0xE92EB3: return 0xFF001E;
            case 0xDA62E3: return 0xFF00AA;
            case 0xAB54E6: return 0xAA00FF;
            case 0x3DCEE0: return 0x00FFFF;
            case 0x41EDD4: return 0x00FF55;
            case 0x40F540: return 0x1EFF00;
            case 0x4CFF4C: return 0x78FF00;
            case 0x9BF500: return 0xE1FF00;
            case 0xFFDF7D: return 0xA03200;
            case 0xF19D3B: return 0xE13200;
            case 0xEF5D58: return 0x9E1E1A;
            case 0xDE92B8: return 0x58110E;
            default: return color & 0xFFFFFF;
        }
    }

    private static int firstColor(int[] colors) {
        return colors == null || colors.length == 0 ? 0xE56DF3 : colors[0];
    }

    private static int colorAt(int[] colors, int index) {
        if (colors == null || colors.length == 0) {
            return 0xE56DF3;
        }
        return colors[Math.min(index, colors.length - 1)];
    }

    private static void putRgb(int[] target, int offset, int color) {
        target[offset] = (color >> 16) & 0xFF;
        target[offset + 1] = (color >> 8) & 0xFF;
        target[offset + 2] = color & 0xFF;
    }

    private static void copy(int[] source, int[] target, int offset) {
        for (int i = 0; i < source.length; i++) {
            target[offset + i] = source[i] & 0xFF;
        }
    }

    private static void add(List<Integer> target, int... values) {
        for (int value : values) {
            target.add(value & 0xFF);
        }
    }

    private static int[] toArray(List<Integer> source) {
        int[] out = new int[source.size()];
        for (int i = 0; i < out.length; i++) {
            out[i] = source.get(i);
        }
        return out;
    }

    private static void addRegister(List<int[]> target, int register, int value) {
        target.add(new int[]{register & 0xFF, value & 0xFF});
    }

    private static int clamp(int value, int min, int max) {
        return Math.max(min, Math.min(max, value));
    }

    private static int parseInt(String raw, int fallback) {
        try {
            return Integer.parseInt(raw);
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    private static int parseHexColor(String hex, int fallback) {
        try {
            return Integer.parseInt(hex, 16) & 0xFFFFFF;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }
}
