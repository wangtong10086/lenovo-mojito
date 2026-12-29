/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.lightring;

import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import android.widget.Toast;

import com.lenovo.settings.R;

public class LightRingTileService extends TileService {

    @Override
    public void onStartListening() {
        super.onStartListening();
        updateTile();
    }

    @Override
    public void onClick() {
        super.onClick();
        if (!Aw22xxxController.isAvailable()) {
            Toast.makeText(this, R.string.lightring_error, Toast.LENGTH_SHORT).show();
            return;
        }
        Aw22xxxController.toggle(this);
        updateTile();
    }

    private void updateTile() {
        Tile tile = getQsTile();
        if (tile == null) {
            return;
        }
        if (!Aw22xxxController.isAvailable()) {
            tile.setState(Tile.STATE_UNAVAILABLE);
        } else {
            tile.setState(Aw22xxxController.isEnabled(this)
                    ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        }
        tile.updateTile();
    }
}
