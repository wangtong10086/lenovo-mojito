/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.battery;

import android.content.SharedPreferences;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import android.widget.Toast;

import androidx.preference.PreferenceManager;

import com.lenovo.settings.R;

public class BypassChargingTileService extends TileService implements
        SharedPreferences.OnSharedPreferenceChangeListener {
    @Override
    public void onStartListening() {
        super.onStartListening();
        PreferenceManager.getDefaultSharedPreferences(this)
                .registerOnSharedPreferenceChangeListener(this);
        updateTileUI();
    }

    @Override
    public void onStopListening() {
        PreferenceManager.getDefaultSharedPreferences(this)
                .unregisterOnSharedPreferenceChangeListener(this);
        super.onStopListening();
    }

    @Override
    public void onSharedPreferenceChanged(SharedPreferences prefs, String key) {
        if (BypassChargingManager.isPolicyKey(key)) updateTileUI();
    }

    @Override
    public void onClick() {
        super.onClick();
        if (!BypassChargingManager.configure(this, !BypassChargingManager.manual(this),
                BypassChargingManager.limit(this))) {
            Toast.makeText(this, R.string.bypass_charging_error, Toast.LENGTH_SHORT).show();
        }
        updateTileUI();
    }

    private void updateTileUI() {
        Tile tile = getQsTile();
        if (tile == null) return;
        boolean manual = BypassChargingManager.manual(this);
        int active = BypassChargingManager.owner(this);
        tile.setState(manual ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        tile.setSubtitle(!manual && active > 0
                ? getString(R.string.bypass_active_limit_summary, active) : null);
        tile.updateTile();
    }
}
