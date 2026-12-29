/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.content.SharedPreferences;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

import androidx.preference.PreferenceManager;

import com.lenovo.settings.R;

public class StylusRefreshRateTileService extends TileService {

    private static final String LAST_MODE_KEY = "stylus_refresh_rate_last_limit";

    private SharedPreferences mPrefs;

    private final SharedPreferences.OnSharedPreferenceChangeListener mPrefsListener =
            (prefs, key) -> {
                if (PenUtilsService.STYLUS_REFRESH_RATE_KEY.equals(key)) {
                    updateTile();
                }
            };

    @Override
    public void onCreate() {
        super.onCreate();
        mPrefs = PreferenceManager.getDefaultSharedPreferences(this);
    }

    @Override
    public void onStartListening() {
        super.onStartListening();
        mPrefs.registerOnSharedPreferenceChangeListener(mPrefsListener);
        updateTile();
    }

    @Override
    public void onStopListening() {
        mPrefs.unregisterOnSharedPreferenceChangeListener(mPrefsListener);
        super.onStopListening();
    }

    @Override
    public void onClick() {
        super.onClick();
        String mode = getMode();
        if (PenUtilsService.PEN_REFRESH_RATE_OFF.equals(mode)) {
            String restore = mPrefs.getString(LAST_MODE_KEY, PenUtilsService.PEN_REFRESH_RATE_AUTO);
            if (PenUtilsService.PEN_REFRESH_RATE_OFF.equals(restore)) {
                restore = PenUtilsService.PEN_REFRESH_RATE_AUTO;
            }
            mPrefs.edit().putString(PenUtilsService.STYLUS_REFRESH_RATE_KEY, restore).apply();
        } else {
            mPrefs.edit()
                    .putString(LAST_MODE_KEY, mode)
                    .putString(PenUtilsService.STYLUS_REFRESH_RATE_KEY,
                            PenUtilsService.PEN_REFRESH_RATE_OFF)
                    .apply();
        }
        updateTile();
    }

    private String getMode() {
        return mPrefs.getString(
                PenUtilsService.STYLUS_REFRESH_RATE_KEY, PenUtilsService.PEN_REFRESH_RATE_AUTO);
    }

    private void updateTile() {
        Tile tile = getQsTile();
        if (tile == null) {
            return;
        }
        String mode = getMode();
        boolean active = !PenUtilsService.PEN_REFRESH_RATE_OFF.equals(mode);
        tile.setState(active ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        if (PenUtilsService.PEN_REFRESH_RATE_AUTO.equals(mode)) {
            tile.setSubtitle(getString(R.string.stylus_refresh_rate_tile_auto));
        } else if (PenUtilsService.PEN_REFRESH_RATE_120.equals(mode)
                || PenUtilsService.PEN_REFRESH_RATE_60.equals(mode)) {
            tile.setSubtitle(getString(R.string.stylus_refresh_rate_tile_limit, mode));
        } else {
            tile.setSubtitle(getString(R.string.stylus_refresh_rate_tile_off));
        }
        tile.updateTile();
    }
}
