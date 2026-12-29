/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.ActivityManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.hardware.input.InputManager;
import android.media.AudioManager;
import android.os.Handler;
import android.os.SystemClock;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.WindowManager;

import com.android.internal.os.BackgroundThread;
import com.android.internal.os.DeviceKeyHandler;
import com.android.internal.util.ScreenshotHelper;

/**
 * Handles Lenovo Tab Pen Pro 2 (17EF:622E) gesture keys and Pogo Keyboard (17EF:62DA)
 * custom function keys inside {@code system_server} via {@code config_deviceKeyHandlerLibs}.
 *
 * <p>Hardware sysfs mutations (thermal profile cycling, touchpad toggle fallback) are delegated
 * via explicit internal intents to {@code com.lenovo.settings} ({@code system_app}) so
 * {@code system_server} never needs extra sysfs SELinux permissions.
 */
public class PenKeyHandler implements DeviceKeyHandler {

    private static final String TAG = "MojitoKeyHandler";

    private final Context mContext;
    private final Handler mHandler;
    private final ScreenshotHelper mScreenshotHelper;
    // One Pogo connector. Track consumed presses so releasing Fn first
    // cannot leak a Space/Escape UP to the foreground application.
    private int mChordDevice = -1;
    private int mConsumedFnKeys;

    public PenKeyHandler(Context context) {
        mContext = context;
        mHandler = BackgroundThread.getHandler();
        mScreenshotHelper = new ScreenshotHelper(context);
        Log.i(TAG, "PenKeyHandler initialized");
    }

    @Override
    public KeyEvent handleKeyEvent(KeyEvent event) {
        final InputDevice device = event.getDevice();
        final int keyCode = event.getKeyCode();

        if (PenButtonActions.isLenovoPen(device)) {
            return handlePenKeyEvent(event, keyCode);
        }
        // The Linux grab forwards hardware actions through a separate uinput
        // node. Android gives it a positive ID, so isVirtual() is false.
        if (PenButtonActions.isLenovoPogoKeyboard(device)) {
            if (handlePogoFnChord(event, keyCode)) {
                return null;
            }
            return handleKeyboardKeyEvent(event, keyCode);
        }
        if (PenButtonActions.isWorkstationHotkeyDevice(device)) {
            return handleKeyboardKeyEvent(event, keyCode);
        }
        // Also accept dedicated Pogo keyboard Fn+Q (F17), Touchpad Toggle (F21),
        // Fn-Lock (F16), and Backlight keys from virtual/injected input or sibling Lenovo
        // sub-interfaces so hardware controls work consistently.
        if ((keyCode == KeyEvent.KEYCODE_F17
                || keyCode == KeyEvent.KEYCODE_F21
                || keyCode == KeyEvent.KEYCODE_F16
                || keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_UP
                || keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_DOWN
                || keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_TOGGLE)
                && (device == null
                        || device.isVirtual()
                        || event.getDeviceId() == KeyCharacterMap.VIRTUAL_KEYBOARD
                        || device.getVendorId() == PenButtonActions.LENOVO_VENDOR_ID)) {
            return handleKeyboardKeyEvent(event, keyCode);
        }
        return event;
    }

    private KeyEvent handlePenKeyEvent(KeyEvent event, int keyCode) {
        final String setting = PenButtonActions.settingForPenKeyCode(keyCode);
        if (setting == null) {
            return event;
        }

        final ContentResolver resolver = mContext.getContentResolver();
        final int userId = ActivityManager.getCurrentUser();
        final String action = Settings.Secure.getStringForUser(resolver, setting, userId);
        if (action == null || PenButtonActions.ACTION_NONE.equals(action)) {
            // Pass standard STYLUS_BUTTON_* and unconfigured keys directly through to apps.
            return event;
        }

        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
            mHandler.post(() -> {
                try {
                    runPenAction(keyCode, action);
                } catch (RuntimeException e) {
                    Log.e(TAG, "Failed to run pen action " + action, e);
                }
            });
        }
        return null;
    }

    // Firmware can either send a dedicated consumer usage, handled below,
    // or expose KEY_FN (FUNCTION) alongside the ordinary key.
    private boolean handlePogoFnChord(KeyEvent event, int keyCode) {
        final int bit;
        switch (keyCode) {
            case KeyEvent.KEYCODE_SPACE: bit = 1; break;
            case KeyEvent.KEYCODE_ESCAPE: bit = 2; break;
            case KeyEvent.KEYCODE_BACK: bit = 4; break;
            default: return false;
        }
        if (mChordDevice != event.getDeviceId()) {
            mChordDevice = event.getDeviceId();
            mConsumedFnKeys = 0;
        }
        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
            mConsumedFnKeys &= ~bit;
            if (event.isFunctionPressed()) {
                mConsumedFnKeys |= bit;
                dispatchToLenovoParts(keyCode == KeyEvent.KEYCODE_SPACE
                        ? PenButtonActions.ACTION_CYCLE_KB_BACKLIGHT
                        : PenButtonActions.ACTION_TOGGLE_FN_LOCK);
            }
        }
        boolean handled = (mConsumedFnKeys & bit) != 0;
        if (event.getAction() == KeyEvent.ACTION_UP) {
            mConsumedFnKeys &= ~bit;
        }
        return handled;
    }

    private KeyEvent handleKeyboardKeyEvent(KeyEvent event, int keyCode) {
        final boolean isInitialDown =
                event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0;

        // Fn+Q (0x0c039d -> F17): cycle SM8750P thermal/performance profile via LenovoParts
        if (keyCode == KeyEvent.KEYCODE_F17) {
            int userId = ActivityManager.getCurrentUser();
            boolean enabled = Settings.Secure.getIntForUser(
                    mContext.getContentResolver(),
                    PenButtonActions.KEY_FNQ_THERMAL_ENABLED, 1, userId) != 0;
            if (!enabled) {
                return event;
            }
            if (isInitialDown) {
                dispatchToLenovoParts(PenButtonActions.ACTION_CYCLE_THERMAL_PROFILE);
            }
            return null;
        }

        // Touchpad mute key (0x0c0392 -> F21, standard Linux/AOSP touchpad toggle key):
        // delegate to LenovoParts so both InputSettings.setTouchpadsEnabled and
        // InputManager.enable/disableInputDevice stay in sync.
        if (keyCode == KeyEvent.KEYCODE_F21) {
            if (isInitialDown) {
                dispatchToLenovoParts(PenButtonActions.ACTION_TOGGLE_TOUCHPAD);
            }
            return null;
        }

        // Fn-Lock key (0x0c039a -> F16): toggle Fn-Lock mode + LED via keyboard_status 1-<0|1>--1
        if (keyCode == KeyEvent.KEYCODE_F16) {
            if (isInitialDown) {
                dispatchToLenovoParts(PenButtonActions.ACTION_TOGGLE_FN_LOCK);
            }
            return null;
        }

        // Backlight key (0x0c0079 -> KEYBOARD_BACKLIGHT_UP): cycle levels 0->1->2->3->0
        if (keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_UP
                || keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_DOWN
                || keyCode == KeyEvent.KEYCODE_KEYBOARD_BACKLIGHT_TOGGLE) {
            if (isInitialDown) {
                dispatchToLenovoParts(PenButtonActions.ACTION_CYCLE_KB_BACKLIGHT);
            }
            return null;
        }

        // Split-screen shortcut key (0x0c0395 -> F14): open recents/overview cleanly
        if (keyCode == KeyEvent.KEYCODE_F14) {
            if (isInitialDown) {
                mHandler.post(() -> injectKey(KeyEvent.KEYCODE_APP_SWITCH));
            }
            return null;
        }

        return event;
    }

    private static final String PERIPHERAL_ACTION_RECEIVER_CLASS =
            "com.lenovo.settings.peripheral.PeripheralActionReceiver";

    private void dispatchToLenovoParts(String action) {
        Log.i(TAG, "Dispatching " + action + " to LenovoParts");
        mHandler.post(() -> {
            Intent intent = new Intent(action);
            intent.setClassName(PenButtonActions.LENOVO_PARTS_PACKAGE,
                    PERIPHERAL_ACTION_RECEIVER_CLASS);
            intent.setPackage(PenButtonActions.LENOVO_PARTS_PACKAGE);
            intent.addFlags(Intent.FLAG_RECEIVER_FOREGROUND);
            mContext.sendBroadcastAsUser(intent, UserHandle.CURRENT);
        });
    }

    private void runPenAction(int keyCode, String action) {
        Log.i(TAG, "Pen key " + KeyEvent.keyCodeToString(keyCode) + " -> " + action);
        switch (action) {
            case PenButtonActions.ACTION_SCREENSHOT:
                mScreenshotHelper.takeScreenshot(
                        WindowManager.ScreenshotSource.SCREENSHOT_KEY_OTHER, mHandler, null);
                break;
            case PenButtonActions.ACTION_PLAY_PAUSE:
                dispatchMediaKey(KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE);
                break;
            case PenButtonActions.ACTION_NEXT_TRACK:
                dispatchMediaKey(KeyEvent.KEYCODE_MEDIA_NEXT);
                break;
            case PenButtonActions.ACTION_PREVIOUS_TRACK:
                dispatchMediaKey(KeyEvent.KEYCODE_MEDIA_PREVIOUS);
                break;
            case PenButtonActions.ACTION_PAGE_DOWN:
                injectKey(KeyEvent.KEYCODE_PAGE_DOWN);
                break;
            case PenButtonActions.ACTION_PAGE_UP:
                injectKey(KeyEvent.KEYCODE_PAGE_UP);
                break;
            case PenButtonActions.ACTION_BACK:
                injectKey(KeyEvent.KEYCODE_BACK);
                break;
            default:
                break;
        }
    }

    private void dispatchMediaKey(int keyCode) {
        AudioManager audioManager = mContext.getSystemService(AudioManager.class);
        if (audioManager == null) {
            return;
        }
        long now = SystemClock.uptimeMillis();
        audioManager.dispatchMediaKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_DOWN,
                keyCode, 0));
        audioManager.dispatchMediaKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_UP,
                keyCode, 0));
    }

    private void injectKey(int keyCode) {
        InputManager inputManager = mContext.getSystemService(InputManager.class);
        if (inputManager == null) {
            return;
        }
        long now = SystemClock.uptimeMillis();
        for (int action : new int[]{KeyEvent.ACTION_DOWN, KeyEvent.ACTION_UP}) {
            KeyEvent injected = new KeyEvent(now, now, action, keyCode, 0, 0,
                    KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD);
            inputManager.injectInputEvent(injected, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC);
        }
    }
}
