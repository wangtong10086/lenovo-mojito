/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.lightring;

import android.content.SharedPreferences;
import android.os.Bundle;
import android.widget.Toast;

import androidx.preference.ListPreference;
import androidx.preference.PreferenceManager;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import com.lenovo.settings.R;

public class LightRingSettingsFragment extends SettingsBasePreferenceFragment
        implements SharedPreferences.OnSharedPreferenceChangeListener {

    private SharedPreferences mPrefs;
    private SwitchPreferenceCompat mEnabledPref;
    private ListPreference mModePref;
    private ListPreference mBrightnessPref;
    private ListPreference mSpeedPref;
    private ListPreference mColorPref;

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.lightring_settings, rootKey);

        mPrefs = PreferenceManager.getDefaultSharedPreferences(requireContext());
        mEnabledPref = findPreference(Aw22xxxController.PREF_ENABLED);
        mModePref = findPreference(Aw22xxxController.PREF_MODE);
        mBrightnessPref = findPreference(Aw22xxxController.PREF_BRIGHTNESS);
        mSpeedPref = findPreference(Aw22xxxController.PREF_SPEED);
        mColorPref = findPreference(Aw22xxxController.PREF_COLOR);

        for (ListPreference pref : new ListPreference[]{
                mModePref, mBrightnessPref, mSpeedPref, mColorPref}) {
            if (pref != null) {
                pref.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
            }
        }
        updateEnabledStates();
    }

    @Override
    public void onResume() {
        super.onResume();
        mPrefs.registerOnSharedPreferenceChangeListener(this);
        if (mEnabledPref != null) {
            mEnabledPref.setChecked(Aw22xxxController.isEnabled(requireContext()));
        }
        updateEnabledStates();
    }

    @Override
    public void onPause() {
        mPrefs.unregisterOnSharedPreferenceChangeListener(this);
        super.onPause();
    }

    @Override
    public void onSharedPreferenceChanged(SharedPreferences prefs, String key) {
        if (!Aw22xxxController.PREF_ENABLED.equals(key)
                && !Aw22xxxController.PREF_MODE.equals(key)
                && !Aw22xxxController.PREF_BRIGHTNESS.equals(key)
                && !Aw22xxxController.PREF_SPEED.equals(key)
                && !Aw22xxxController.PREF_COLOR.equals(key)) {
            return;
        }

        updateEnabledStates();
        boolean enabled = prefs.getBoolean(Aw22xxxController.PREF_ENABLED, false);
        if (enabled) {
            if (!Aw22xxxController.isAvailable()) {
                Toast.makeText(requireContext(), R.string.lightring_error,
                        Toast.LENGTH_SHORT).show();
                return;
            }
            Aw22xxxController.applyFromPrefsAsync(requireContext());
        } else {
            Aw22xxxController.offAsync();
        }
    }

    private void updateEnabledStates() {
        boolean available = Aw22xxxController.isAvailable();
        boolean enabled = mPrefs.getBoolean(Aw22xxxController.PREF_ENABLED, false);
        int mode;
        try {
            mode = Integer.parseInt(mPrefs.getString(Aw22xxxController.PREF_MODE, "0"));
        } catch (NumberFormatException e) {
            mode = Aw22xxxController.MODE_SPIRAL;
        }

        if (mEnabledPref != null) {
            mEnabledPref.setEnabled(available);
        }
        if (mModePref != null) {
            mModePref.setEnabled(available && enabled);
        }
        if (mBrightnessPref != null) {
            mBrightnessPref.setEnabled(available && enabled);
        }
        if (mSpeedPref != null) {
            boolean usesSpeed = mode == Aw22xxxController.MODE_COLOR_CHANGE
                    || mode == Aw22xxxController.MODE_BREATHE;
            mSpeedPref.setEnabled(available && enabled && usesSpeed);
        }
        if (mColorPref != null) {
            boolean usesColor = mode != Aw22xxxController.MODE_SPIRAL;
            mColorPref.setEnabled(available && enabled && usesColor);
        }
    }
}
