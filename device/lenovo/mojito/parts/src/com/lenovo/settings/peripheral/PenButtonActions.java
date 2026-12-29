/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.view.InputDevice;
import android.view.KeyEvent;

/**
 * Lenovo Tab Pen Pro 2 (17EF:622E), Tab Pen Pro (17EF:61A1), Tab Pen Plus (17EF:617F),
 * and Pogo Keyboard Pack (17EF:62DA) keycode mappings and configurable actions.
 *
 * <p>Shared by {@link StylusSettingsFragment} and {@link PenKeyHandler} (which runs inside
 * {@code system_server}), so this class MUST depend solely on standard Android framework APIs.
 */
public final class PenButtonActions {

    public static final int LENOVO_VENDOR_ID = 0x17ef;

    // Verified live in ro.vendor.config.lgsi.pen_info on TB522FU:
    //   0x617F: Lenovo Tab Pen Plus; 0x61A1: Lenovo Tab Pen Pro; 0x622E: Lenovo Tab Pen Pro 2
    public static final int PEN_PRO_2_PRODUCT_ID = 0x622e;
    public static final int PEN_PRO_PRODUCT_ID = 0x61a1;
    public static final int PEN_PLUS_PRODUCT_ID = 0x617f;

    // Verified live on TB522FU: Lenovo Keyboard Pack For Yoga Tab (Pogo KB + Touchpad)
    public static final int POGO_KEYBOARD_PRODUCT_ID = 0x62da;

    // Internal broadcast actions sent from system_server PenKeyHandler -> LenovoParts system_app
    public static final String LENOVO_PARTS_PACKAGE = "com.lenovo.settings";
    public static final String ACTION_CYCLE_THERMAL_PROFILE =
            "com.lenovo.settings.ACTION_CYCLE_THERMAL_PROFILE";
    public static final String ACTION_TOGGLE_TOUCHPAD =
            "com.lenovo.settings.ACTION_TOGGLE_TOUCHPAD";
    public static final String ACTION_TOGGLE_FN_LOCK =
            "com.lenovo.settings.ACTION_TOGGLE_FN_LOCK";
    public static final String ACTION_CYCLE_KB_BACKLIGHT =
            "com.lenovo.settings.ACTION_CYCLE_KB_BACKLIGHT";
    public static final String ACTION_TOGGLE_LIGHTRING =
            "com.lenovo.settings.ACTION_TOGGLE_LIGHTRING";

    // Kernel UEVENT_TO=PEN_FRAMEWORK bridge broadcasts (system_server LenovoPenUEventBridge <-> LenovoParts)
    public static final String ACTION_PEN_UEVENT =
            "com.lenovo.settings.ACTION_PEN_UEVENT";
    public static final String ACTION_PEN_REQUEST_STATE =
            "com.lenovo.settings.ACTION_PEN_REQUEST_STATE";

    // Settings.Secure keys mapped to configs/keylayout/Vendor_17ef_Product_622e.kl
    public static final String KEY_DOUBLE = "lenovo_pen_button_double_action";
    public static final String KEY_BARREL = "lenovo_pen_button_barrel_action";
    public static final String KEY_SQUEEZE = "lenovo_pen_button_squeeze_action";
    public static final String KEY_TAIL = "lenovo_pen_button_tail_action";
    public static final String KEY_LONG = "lenovo_pen_button_long_action";
    public static final String KEY_SLIDE_DOWN = "lenovo_pen_button_slide_down_action";
    public static final String KEY_SLIDE_UP = "lenovo_pen_button_slide_up_action";
    public static final String KEY_SWING = "lenovo_pen_button_swing_action";

    public static final String[] ALL_PEN_SETTING_KEYS = {
        KEY_DOUBLE,
        KEY_BARREL,
        KEY_SQUEEZE,
        KEY_TAIL,
        KEY_LONG,
        KEY_SLIDE_DOWN,
        KEY_SLIDE_UP,
        KEY_SWING,
    };

    // Pogo keyboard Settings.Secure flags (mirrored across LenovoParts & frameworks/base)
    public static final String KEY_FNQ_THERMAL_ENABLED = "lenovo_kb_fnq_thermal_enabled";
    public static final String KEY_LED_SYNC_ENABLED = "lenovo_kb_led_sync";

    public static final String ACTION_NONE = "none";
    public static final String ACTION_SCREENSHOT = "screenshot";
    public static final String ACTION_PLAY_PAUSE = "play_pause";
    public static final String ACTION_NEXT_TRACK = "next_track";
    public static final String ACTION_PREVIOUS_TRACK = "previous_track";
    public static final String ACTION_PAGE_DOWN = "page_down";
    public static final String ACTION_PAGE_UP = "page_up";
    public static final String ACTION_BACK = "back";

    private PenButtonActions() {
    }

    public static boolean isLenovoPen(InputDevice device) {
        if (device == null || device.getVendorId() != LENOVO_VENDOR_ID) {
            return false;
        }
        int pid = device.getProductId();
        return pid == PEN_PRO_2_PRODUCT_ID
                || pid == PEN_PRO_PRODUCT_ID
                || pid == PEN_PLUS_PRODUCT_ID;
    }

    public static boolean isLenovoPogoKeyboard(InputDevice device) {
        if (device == null
                || device.getVendorId() != LENOVO_VENDOR_ID
                || device.getProductId() != POGO_KEYBOARD_PRODUCT_ID) {
            return false;
        }
        // Exclude folio-daemon's permanent virtual SW_LID uinput device (also 17EF:62DA).
        String name = device.getName();
        return !device.isVirtual() && (name == null || !name.contains("uinput-folio"));
    }

    /** Matches only the input-mux relay, not an external keyboard's F16/F17/F21. */
    static boolean isWorkstationHotkeyDevice(InputDevice device) {
        return device != null && !device.isExternal()
                && device.getVendorId() == 0 && device.getProductId() == 0
                && "Mojito-Hotkey-Passthrough".equals(device.getName());
    }

    /** Returns the Settings.Secure key holding the user action for a Pen Pro 2 keycode, or null. */
    public static String settingForPenKeyCode(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_STYLUS_BUTTON_PRIMARY:
                return KEY_DOUBLE;
            case KeyEvent.KEYCODE_STYLUS_BUTTON_SECONDARY:
                return KEY_BARREL;
            case KeyEvent.KEYCODE_STYLUS_BUTTON_TERTIARY:
                return KEY_SQUEEZE;
            case KeyEvent.KEYCODE_STYLUS_BUTTON_TAIL:
                return KEY_TAIL;
            case KeyEvent.KEYCODE_F14:
                return KEY_LONG;
            case KeyEvent.KEYCODE_F15:
                return KEY_SLIDE_DOWN;
            case KeyEvent.KEYCODE_F16:
                return KEY_SLIDE_UP;
            case KeyEvent.KEYCODE_F24:
                return KEY_SWING;
            default:
                return null;
        }
    }
}
