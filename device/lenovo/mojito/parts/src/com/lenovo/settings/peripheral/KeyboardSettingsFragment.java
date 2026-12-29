/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.ActivityManager;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.hardware.input.InputSettings;
import android.os.Bundle;
import android.provider.Settings;
import android.util.Log;

import androidx.preference.ListPreference;
import androidx.preference.Preference;
import androidx.preference.SeekBarPreference;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import com.lenovo.settings.R;

/**
 * Full Settings UI for the Lenovo Keyboard Pack For Yoga Tab (17EF:62DA):
 * dock status, live touchpad pointer speed (-7..+7), tap-to-click, natural scrolling,
 * touchpad acceleration, touchpad enable/auto-sleep, full RGB backlight control
 * (mode, color preset, custom R/G/B, brightness, animation speed via {@code IKeyboard/default}),
 * 4-step backlight quick selector &amp; wake recovery, Fn-Lock + LED, Volume/Mic Mute LED sync
 * (single-owner {@code KeyboardLedController}), and Fn+Q thermal shortcut.
 */
public class KeyboardSettingsFragment extends SettingsBasePreferenceFragment {

    private static final String TAG = "LenovoPartsKeyboardUI";

    private static final String KEY_DOCK_STATUS = "keyboard_dock_status";
    private static final String KEY_LID_SLEEP = "keyboard_lid_sleep";
    private static final String KEY_TOUCHPAD = "keyboard_touchpad_enabled";
    private static final String KEY_TOUCHPAD_SPEED = "keyboard_touchpad_pointer_speed";
    private static final String KEY_TOUCHPAD_TAP = "keyboard_touchpad_tap_to_click";
    private static final String KEY_TOUCHPAD_RIGHT_CLICK_ZONE =
            "keyboard_touchpad_right_click_zone";
    private static final String KEY_TOUCHPAD_NATURAL = "keyboard_touchpad_natural_scrolling";
    private static final String KEY_TOUCHPAD_ACCEL = "keyboard_touchpad_acceleration";
    private static final String KEY_TOUCHPAD_AUTOSLEEP = "keyboard_touchpad_autosleep";
    private static final String KEY_TOUCHPAD_MORE = "keyboard_touchpad_system_settings";
    private static final String KEY_RGB_MODE = "keyboard_rgb_mode";
    private static final String KEY_RGB_PRESET = "keyboard_rgb_color_preset";
    private static final String KEY_RGB_RED = "keyboard_rgb_red";
    private static final String KEY_RGB_GREEN = "keyboard_rgb_green";
    private static final String KEY_RGB_BLUE = "keyboard_rgb_blue";
    private static final String KEY_RGB_BRIGHTNESS = "keyboard_rgb_brightness";
    private static final String KEY_RGB_SPEED = "keyboard_rgb_speed";
    private static final String KEY_BACKLIGHT_LEVEL = "keyboard_backlight_level";
    private static final String KEY_BACKLIGHT_RECOVER = "keyboard_backlight_recover";
    private static final String KEY_FN_LOCK = "keyboard_fn_lock";
    private static final String KEY_LED_SYNC = "keyboard_mute_led_sync";
    private static final String KEY_FNQ = "keyboard_fnq_thermal_cycle";

    private Preference mDockStatusPref;
    private SwitchPreferenceCompat mLidSleepPref;
    private SwitchPreferenceCompat mTouchpadPref;
    private SeekBarPreference mTouchpadSpeedPref;
    private SwitchPreferenceCompat mTouchpadTapPref;
    private SwitchPreferenceCompat mTouchpadRightClickZonePref;
    private SwitchPreferenceCompat mTouchpadNaturalPref;
    private SwitchPreferenceCompat mTouchpadAccelPref;
    private SwitchPreferenceCompat mTouchpadAutosleepPref;
    private ListPreference mRgbModePref;
    private ListPreference mRgbPresetPref;
    private SeekBarPreference mRgbRedPref;
    private SeekBarPreference mRgbGreenPref;
    private SeekBarPreference mRgbBluePref;
    private SeekBarPreference mRgbBrightnessPref;
    private ListPreference mRgbSpeedPref;
    private ListPreference mBacklightLevelPref;
    private SwitchPreferenceCompat mBacklightRecoverPref;
    private SwitchPreferenceCompat mFnLockPref;
    private SwitchPreferenceCompat mLedSyncPref;
    private SwitchPreferenceCompat mFnQPref;

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.keyboard_settings, rootKey);

        mDockStatusPref = findPreference(KEY_DOCK_STATUS);
        mLidSleepPref = findPreference(KEY_LID_SLEEP);
        mTouchpadPref = findPreference(KEY_TOUCHPAD);
        mTouchpadSpeedPref = findPreference(KEY_TOUCHPAD_SPEED);
        mTouchpadTapPref = findPreference(KEY_TOUCHPAD_TAP);
        mTouchpadRightClickZonePref = findPreference(KEY_TOUCHPAD_RIGHT_CLICK_ZONE);
        mTouchpadNaturalPref = findPreference(KEY_TOUCHPAD_NATURAL);
        mTouchpadAccelPref = findPreference(KEY_TOUCHPAD_ACCEL);
        mTouchpadAutosleepPref = findPreference(KEY_TOUCHPAD_AUTOSLEEP);
        mRgbModePref = findPreference(KEY_RGB_MODE);
        mRgbPresetPref = findPreference(KEY_RGB_PRESET);
        mRgbRedPref = findPreference(KEY_RGB_RED);
        mRgbGreenPref = findPreference(KEY_RGB_GREEN);
        mRgbBluePref = findPreference(KEY_RGB_BLUE);
        mRgbBrightnessPref = findPreference(KEY_RGB_BRIGHTNESS);
        mRgbSpeedPref = findPreference(KEY_RGB_SPEED);
        mBacklightLevelPref = findPreference(KEY_BACKLIGHT_LEVEL);
        mBacklightRecoverPref = findPreference(KEY_BACKLIGHT_RECOVER);
        mFnLockPref = findPreference(KEY_FN_LOCK);
        mLedSyncPref = findPreference(KEY_LED_SYNC);
        mFnQPref = findPreference(KEY_FNQ);

        if (mLidSleepPref != null) {
            mLidSleepPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setLidSleepEnabled(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadPref != null) {
            mTouchpadPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setTouchpadEnabled(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadSpeedPref != null) {
            mTouchpadSpeedPref.setMin(InputSettings.MIN_POINTER_SPEED);
            mTouchpadSpeedPref.setMax(InputSettings.MAX_POINTER_SPEED);
            mTouchpadSpeedPref.setSeekBarIncrement(1);
            mTouchpadSpeedPref.setShowSeekBarValue(true);
            mTouchpadSpeedPref.setUpdatesContinuously(true);
            mTouchpadSpeedPref.setOnPreferenceChangeListener((pref, newValue) -> {
                int speed = (Integer) newValue;
                InputSettings.setTouchpadPointerSpeed(requireContext(), speed);
                return true;
            });
        }

        if (mTouchpadTapPref != null) {
            mTouchpadTapPref.setOnPreferenceChangeListener((pref, newValue) -> {
                InputSettings.setTouchpadTapToClick(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadRightClickZonePref != null) {
            mTouchpadRightClickZonePref.setOnPreferenceChangeListener((pref, newValue) -> {
                InputSettings.setTouchpadRightClickZone(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadNaturalPref != null) {
            mTouchpadNaturalPref.setOnPreferenceChangeListener((pref, newValue) -> {
                InputSettings.setTouchpadNaturalScrolling(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadAccelPref != null) {
            mTouchpadAccelPref.setOnPreferenceChangeListener((pref, newValue) -> {
                InputSettings.setTouchpadAccelerationEnabled(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadAutosleepPref != null) {
            mTouchpadAutosleepPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setTouchpadAutosleep(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        Preference moreTouchpadPref = findPreference(KEY_TOUCHPAD_MORE);
        if (moreTouchpadPref != null) {
            moreTouchpadPref.setOnPreferenceClickListener(pref -> {
                openSystemTouchpadSettings();
                return true;
            });
        }

        if (mRgbModePref != null) {
            mRgbModePref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            mRgbModePref.setOnPreferenceChangeListener((pref, newValue) -> {
                try {
                    int mode = Integer.parseInt((String) newValue);
                    KeyboardController.setRgbMode(requireContext(), mode);
                    syncRgbPreferences(requireContext());
                    return true;
                } catch (NumberFormatException ignored) {
                    return false;
                }
            });
        }

        if (mRgbPresetPref != null) {
            mRgbPresetPref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            mRgbPresetPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setRgbPreset(requireContext(), (String) newValue);
                syncRgbPreferences(requireContext());
                return true;
            });
        }

        setupRgbChannelSeekBar(mRgbRedPref, KeyboardController.PREF_RGB_RED);
        setupRgbChannelSeekBar(mRgbGreenPref, KeyboardController.PREF_RGB_GREEN);
        setupRgbChannelSeekBar(mRgbBluePref, KeyboardController.PREF_RGB_BLUE);

        if (mRgbBrightnessPref != null) {
            mRgbBrightnessPref.setMin(0);
            mRgbBrightnessPref.setMax(255);
            mRgbBrightnessPref.setSeekBarIncrement(5);
            mRgbBrightnessPref.setShowSeekBarValue(true);
            mRgbBrightnessPref.setUpdatesContinuously(false);
            mRgbBrightnessPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setRgbBrightness(requireContext(), (Integer) newValue);
                syncRgbPreferences(requireContext());
                return true;
            });
        }

        if (mRgbSpeedPref != null) {
            mRgbSpeedPref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            mRgbSpeedPref.setOnPreferenceChangeListener((pref, newValue) -> {
                try {
                    int period = Integer.parseInt((String) newValue);
                    KeyboardController.setRgbSpeed(requireContext(), period);
                    return true;
                } catch (NumberFormatException ignored) {
                    return false;
                }
            });
        }

        if (mBacklightLevelPref != null) {
            mBacklightLevelPref.setSummaryProvider(
                    ListPreference.SimpleSummaryProvider.getInstance());
            mBacklightLevelPref.setOnPreferenceChangeListener((pref, newValue) -> {
                try {
                    int level = Integer.parseInt((String) newValue);
                    KeyboardController.setBacklightLevel(requireContext(), level);
                    syncRgbPreferences(requireContext());
                } catch (NumberFormatException ignored) {
                    return false;
                }
                return true;
            });
        }

        if (mBacklightRecoverPref != null) {
            mBacklightRecoverPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setBacklightRecover(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mFnLockPref != null) {
            mFnLockPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setFnLock(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mLedSyncPref != null) {
            mLedSyncPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setLedSyncEnabled(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mFnQPref != null) {
            mFnQPref.setOnPreferenceChangeListener((pref, newValue) -> {
                boolean enabled = (Boolean) newValue;
                Settings.Secure.putIntForUser(
                        requireContext().getContentResolver(),
                        PenButtonActions.KEY_FNQ_THERMAL_ENABLED,
                        enabled ? 1 : 0,
                        ActivityManager.getCurrentUser());
                return true;
            });
        }
    }

    private void setupRgbChannelSeekBar(SeekBarPreference pref, String prefKey) {
        if (pref == null) {
            return;
        }
        pref.setMin(0);
        pref.setMax(255);
        pref.setSeekBarIncrement(5);
        pref.setShowSeekBarValue(true);
        pref.setUpdatesContinuously(false);
        pref.setOnPreferenceChangeListener((p, newValue) -> {
            KeyboardController.setRgbCustomChannel(requireContext(), prefKey, (Integer) newValue);
            syncRgbPreferences(requireContext());
            return true;
        });
    }

    private void syncRgbPreferences(Context context) {
        int mode = KeyboardController.getRgbMode(context);
        boolean colorActive = mode != KeyboardController.RGB_MODE_OFF
                && mode != KeyboardController.RGB_MODE_RAINBOW;
        boolean speedActive = mode == KeyboardController.RGB_MODE_BREATHE
                || mode == KeyboardController.RGB_MODE_RAINBOW
                || mode == KeyboardController.RGB_MODE_FLASH
                || mode == KeyboardController.RGB_MODE_BLINK;
        if (mRgbModePref != null) {
            mRgbModePref.setValue(Integer.toString(mode));
        }
        if (mRgbPresetPref != null) {
            mRgbPresetPref.setValue(KeyboardController.getRgbPreset(context));
            mRgbPresetPref.setEnabled(colorActive);
        }
        if (mRgbRedPref != null) {
            mRgbRedPref.setValue(KeyboardController.getRgbRed(context));
            mRgbRedPref.setEnabled(colorActive);
        }
        if (mRgbGreenPref != null) {
            mRgbGreenPref.setValue(KeyboardController.getRgbGreen(context));
            mRgbGreenPref.setEnabled(colorActive);
        }
        if (mRgbBluePref != null) {
            mRgbBluePref.setValue(KeyboardController.getRgbBlue(context));
            mRgbBluePref.setEnabled(colorActive);
        }
        if (mRgbBrightnessPref != null) {
            mRgbBrightnessPref.setValue(KeyboardController.getRgbBrightness(context));
            mRgbBrightnessPref.setEnabled(mode != KeyboardController.RGB_MODE_OFF);
        }
        if (mRgbSpeedPref != null) {
            mRgbSpeedPref.setValue(Integer.toString(KeyboardController.getRgbSpeed(context)));
            mRgbSpeedPref.setEnabled(speedActive);
        }
        if (mBacklightLevelPref != null) {
            mBacklightLevelPref.setValue(
                    Integer.toString(KeyboardController.getBacklightLevel(context)));
        }
    }

    @Override
    public void onResume() {
        super.onResume();
        final Context context = requireContext();
        if (mDockStatusPref != null) {
            mDockStatusPref.setSummary(KeyboardController.isPogoKeyboardConnected(context)
                    ? R.string.keyboard_status_connected
                    : R.string.keyboard_status_disconnected);
        }
        if (mLidSleepPref != null) {
            mLidSleepPref.setChecked(KeyboardController.isLidSleepEnabled(context));
        }
        if (mLidSleepPref != null) {
            mLidSleepPref.setOnPreferenceChangeListener((pref, newValue) -> {
                KeyboardController.setLidSleepEnabled(requireContext(), (Boolean) newValue);
                return true;
            });
        }

        if (mTouchpadPref != null) {
            mTouchpadPref.setChecked(KeyboardController.isTouchpadEnabled(context));
        }
        if (mTouchpadSpeedPref != null) {
            mTouchpadSpeedPref.setValue(InputSettings.getTouchpadPointerSpeed(context));
        }
        if (mTouchpadTapPref != null) {
            mTouchpadTapPref.setChecked(InputSettings.useTouchpadTapToClick(context));
        }
        if (mTouchpadRightClickZonePref != null) {
            mTouchpadRightClickZonePref.setChecked(
                    InputSettings.useTouchpadRightClickZone(context));
        }
        if (mTouchpadNaturalPref != null) {
            mTouchpadNaturalPref.setChecked(InputSettings.useTouchpadNaturalScrolling(context));
        }
        if (mTouchpadAccelPref != null) {
            mTouchpadAccelPref.setChecked(InputSettings.isTouchpadAccelerationEnabled(context));
        }
        if (mTouchpadAutosleepPref != null) {
            mTouchpadAutosleepPref.setChecked(
                    KeyboardController.isTouchpadAutosleepEnabled(context));
        }
        syncRgbPreferences(context);
        if (mBacklightRecoverPref != null) {
            mBacklightRecoverPref.setChecked(KeyboardController.isBacklightRecoverEnabled(context));
        }
        if (mFnLockPref != null) {
            mFnLockPref.setChecked(KeyboardController.isFnLockEnabled(context));
        }
        if (mLedSyncPref != null) {
            mLedSyncPref.setChecked(KeyboardController.isLedSyncEnabled(context));
        }
        if (mFnQPref != null) {
            boolean fnq = Settings.Secure.getIntForUser(
                    context.getContentResolver(),
                    PenButtonActions.KEY_FNQ_THERMAL_ENABLED,
                    1,
                    ActivityManager.getCurrentUser()) != 0;
            mFnQPref.setChecked(fnq);
        }
    }

    private void openSystemTouchpadSettings() {
        Intent intent = new Intent();
        intent.setComponent(new ComponentName(
                "com.android.settings",
                "com.android.settings.SubSettings"));
        intent.putExtra(":settings:show_fragment",
                "com.android.settings.inputmethod.TouchpadSettingFragment");
        try {
            startActivity(intent);
        } catch (ActivityNotFoundException | SecurityException e) {
            Log.w(TAG, "TouchpadSettingFragment unavailable, falling back to input settings", e);
            try {
                startActivity(new Intent(Settings.ACTION_INPUT_METHOD_SETTINGS));
            } catch (ActivityNotFoundException ignored) {
                // No-op
            }
        }
    }

    // Legacy static delegates kept for callers referencing KeyboardSettingsFragment directly.
    public static boolean isPogoKeyboardConnected(Context context) {
        return KeyboardController.isPogoKeyboardConnected(context);
    }

    public static boolean isTouchpadEnabled(Context context) {
        return KeyboardController.isTouchpadEnabled(context);
    }

    public static void setTouchpadEnabled(Context context, boolean enabled) {
        KeyboardController.setTouchpadEnabled(context, enabled);
    }

    public static boolean toggleTouchpad(Context context) {
        return KeyboardController.toggleTouchpad(context);
    }
}
