/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.ActivityManager;
import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.input.InputManager;
import android.hardware.input.InputSettings;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import android.view.InputDevice;

import androidx.preference.PreferenceManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.regex.Pattern;

/**
 * Pure-native controller for the Lenovo Keyboard Pack For Yoga Tab (17EF:62DA):
 * <ul>
 *   <li>UART MCU sysfs ({@code /sys/devices/platform/soc/soc:lenovo_kb/keyboard_status}):
 *       Fn-Lock ({@code 1-<0|1>--1}), legacy 4-step backlight ({@code 4-<0..3>--1}),
 *       touchpad auto-sleep ({@code 6-1-5}/{@code 6-0-0}), wake backlight recovery
 *       ({@code 7-<0|1>--1}).</li>
 *   <li>Volume &amp; Mic Mute indicator LEDs ({@code 2-*}, {@code 3-*}) are owned solely by
 *       {@code KeyboardLedController} in {@code system_server} via {@code Settings.Secure}
 *       {@code "lenovo_kb_led_sync"} so there is a single authoritative writer.</li>
 *   <li>Full RGB keyboard backlight via live AIDL HAL
 *       {@code vendor.lenovo.hardware.keyboard.IKeyboard/default} (V2):
 *       {@code kb_open("/dev/ttyHS1")} (Txn 2) -&gt; {@code kb_setfeature(fd, byte[11], 11)}
 *       (Txn 8, 11-byte {@code 0x6A 0x09 0x39 0x07 mode R G B period 0x00 times}) -&gt;
 *       {@code kb_close(fd)} (Txn 6).</li>
 *   <li>Touchpad enable/disable via standard Android {@link InputSettings} and
 *       {@link InputManager}.</li>
 * </ul>
 */
public final class KeyboardController {

    private static final String TAG = "LenovoPartsKeyboard";

    public static final String KB_CONNECT_NODE =
            "/sys/devices/platform/soc/soc:lenovo_kb/kb_connect_status";
    public static final String KB_STATUS_NODE =
            "/sys/devices/platform/soc/soc:lenovo_kb/keyboard_status";
    public static final String HALL_MODE_NODE = "/proc/hall_mode";

    // Matches WindowManagerPolicy.WindowManagerFuncs.LID_BEHAVIOR_*
    public static final int LID_BEHAVIOR_NONE = 0;
    public static final int LID_BEHAVIOR_SLEEP = 1;
    private static final String SYSFS_LEDS_DIR = "/sys/class/leds";
    private static final Pattern CAPSLOCK_LED_PATTERN = Pattern.compile("^input\\d+::capslock$");

    // Verified live against vendor.lenovo.hardware.keyboard-V2-ndk_platform.so on TB522FU
    private static final String IKEYBOARD_SERVICE =
            "vendor.lenovo.hardware.keyboard.IKeyboard/default";
    private static final String IKEYBOARD_DESCRIPTOR =
            "vendor.lenovo.hardware.keyboard.IKeyboard";
    private static final String UART_TTY_PATH = "/dev/ttyHS1";
    private static final int TXN_KB_OPEN = IBinder.FIRST_CALL_TRANSACTION + 1;        // 2
    private static final int TXN_KB_CLOSE = IBinder.FIRST_CALL_TRANSACTION + 5;       // 6
    private static final int TXN_KB_SETFEATURE = IBinder.FIRST_CALL_TRANSACTION + 7;  // 8

    public static final String PREF_TOUCHPAD_ENABLED = "pogo_touchpad_enabled";
    public static final String PREF_TOUCHPAD_AUTOSLEEP = "pogo_tp_autosleep";
    public static final String PREF_BACKLIGHT_LEVEL = "pogo_kb_backlight_level";
    public static final String PREF_BACKLIGHT_RECOVER = "pogo_kb_backlight_recover";
    public static final String PREF_FN_LOCK = "pogo_fn_lock";

    // RGB backlight preferences
    public static final String PREF_RGB_MODE = "pogo_kb_rgb_mode";
    private static final String PREF_LIT_MODE = "pogo_kb_lit_mode";
    public static final String PREF_RGB_PRESET = "pogo_kb_rgb_preset";
    public static final String PREF_RGB_RED = "pogo_kb_rgb_red";
    public static final String PREF_RGB_GREEN = "pogo_kb_rgb_green";
    public static final String PREF_RGB_BLUE = "pogo_kb_rgb_blue";
    public static final String PREF_RGB_BRIGHTNESS = "pogo_kb_rgb_brightness";
    public static final String PREF_RGB_SPEED = "pogo_kb_rgb_speed";

    public static final String RGB_PRESET_CUSTOM = "custom";
    public static final String RGB_PRESET_DEFAULT = "FFFFFF";

    public static final int RGB_MODE_OFF = 0;
    public static final int RGB_MODE_STEADY = 1;
    public static final int RGB_MODE_BREATHE = 2;
    public static final int RGB_MODE_RAINBOW = 3;
    public static final int RGB_MODE_FLASH = 4;
    public static final int RGB_MODE_BLINK = 5;

    public static final int RGB_SPEED_FAST = 4;
    public static final int RGB_SPEED_MEDIUM = 7;
    public static final int RGB_SPEED_SLOW = 10;

    public static final int CMD_FNLOCK = 1;
    public static final int CMD_BACKLIGHT = 4;
    public static final int CMD_TP_AUTOSLEEP = 6;
    public static final int CMD_BACKLIGHT_RECOVER = 7;

    public static final int BACKLIGHT_MIN = 0;
    public static final int BACKLIGHT_MAX = 3;

    // Serialize UART / IKeyboard Binder transactions off the main UI thread.
    private static final AtomicInteger sBacklightGeneration = new AtomicInteger();
    private static final ExecutorService sRgbExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "LenovoKbRgb");
        t.setDaemon(true);
        return t;
    });

    private KeyboardController() {
    }

    public static boolean isPogoKeyboardConnected(Context context) {
        File node = new File(KB_CONNECT_NODE);
        if (node.exists() && node.canRead()) {
            try {
                String raw = new String(Files.readAllBytes(node.toPath()), StandardCharsets.UTF_8)
                        .trim();
                // Trust sysfs ground truth: "1" = attached, "0" = detached (avoid virtual fallback).
                if ("1".equals(raw)) {
                    return true;
                }
                if ("0".equals(raw)) {
                    return false;
                }
            } catch (IOException | SecurityException e) {
                Log.w(TAG, "Failed reading " + KB_CONNECT_NODE, e);
            }
        }
        InputManager im = context.getSystemService(InputManager.class);
        if (im == null) {
            return false;
        }
        for (int id : im.getInputDeviceIds()) {
            InputDevice dev = im.getInputDevice(id);
            if (PenButtonActions.isLenovoPogoKeyboard(dev)
                    && (dev.supportsSource(InputDevice.SOURCE_TOUCHPAD)
                            || dev.supportsSource(InputDevice.SOURCE_KEYBOARD))) {
                return true;
            }
        }
        return false;
    }

    /** Dynamically probes {@code /sys/class/leds/input*::capslock} without hardcoding inputN. */
    public static boolean isCapsLockLedLit() {
        File ledsDir = new File(SYSFS_LEDS_DIR);
        File[] entries = ledsDir.listFiles();
        if (entries == null) {
            return false;
        }
        for (File entry : entries) {
            if (!CAPSLOCK_LED_PATTERN.matcher(entry.getName()).matches()) {
                continue;
            }
            File brightness = new File(entry, "brightness");
            if (!brightness.exists() || !brightness.canRead()) {
                continue;
            }
            try {
                String val = new String(Files.readAllBytes(brightness.toPath()),
                        StandardCharsets.UTF_8).trim();
                if (!val.isEmpty() && Integer.parseInt(val) > 0) {
                    return true;
                }
            } catch (IOException | NumberFormatException | SecurityException ignored) {
                // Continue probing remaining dynamic input*::capslock nodes.
            }
        }
        return false;
    }

    public static boolean writeKeyboardStatus(int cmd, int value, int data) {
        File node = new File(KB_STATUS_NODE);
        String payload = cmd + "-" + value + "-" + data;
        if (!node.exists() || !node.canWrite()) {
            Log.w(TAG, "Cannot write " + payload + " to " + KB_STATUS_NODE
                    + " (exists=" + node.exists() + ", canWrite=" + node.canWrite() + ")");
            return false;
        }
        try (FileOutputStream fos = new FileOutputStream(node)) {
            fos.write(payload.getBytes(StandardCharsets.US_ASCII));
            fos.flush();
            return true;
        } catch (IOException | SecurityException e) {
            Log.w(TAG, "Failed writing " + payload + " to " + KB_STATUS_NODE, e);
            return false;
        }
    }

    // --- Touchpad enable/disable (stock InputSettings + InputManager path) ---

    public static boolean isTouchpadEnabled(Context context) {
        if (InputSettings.isTouchpadDisableFeatureFlagEnabled()) {
            return InputSettings.useTouchpads(context);
        }
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        return prefs.getBoolean(PREF_TOUCHPAD_ENABLED, true);
    }

    public static void setTouchpadEnabled(Context context, boolean enabled) {
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putBoolean(PREF_TOUCHPAD_ENABLED, enabled)
                .apply();

        if (InputSettings.isTouchpadDisableFeatureFlagEnabled()) {
            InputSettings.setTouchpadsEnabled(context, enabled);
        }

        InputManager im = context.getSystemService(InputManager.class);
        if (im == null) {
            return;
        }
        for (int id : im.getInputDeviceIds()) {
            InputDevice device = im.getInputDevice(id);
            if (PenButtonActions.isLenovoPogoKeyboard(device)
                    && device.supportsSource(InputDevice.SOURCE_TOUCHPAD)) {
                if (enabled) {
                    im.enableInputDevice(id);
                } else {
                    im.disableInputDevice(id);
                }
            }
        }
    }

    public static boolean toggleTouchpad(Context context) {
        boolean next = !isTouchpadEnabled(context);
        setTouchpadEnabled(context, next);
        return next;
    }

    // --- Hardware touchpad auto-sleep (6-1-5 / 6-0-0) ---

    public static boolean isTouchpadAutosleepEnabled(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context)
                .getBoolean(PREF_TOUCHPAD_AUTOSLEEP, true);
    }

    public static void setTouchpadAutosleep(Context context, boolean enabled) {
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putBoolean(PREF_TOUCHPAD_AUTOSLEEP, enabled)
                .apply();
        if (isPogoKeyboardConnected(context)) {
            writeKeyboardStatus(CMD_TP_AUTOSLEEP, enabled ? 1 : 0, enabled ? 5 : 0);
        }
    }

    // --- Legacy 4-step backlight level (0..3 -> 4-<lvl>--1) synced with RGB brightness ---

    public static int getBacklightLevel(Context context) {
        String raw = PreferenceManager.getDefaultSharedPreferences(context)
                .getString(PREF_BACKLIGHT_LEVEL, "1");
        try {
            int val = Integer.parseInt(raw);
            return Math.max(BACKLIGHT_MIN, Math.min(BACKLIGHT_MAX, val));
        } catch (NumberFormatException e) {
            return 1;
        }
    }

    public static void setBacklightLevel(Context context, int level) {
        int clamped = Math.max(BACKLIGHT_MIN, Math.min(BACKLIGHT_MAX, level));
        int mappedBrightness = levelToRgbBrightness(clamped);
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        int currentMode = getRgbMode(context);
        int nextMode = currentMode;
        SharedPreferences.Editor editor = prefs.edit();
        if (clamped == 0) {
            if (currentMode != RGB_MODE_OFF) {
                editor.putInt(PREF_LIT_MODE, currentMode);
            }
            nextMode = RGB_MODE_OFF;
        } else if (currentMode == RGB_MODE_OFF) {
            nextMode = Math.max(RGB_MODE_STEADY,
                    Math.min(RGB_MODE_BLINK, prefs.getInt(PREF_LIT_MODE, RGB_MODE_STEADY)));
        }
        editor
                .putString(PREF_BACKLIGHT_LEVEL, Integer.toString(clamped))
                .putInt(PREF_RGB_BRIGHTNESS, mappedBrightness)
                .putString(PREF_RGB_MODE, Integer.toString(nextMode))
                .apply();
        applyRgbBacklightAsync(context);
    }

    public static int cycleBacklightLevel(Context context) {
        int next = (getBacklightLevel(context) + 1) % (BACKLIGHT_MAX + 1);
        setBacklightLevel(context, next);
        return next;
    }

    private static int levelToRgbBrightness(int level) {
        switch (level) {
            case 0:
                return 0;
            case 1:
                return 64;
            case 2:
                return 160;
            case 3:
            default:
                return 255;
        }
    }

    private static int rgbBrightnessToLevel(int mode, int brightness) {
        if (mode == RGB_MODE_OFF || brightness <= 0) {
            return 0;
        }
        if (brightness <= 96) {
            return 1;
        }
        if (brightness <= 192) {
            return 2;
        }
        return 3;
    }

    // --- Full RGB Keyboard Backlight (IKeyboard/default AIDL V2 over /dev/ttyHS1) ---

    public static int getRgbMode(Context context) {
        String raw = PreferenceManager.getDefaultSharedPreferences(context)
                .getString(PREF_RGB_MODE, Integer.toString(RGB_MODE_OFF));
        try {
            int val = Integer.parseInt(raw);
            return Math.max(RGB_MODE_OFF, Math.min(RGB_MODE_BLINK, val));
        } catch (NumberFormatException e) {
            return RGB_MODE_OFF;
        }
    }

    public static void setRgbMode(Context context, int mode) {
        int clamped = Math.max(RGB_MODE_OFF, Math.min(RGB_MODE_BLINK, mode));
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        int brightness = getRgbBrightness(context);
        if (clamped != RGB_MODE_OFF && brightness == 0) {
            brightness = 128;
        }
        int level = rgbBrightnessToLevel(clamped, brightness);
        prefs.edit()
                .putString(PREF_RGB_MODE, Integer.toString(clamped))
                .putInt(PREF_RGB_BRIGHTNESS, brightness)
                .putString(PREF_BACKLIGHT_LEVEL, Integer.toString(level))
                .apply();
        applyRgbBacklightAsync(context);
    }

    public static String getRgbPreset(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context)
                .getString(PREF_RGB_PRESET, RGB_PRESET_DEFAULT);
    }

    public static void setRgbPreset(Context context, String presetHex) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        SharedPreferences.Editor editor = prefs.edit().putString(PREF_RGB_PRESET, presetHex);
        if (presetHex != null && !RGB_PRESET_CUSTOM.equals(presetHex) && presetHex.length() == 6) {
            try {
                int color = Integer.parseInt(presetHex, 16);
                editor.putInt(PREF_RGB_RED, (color >> 16) & 0xFF);
                editor.putInt(PREF_RGB_GREEN, (color >> 8) & 0xFF);
                editor.putInt(PREF_RGB_BLUE, color & 0xFF);
            } catch (NumberFormatException e) {
                Log.w(TAG, "Invalid RGB preset hex: " + presetHex, e);
            }
        }
        // Automatically enable Steady mode if user picks a color while backlight is Off.
        if (getRgbMode(context) == RGB_MODE_OFF) {
            int brightness = getRgbBrightness(context);
            if (brightness == 0) {
                brightness = 128;
                editor.putInt(PREF_RGB_BRIGHTNESS, brightness);
            }
            editor.putString(PREF_RGB_MODE, Integer.toString(RGB_MODE_STEADY));
            editor.putString(PREF_BACKLIGHT_LEVEL,
                    Integer.toString(rgbBrightnessToLevel(RGB_MODE_STEADY, brightness)));
        }
        editor.apply();
        applyRgbBacklightAsync(context);
    }

    public static int getRgbRed(Context context) {
        return clampByte(PreferenceManager.getDefaultSharedPreferences(context)
                .getInt(PREF_RGB_RED, 255));
    }

    public static int getRgbGreen(Context context) {
        return clampByte(PreferenceManager.getDefaultSharedPreferences(context)
                .getInt(PREF_RGB_GREEN, 255));
    }

    public static int getRgbBlue(Context context) {
        return clampByte(PreferenceManager.getDefaultSharedPreferences(context)
                .getInt(PREF_RGB_BLUE, 255));
    }

    public static void setRgbCustomChannel(Context context, String prefKey, int value) {
        int clamped = clampByte(value);
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        SharedPreferences.Editor editor = prefs.edit()
                .putInt(prefKey, clamped)
                .putString(PREF_RGB_PRESET, RGB_PRESET_CUSTOM);
        if (getRgbMode(context) == RGB_MODE_OFF) {
            int brightness = getRgbBrightness(context);
            if (brightness == 0) {
                brightness = 128;
                editor.putInt(PREF_RGB_BRIGHTNESS, brightness);
            }
            editor.putString(PREF_RGB_MODE, Integer.toString(RGB_MODE_STEADY));
            editor.putString(PREF_BACKLIGHT_LEVEL,
                    Integer.toString(rgbBrightnessToLevel(RGB_MODE_STEADY, brightness)));
        }
        editor.apply();
        applyRgbBacklightAsync(context);
    }

    public static int getRgbBrightness(Context context) {
        return clampByte(PreferenceManager.getDefaultSharedPreferences(context)
                .getInt(PREF_RGB_BRIGHTNESS, 128));
    }

    public static void setRgbBrightness(Context context, int brightness) {
        int clamped = clampByte(brightness);
        int mode = getRgbMode(context);
        if (clamped > 0 && mode == RGB_MODE_OFF) {
            mode = RGB_MODE_STEADY;
        }
        int level = rgbBrightnessToLevel(mode, clamped);
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putInt(PREF_RGB_BRIGHTNESS, clamped)
                .putString(PREF_RGB_MODE, Integer.toString(mode))
                .putString(PREF_BACKLIGHT_LEVEL, Integer.toString(level))
                .apply();
        applyRgbBacklightAsync(context);
    }

    public static int getRgbSpeed(Context context) {
        String raw = PreferenceManager.getDefaultSharedPreferences(context)
                .getString(PREF_RGB_SPEED, Integer.toString(RGB_SPEED_MEDIUM));
        try {
            int val = Integer.parseInt(raw);
            if (val == RGB_SPEED_FAST || val == RGB_SPEED_MEDIUM || val == RGB_SPEED_SLOW) {
                return val;
            }
            return Math.max(2, Math.min(15, val));
        } catch (NumberFormatException e) {
            return RGB_SPEED_MEDIUM;
        }
    }

    public static void setRgbSpeed(Context context, int period) {
        int clamped = Math.max(2, Math.min(15, period));
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putString(PREF_RGB_SPEED, Integer.toString(clamped))
                .apply();
        applyRgbBacklightAsync(context);
    }

    public static void applyRgbBacklightAsync(Context context) {
        final Context appContext = context.getApplicationContext();
        final int generation = sBacklightGeneration.incrementAndGet();
        final int level = getBacklightLevel(appContext);
        final int mode = getRgbMode(appContext);
        final int r = getRgbRed(appContext);
        final int g = getRgbGreen(appContext);
        final int b = getRgbBlue(appContext);
        final int brightness = getRgbBrightness(appContext);
        final int period = getRgbSpeed(appContext);
        sRgbExecutor.execute(() -> {
            if (generation != sBacklightGeneration.get() || !isPogoKeyboardConnected(appContext)) {
                return;
            }
            // ODC_BACKLIGHT controls the MCU brightness step. The RGB
            // command alone doesn't encode it (rainbow even has RGB=0).
            // Restore them in the same order on wake, attach and Fn+Space.
            writeKeyboardStatus(CMD_BACKLIGHT, level, -1);
            if (generation == sBacklightGeneration.get()
                    && (mode != RGB_MODE_OFF || level == 0)) {
                sendRgbBacklightPacket(mode, r, g, b, brightness, period, 0);
            }
        });
    }

    /**
     * Sends the 11-byte Lenovo RGB backlight command over {@code IKeyboard/default}
     * ({@code kb_open("/dev/ttyHS1")} -&gt; {@code kb_setfeature(fd, cmd, 11)} -&gt;
     * {@code kb_close(fd)}). {@code lenovo_keyboard.ko} snoops opcode {@code 0x39} and
     * automatically restores the active RGB mode across display sleep/wake.
     */
    public static boolean sendRgbBacklightPacket(
            int mode, int r, int g, int b, int brightness, int period, int times) {
        int effMode = (brightness <= 0) ? RGB_MODE_OFF : mode;
        int scaledR = 0;
        int scaledG = 0;
        int scaledB = 0;
        int effPeriod = 0;
        if (effMode != RGB_MODE_OFF) {
            if (effMode != RGB_MODE_RAINBOW) {
                scaledR = (clampByte(r) * clampByte(brightness)) / 255;
                scaledG = (clampByte(g) * clampByte(brightness)) / 255;
                scaledB = (clampByte(b) * clampByte(brightness)) / 255;
            }
            effPeriod = (effMode == RGB_MODE_STEADY) ? 0 : Math.max(2, Math.min(15, period));
        }

        byte[] cmd = new byte[] {
            (byte) 0x6A,
            (byte) 0x09,
            (byte) 0x39,
            (byte) 0x07,
            (byte) (effMode & 0xFF),
            (byte) (scaledR & 0xFF),
            (byte) (scaledG & 0xFF),
            (byte) (scaledB & 0xFF),
            (byte) (effPeriod & 0xFF),
            (byte) 0x00,
            (byte) (times & 0xFF),
        };

        IBinder binder = ServiceManager.checkService(IKEYBOARD_SERVICE);
        if (binder == null) {
            Log.w(TAG, "IKeyboard HAL unavailable (" + IKEYBOARD_SERVICE + ")");
            return false;
        }

        int fd = -1;
        try {
            fd = kbOpen(binder, UART_TTY_PATH);
            if (fd < 0) {
                Log.w(TAG, "IKeyboard.kb_open(" + UART_TTY_PATH + ") failed: fd=" + fd);
                return false;
            }
            int ret = kbSetFeature(binder, fd, cmd);
            if (ret < 0) {
                Log.w(TAG, "IKeyboard.kb_setfeature failed: ret=" + ret);
                return false;
            }
            Log.i(TAG, "RGB backlight applied: mode=" + effMode
                    + " rgb=(" + scaledR + "," + scaledG + "," + scaledB + ")"
                    + " period=" + effPeriod + " ret=" + ret);
            return true;
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "IKeyboard RGB transaction failed", e);
            return false;
        } finally {
            if (fd >= 0) {
                try {
                    kbClose(binder, fd);
                } catch (RemoteException | RuntimeException e) {
                    Log.w(TAG, "IKeyboard.kb_close failed for fd=" + fd, e);
                }
            }
        }
    }

    private static int kbOpen(IBinder binder, String path) throws RemoteException {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(IKEYBOARD_DESCRIPTOR);
            data.writeString(path);
            binder.transact(TXN_KB_OPEN, data, reply, 0);
            reply.readException();
            return reply.readInt();
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    private static int kbSetFeature(IBinder binder, int fd, byte[] payload) throws RemoteException {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(IKEYBOARD_DESCRIPTOR);
            data.writeInt(fd);
            data.writeByteArray(payload);
            data.writeInt(payload.length);
            binder.transact(TXN_KB_SETFEATURE, data, reply, 0);
            reply.readException();
            return reply.readInt();
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    private static void kbClose(IBinder binder, int fd) throws RemoteException {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(IKEYBOARD_DESCRIPTOR);
            data.writeInt(fd);
            binder.transact(TXN_KB_CLOSE, data, reply, 0);
            reply.readException();
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    private static int clampByte(int value) {
        return Math.max(0, Math.min(255, value));
    }

    // --- Backlight auto-recover on wake (7-<0|1>--1) ---

    public static boolean isBacklightRecoverEnabled(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context)
                .getBoolean(PREF_BACKLIGHT_RECOVER, true);
    }

    public static void setBacklightRecover(Context context, boolean enabled) {
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putBoolean(PREF_BACKLIGHT_RECOVER, enabled)
                .apply();
        if (isPogoKeyboardConnected(context)) {
            writeKeyboardStatus(CMD_BACKLIGHT_RECOVER, enabled ? 1 : 0, -1);
        }
    }

    // --- Fn-Lock mode & indicator LED (1-<0|1>--1) ---

    public static boolean isFnLockEnabled(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context)
                .getBoolean(PREF_FN_LOCK, false);
    }

    public static void setFnLock(Context context, boolean enabled) {
        PreferenceManager.getDefaultSharedPreferences(context)
                .edit()
                .putBoolean(PREF_FN_LOCK, enabled)
                .apply();
        if (isPogoKeyboardConnected(context)) {
            writeKeyboardStatus(CMD_FNLOCK, enabled ? 1 : 0, -1);
        }
    }

    public static boolean toggleFnLock(Context context) {
        boolean next = !isFnLockEnabled(context);
        setFnLock(context, next);
        return next;
    }

    // --- Volume & Mic Mute indicator LED toggle (owned by system_server KeyboardLedController) ---

    public static boolean isLedSyncEnabled(Context context) {
        return Settings.Secure.getIntForUser(
                context.getContentResolver(),
                PenButtonActions.KEY_LED_SYNC_ENABLED,
                1,
                ActivityManager.getCurrentUser()) != 0;
    }

    public static void setLedSyncEnabled(Context context, boolean enabled) {
        Settings.Secure.putIntForUser(
                context.getContentResolver(),
                PenButtonActions.KEY_LED_SYNC_ENABLED,
                enabled ? 1 : 0,
                ActivityManager.getCurrentUser());
    }

    // --- Magnetic lid close-to-sleep / open-to-wake (Settings.Global.LID_BEHAVIOR + /proc/hall_mode) ---

    public static boolean isLidSleepEnabled(Context context) {
        return Settings.Global.getInt(
                context.getContentResolver(),
                Settings.Global.LID_BEHAVIOR,
                LID_BEHAVIOR_SLEEP) != LID_BEHAVIOR_NONE;
    }

    public static void setLidSleepEnabled(Context context, boolean enabled) {
        Settings.Global.putInt(
                context.getContentResolver(),
                Settings.Global.LID_BEHAVIOR,
                enabled ? LID_BEHAVIOR_SLEEP : LID_BEHAVIOR_NONE);
        syncHallModeNode(enabled);
    }

    /**
     * Syncs {@code /proc/hall_mode} (owned {@code system:system 0660 vendor_proc_tp},
     * 1-byte {@code "0"} or {@code "1"} per {@code nvt_hall_mode_store}) so touchscreen
     * suspend Hall wakeup suppression tracks the lid-sleep setting.
     */
    public static void syncHallModeNode(boolean enabled) {
        File node = new File(HALL_MODE_NODE);
        if (!node.exists()) {
            return;
        }
        try (FileOutputStream fos = new FileOutputStream(node)) {
            fos.write((enabled ? "1" : "0").getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            Log.w(TAG, "Failed writing " + HALL_MODE_NODE + "=" + (enabled ? "1" : "0"), e);
        }
    }

    /**
     * Seeds {@link Settings.System#TOUCHPAD_RIGHT_CLICK_ZONE} to {@code 1} on first boot/attach
     * only when currently unset, so clickpad bottom-right click works out-of-the-box without
     * overriding an explicit user toggle.
     */
    public static void ensureDefaultTouchpadRightClickZone(Context context) {
        try {
            int current = Settings.System.getIntForUser(
                    context.getContentResolver(),
                    Settings.System.TOUCHPAD_RIGHT_CLICK_ZONE,
                    -1,
                    UserHandle.USER_CURRENT);
            if (current == -1) {
                InputSettings.setTouchpadRightClickZone(context, true);
                Log.i(TAG, "Seeded default touchpad_right_click_zone=1");
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed seeding touchpad_right_click_zone default", e);
        }
    }

    /** Re-applies all saved Pogo keyboard hardware settings on boot, wake, or re-attach. */
    public static void restoreAll(Context context) {
        syncHallModeNode(isLidSleepEnabled(context));
        ensureDefaultTouchpadRightClickZone(context);
        if (!isPogoKeyboardConnected(context)) {
            return;
        }
        boolean recover = isBacklightRecoverEnabled(context);
        int backlight = getBacklightLevel(context);
        int rgbMode = getRgbMode(context);
        boolean fnLock = isFnLockEnabled(context);
        boolean tpAutosleep = isTouchpadAutosleepEnabled(context);
        Log.i(TAG, "Restoring Pogo keyboard state: backlight=" + backlight
                + " rgbMode=" + rgbMode + " recover=" + recover
                + " fnLock=" + fnLock + " tpAutosleep=" + tpAutosleep);
        writeKeyboardStatus(CMD_BACKLIGHT_RECOVER, recover ? 1 : 0, -1);
        writeKeyboardStatus(CMD_FNLOCK, fnLock ? 1 : 0, -1);
        writeKeyboardStatus(CMD_TP_AUTOSLEEP, tpAutosleep ? 1 : 0, tpAutosleep ? 5 : 0);
        applyRgbBacklightAsync(context);
        // Ensure touchpad enable preference matches attached device state
        if (!isTouchpadEnabled(context)) {
            setTouchpadEnabled(context, false);
        }
    }
}
