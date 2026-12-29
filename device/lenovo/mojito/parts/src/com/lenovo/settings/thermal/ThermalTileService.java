/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.thermal;

import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public class ThermalTileService extends TileService {

    @Override
    public void onStartListening() {
        super.onStartListening();
        updateTile();
    }

    @Override
    public void onClick() {
        super.onClick();
        ThermalProfileManager.cycleProfile(this);
        updateTile();
    }

    private void updateTile() {
        Tile tile = getQsTile();
        if (tile == null) {
            return;
        }
        int profile = ThermalProfileManager.readCurrentProfile(this);
        tile.setState(profile == ThermalProfileManager.CASE_BALANCED
                ? Tile.STATE_INACTIVE : Tile.STATE_ACTIVE);
        tile.setSubtitle(ThermalProfileManager.getProfileLabel(this, profile));
        tile.updateTile();
    }
}
