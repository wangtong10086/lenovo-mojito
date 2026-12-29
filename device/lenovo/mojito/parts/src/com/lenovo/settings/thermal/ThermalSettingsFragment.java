/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.thermal;

import android.os.Bundle;
import android.widget.Toast;

import androidx.preference.ListPreference;
import androidx.preference.Preference;

import com.android.settingslib.widget.SettingsBasePreferenceFragment;

import com.lenovo.settings.R;

public class ThermalSettingsFragment extends SettingsBasePreferenceFragment implements
        Preference.OnPreferenceChangeListener {

    private ListPreference mProfilePreference;

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.thermal_settings, rootKey);

        mProfilePreference = findPreference(ThermalProfileManager.PREF_THERMAL_PROFILE);
        if (mProfilePreference != null) {
            mProfilePreference.setSummaryProvider(
                    ListPreference.SimpleSummaryProvider.getInstance());
            mProfilePreference.setOnPreferenceChangeListener(this);
        }
    }

    @Override
    public void onResume() {
        super.onResume();
        if (mProfilePreference != null) {
            int current = ThermalProfileManager.readCurrentProfile(requireContext());
            mProfilePreference.setValue(String.valueOf(current));
        }
    }

    @Override
    public boolean onPreferenceChange(Preference preference, Object newValue) {
        if (preference != mProfilePreference || !(newValue instanceof String)) {
            return false;
        }
        try {
            int caseId = Integer.parseInt((String) newValue);
            if (!ThermalProfileManager.setProfile(requireContext(), caseId)) {
                Toast.makeText(requireContext(), R.string.thermal_profile_error,
                        Toast.LENGTH_SHORT).show();
                return false;
            }
            return true;
        } catch (NumberFormatException e) {
            return false;
        }
    }
}
