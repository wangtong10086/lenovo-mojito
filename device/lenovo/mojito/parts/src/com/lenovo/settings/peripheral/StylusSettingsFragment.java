/*
 * SPDX-FileCopyrightText: 2024 Paranoid Android
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.ContentResolver;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.provider.Settings;
import android.text.TextUtils;

import androidx.preference.ListPreference;
import androidx.preference.Preference;
import androidx.preference.PreferenceManager;
import androidx.preference.SeekBarPreference;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import com.lenovo.settings.R;

public class StylusSettingsFragment extends SettingsBasePreferenceFragment implements
        SharedPreferences.OnSharedPreferenceChangeListener,
        StylusPopupController.LiveStateListener,
        PenHapticController.LiveStateListener {

    private static final String KEY_BT_STATUS = "stylus_bt_status";
    private static final String KEY_CHARGING_STATUS = "stylus_wireless_charging_status";
    private static final String KEY_TDDI_STATUS = "stylus_tddi_status";
    private static final String KEY_HAPTIC_STATUS = "stylus_haptic_status";

    private SharedPreferences mStylusPreference;
    private Preference mBtStatusPref;
    private Preference mChargingStatusPref;
    private Preference mTddiStatusPref;
    private Preference mHapticStatusPref;
    private SwitchPreferenceCompat mHapticFeedbackPref;
    private SwitchPreferenceCompat mHapticSoundPref;
    private ListPreference mHapticBrushPref;
    private SeekBarPreference mHapticLevelPref;

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.stylus_settings, rootKey);

        mStylusPreference = PreferenceManager.getDefaultSharedPreferences(requireContext());
        mBtStatusPref = findPreference(KEY_BT_STATUS);
        mChargingStatusPref = findPreference(KEY_CHARGING_STATUS);
        mTddiStatusPref = findPreference(KEY_TDDI_STATUS);
        mHapticStatusPref = findPreference(KEY_HAPTIC_STATUS);

        SwitchPreferenceCompat switchPref = findPreference(PenUtilsService.STYLUS_KEY);
        if (switchPref != null) {
            switchPref.setChecked(mStylusPreference.getBoolean(PenUtilsService.STYLUS_KEY, true));
        }

        ListPreference penTypePref = findPreference(PenUtilsService.STYLUS_PEN_TYPE_KEY);
        if (penTypePref != null) {
            penTypePref.setValue(mStylusPreference.getString(
                    PenUtilsService.STYLUS_PEN_TYPE_KEY, PenUtilsService.PEN_TYPE_PRO_2));
            penTypePref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
        }

        SwitchPreferenceCompat wakeupPref = findPreference(PenUtilsService.STYLUS_WAKEUP_KEY);
        if (wakeupPref != null) {
            wakeupPref.setChecked(
                    mStylusPreference.getBoolean(PenUtilsService.STYLUS_WAKEUP_KEY, true));
        }

        SwitchPreferenceCompat popupPref = findPreference(StylusPopupController.PREF_POPUP_ENABLED);
        if (popupPref != null) {
            popupPref.setChecked(
                    mStylusPreference.getBoolean(StylusPopupController.PREF_POPUP_ENABLED, true));
        }

        ListPreference refreshRatePref = findPreference(PenUtilsService.STYLUS_REFRESH_RATE_KEY);
        if (refreshRatePref != null) {
            refreshRatePref.setValue(mStylusPreference.getString(
                    PenUtilsService.STYLUS_REFRESH_RATE_KEY,
                    PenUtilsService.PEN_REFRESH_RATE_AUTO));
            refreshRatePref.setSummaryProvider(
                    ListPreference.SimpleSummaryProvider.getInstance());
        }

        // Realistic writing haptics controls backed directly by stock Settings.Global keys.
        mHapticFeedbackPref = findPreference(PenHapticController.SETTING_HAPTIC_FEEDBACK);
        mHapticSoundPref = findPreference(PenHapticController.SETTING_HAPTIC_SOUND);
        mHapticBrushPref = findPreference(PenHapticController.SETTING_HAPTIC_BRUSH);
        mHapticLevelPref = findPreference(PenHapticController.SETTING_HAPTIC_LEVEL);

        if (mHapticFeedbackPref != null) {
            mHapticFeedbackPref.setOnPreferenceChangeListener((pref, newValue) -> {
                boolean enabled = Boolean.TRUE.equals(newValue);
                PenHapticController.setFeedbackEnabled(requireContext(), enabled);
                updateHapticControlsEnabled(enabled);
                if (enabled) {
                    PenHapticController.playPreviewImpact(PenHapticController.IMP_HAPTIC_ENABLED);
                }
                return true;
            });
        }

        if (mHapticSoundPref != null) {
            mHapticSoundPref.setOnPreferenceChangeListener((pref, newValue) -> {
                boolean enabled = Boolean.TRUE.equals(newValue);
                PenHapticController.setSoundEnabled(requireContext(), enabled);
                return true;
            });
        }

        if (mHapticBrushPref != null) {
            mHapticBrushPref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            mHapticBrushPref.setOnPreferenceChangeListener((pref, newValue) -> {
                try {
                    int brushId = Integer.parseInt((String) newValue);
                    PenHapticController.setDefaultBrush(requireContext(), brushId);
                    PenHapticController.playPreviewImpact(PenHapticController.IMP_BRUSH_CHANGE);
                } catch (NumberFormatException ignored) {
                    // Ignore invalid value
                }
                return true;
            });
        }

        if (mHapticLevelPref != null) {
            mHapticLevelPref.setOnPreferenceChangeListener((pref, newValue) -> {
                int level = (newValue instanceof Integer) ? (Integer) newValue
                        : PenHapticController.DEFAULT_LEVEL;
                PenHapticController.setLevel(requireContext(), level);
                PenHapticController.playPreviewImpact(PenHapticController.IMP_CLICK, level);
                return true;
            });
        }

        // PenKeyHandler runs inside system_server, so button actions live in Settings.Secure.
        ContentResolver resolver = requireContext().getContentResolver();
        int userId = ActivityManager.getCurrentUser();
        for (String key : PenButtonActions.ALL_PEN_SETTING_KEYS) {
            ListPreference actionPref = findPreference(key);
            if (actionPref == null) {
                continue;
            }
            String action = Settings.Secure.getStringForUser(resolver, key, userId);
            actionPref.setValue(action != null ? action : PenButtonActions.ACTION_NONE);
            actionPref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            actionPref.setOnPreferenceChangeListener((preference, newValue) -> {
                Settings.Secure.putStringForUser(
                        resolver, key, (String) newValue, ActivityManager.getCurrentUser());
                return true;
            });
        }

        syncHapticPrefsFromSettings();
        renderLiveState(StylusPopupController.getLatestState());
        renderHapticState(PenHapticController.getLatestState());
    }

    @Override
    public void onResume() {
        super.onResume();
        mStylusPreference.registerOnSharedPreferenceChangeListener(this);
        StylusPopupController.addStateListener(this);
        PenHapticController.addStateListener(this);
        ListPreference refreshRatePref = findPreference(PenUtilsService.STYLUS_REFRESH_RATE_KEY);
        if (refreshRatePref != null) {
            refreshRatePref.setValue(mStylusPreference.getString(
                    PenUtilsService.STYLUS_REFRESH_RATE_KEY,
                    PenUtilsService.PEN_REFRESH_RATE_AUTO));
        }
        syncHapticPrefsFromSettings();
        renderLiveState(StylusPopupController.getLatestState());
        renderHapticState(PenHapticController.getLatestState());
        StylusPopupController.requestCachedUEventState(requireContext());
    }

    @Override
    public void onPause() {
        PenHapticController.removeStateListener(this);
        StylusPopupController.removeStateListener(this);
        mStylusPreference.unregisterOnSharedPreferenceChangeListener(this);
        super.onPause();
    }

    @Override
    public void onSharedPreferenceChanged(SharedPreferences sharedPreference, String key) {
        if (PenUtilsService.STYLUS_REFRESH_RATE_KEY.equals(key)) {
            ListPreference refreshRatePref =
                    findPreference(PenUtilsService.STYLUS_REFRESH_RATE_KEY);
            if (refreshRatePref != null) {
                refreshRatePref.setValue(sharedPreference.getString(
                        PenUtilsService.STYLUS_REFRESH_RATE_KEY,
                        PenUtilsService.PEN_REFRESH_RATE_AUTO));
            }
        }
    }

    @Override
    public void onStylusLiveStateChanged(StylusPopupController.StylusLiveState state) {
        Activity activity = getActivity();
        if (activity == null || !isAdded()) {
            return;
        }
        activity.runOnUiThread(() -> {
            if (isAdded()) {
                renderLiveState(state);
            }
        });
    }

    @Override
    public void onHapticLiveStateChanged(PenHapticController.HapticLiveState state) {
        Activity activity = getActivity();
        if (activity == null || !isAdded()) {
            return;
        }
        activity.runOnUiThread(() -> {
            if (isAdded()) {
                renderHapticState(state);
            }
        });
    }

    private void syncHapticPrefsFromSettings() {
        boolean feedback = PenHapticController.isFeedbackEnabled(requireContext());
        boolean sound = PenHapticController.isSoundEnabled(requireContext());
        int brush = PenHapticController.getDefaultBrush(requireContext());
        int level = PenHapticController.getLevel(requireContext());
        if (mHapticFeedbackPref != null) {
            mHapticFeedbackPref.setChecked(feedback);
        }
        if (mHapticSoundPref != null) {
            mHapticSoundPref.setChecked(sound);
        }
        if (mHapticBrushPref != null) {
            mHapticBrushPref.setValue(Integer.toString(brush));
        }
        if (mHapticLevelPref != null) {
            mHapticLevelPref.setValue(level);
        }
        updateHapticControlsEnabled(feedback);
    }

    private void updateHapticControlsEnabled(boolean enabled) {
        if (mHapticSoundPref != null) {
            mHapticSoundPref.setEnabled(enabled);
        }
        if (mHapticBrushPref != null) {
            mHapticBrushPref.setEnabled(enabled);
        }
        if (mHapticLevelPref != null) {
            mHapticLevelPref.setEnabled(enabled);
        }
    }

    private void renderHapticState(PenHapticController.HapticLiveState state) {
        if (mHapticStatusPref == null || state == null) {
            return;
        }
        if (!state.feedbackEnabled) {
            mHapticStatusPref.setSummary(R.string.stylus_haptic_status_disabled);
        } else if (state.isReady()) {
            String brushName = resolveBrushLabel(state.brushId);
            mHapticStatusPref.setSummary(getString(
                    R.string.stylus_haptic_status_ready, brushName, state.level));
        } else {
            mHapticStatusPref.setSummary(R.string.stylus_haptic_status_disconnected);
        }
    }

    private String resolveBrushLabel(int brushId) {
        switch (brushId) {
            case PenHapticController.WAVE_BALLPEN:
                return getString(R.string.stylus_haptic_brush_ballpoint);
            case PenHapticController.WAVE_CHISEL_MARKER:
                return getString(R.string.stylus_haptic_brush_marker);
            case PenHapticController.WAVE_LENOVO_BRUSH:
                return getString(R.string.stylus_haptic_brush_brush);
            case PenHapticController.WAVE_ART_PEN:
                return getString(R.string.stylus_haptic_brush_art);
            case PenHapticController.WAVE_FINE_MARKER:
                return getString(R.string.stylus_haptic_brush_fine_marker);
            case PenHapticController.WAVE_CALLIGRAPHY:
                return getString(R.string.stylus_haptic_brush_calligraphy);
            case PenHapticController.WAVE_PAINT:
                return getString(R.string.stylus_haptic_brush_paint);
            case PenHapticController.WAVE_PENCIL:
            default:
                return getString(R.string.stylus_haptic_brush_pencil);
        }
    }

    private void renderLiveState(StylusPopupController.StylusLiveState state) {
        if (state == null) {
            return;
        }
        if (mBtStatusPref != null) {
            if (state.btConnected) {
                String name = !TextUtils.isEmpty(state.btPenName)
                        ? state.btPenName
                        : getString(R.string.stylus_pen_type_pro_2);
                if (state.bleBatteryPct > 0 && state.bleBatteryPct <= 100) {
                    mBtStatusPref.setSummary(getString(
                            R.string.stylus_bt_status_connected_pct, name, state.bleBatteryPct));
                } else {
                    mBtStatusPref.setSummary(getString(R.string.stylus_bt_status_connected, name));
                }
            } else {
                mBtStatusPref.setSummary(R.string.stylus_bt_status_disconnected);
            }
        }

        if (mChargingStatusPref != null) {
            if (state.misaligned) {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_misaligned);
            } else if (!state.docked) {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_idle);
            } else if ("Hot_Notcharging".equalsIgnoreCase(state.chargingState)
                    || "Cold_Notcharging".equalsIgnoreCase(state.chargingState)) {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_temp_fault);
            } else if ("Full".equalsIgnoreCase(state.chargingState)
                    || state.dockBatteryPct == 100) {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_full);
            } else if (state.dockBatteryPct > 0 && state.dockBatteryPct <= 100) {
                mChargingStatusPref.setSummary(getString(
                        R.string.stylus_charging_status_charging, state.dockBatteryPct + "%"));
            } else if ("Charging".equalsIgnoreCase(state.chargingState)) {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_charging_generic);
            } else {
                mChargingStatusPref.setSummary(R.string.stylus_charging_status_docked);
            }
        }

        if (mTddiStatusPref != null) {
            if (state.penWritingActive) {
                mTddiStatusPref.setSummary(R.string.stylus_tddi_status_active_120);
            } else if (state.docked) {
                mTddiStatusPref.setSummary(R.string.stylus_tddi_status_docked_144);
            } else {
                mTddiStatusPref.setSummary(R.string.stylus_tddi_status_standby_144);
            }
        }
    }
}
