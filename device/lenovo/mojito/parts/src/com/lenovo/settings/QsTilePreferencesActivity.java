/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.os.Bundle;

import com.lenovo.settings.battery.BypassChargingTileService;
import com.lenovo.settings.lightring.LightRingTileService;
import com.lenovo.settings.peripheral.StylusRefreshRateTileService;
import com.lenovo.settings.thermal.ThermalTileService;

/**
 * Single handler for {@link android.service.quicksettings.TileService#ACTION_QS_TILE_PREFERENCES}
 * within com.lenovo.settings, dispatching long-press from any of our 5 QS tiles to its settings.
 */
public class QsTilePreferencesActivity extends Activity {

    private static final String DOLBY_SETTINGS_CLS =
            "com.lenovo.settings.sound.dolby.DolbySettingsActivity";
    private static final String BYPASS_SETTINGS_CLS =
            "com.lenovo.settings.battery.BypassChargingSettingsActivity";
    private static final String STYLUS_SETTINGS_CLS =
            "com.lenovo.settings.peripheral.StylusSettingsActivity";
    private static final String LIGHTRING_SETTINGS_CLS =
            "com.lenovo.settings.lightring.LightRingSettingsActivity";
    private static final String THERMAL_SETTINGS_CLS =
            "com.lenovo.settings.thermal.ThermalSettingsActivity";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        ComponentName tile = getIntent().getParcelableExtra(
                Intent.EXTRA_COMPONENT_NAME, ComponentName.class);
        String tileClass = tile != null ? tile.getClassName() : null;
        String target;
        if (BypassChargingTileService.class.getName().equals(tileClass)) {
            target = BYPASS_SETTINGS_CLS;
        } else if (StylusRefreshRateTileService.class.getName().equals(tileClass)) {
            target = STYLUS_SETTINGS_CLS;
        } else if (LightRingTileService.class.getName().equals(tileClass)) {
            target = LIGHTRING_SETTINGS_CLS;
        } else if (ThermalTileService.class.getName().equals(tileClass)) {
            target = THERMAL_SETTINGS_CLS;
        } else {
            target = DOLBY_SETTINGS_CLS;
        }

        Intent intent = new Intent();
        intent.setClassName(getPackageName(), target);
        intent.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(intent);
        finish();
    }
}
