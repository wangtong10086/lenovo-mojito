/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.battery;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.widget.Toast;

import androidx.preference.ListPreference;
import androidx.preference.Preference;
import androidx.preference.PreferenceManager;
import androidx.preference.SwitchPreferenceCompat;

import com.android.settingslib.widget.SettingsBasePreferenceFragment;
import com.lenovo.settings.R;

public class BypassChargingSettingsFragment extends SettingsBasePreferenceFragment implements
        Preference.OnPreferenceChangeListener, SharedPreferences.OnSharedPreferenceChangeListener {
    private SwitchPreferenceCompat mManual;
    private ListPreference mLimit;

    @Override
    public void onCreatePreferences(Bundle savedInstanceState, String rootKey) {
        setPreferencesFromResource(R.xml.bypass_charging_settings, rootKey);
        mManual = findPreference("bypass_charging_switch");
        mLimit = findPreference(BypassChargingManager.PREF_CHARGE_LIMIT);
        mManual.setOnPreferenceChangeListener(this);
        mLimit.setOnPreferenceChangeListener(this);
        mLimit.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
    }

    @Override
    public void onResume() {
        super.onResume();
        PreferenceManager.getDefaultSharedPreferences(requireContext())
                .registerOnSharedPreferenceChangeListener(this);
        updateState();
    }

    @Override
    public void onPause() {
        PreferenceManager.getDefaultSharedPreferences(requireContext())
                .unregisterOnSharedPreferenceChangeListener(this);
        super.onPause();
    }

    @Override
    public void onSharedPreferenceChanged(SharedPreferences prefs, String key) {
        if (BypassChargingManager.isPolicyKey(key)) updateState();
    }

    @Override
    public boolean onPreferenceChange(Preference preference, Object newValue) {
        Context context = requireContext();
        boolean manual = BypassChargingManager.manual(context);
        int limit = BypassChargingManager.limit(context);
        if (preference == mManual && newValue instanceof Boolean) {
            manual = (Boolean) newValue;
        } else if (preference == mLimit && newValue instanceof String) {
            try {
                limit = Integer.parseInt((String) newValue);
            } catch (NumberFormatException e) {
                return false;
            }
        } else {
            return false;
        }
        if (BypassChargingManager.configure(context, manual, limit)) return true;
        Toast.makeText(context, R.string.bypass_charging_error, Toast.LENGTH_SHORT).show();
        return false;
    }

    private void updateState() {
        Context context = requireContext();
        boolean manual = BypassChargingManager.manual(context);
        int active = BypassChargingManager.owner(context);
        mManual.setChecked(manual);
        mManual.setSummary(!manual && active > 0
                ? getString(R.string.bypass_active_limit_summary, active)
                : getString(R.string.bypass_charging_summary));
        mLimit.setValue(Integer.toString(BypassChargingManager.limit(context)));
    }
}
