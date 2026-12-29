/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.lightring;

import android.os.Bundle;

import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity;

import com.lenovo.settings.R;

public class LightRingSettingsActivity extends CollapsingToolbarBaseActivity {

    private static final String TAG_LIGHTRING = "lightring_settings";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        setTitle(R.string.lightring_title);
        if (savedInstanceState == null) {
            getSupportFragmentManager().beginTransaction()
                    .replace(com.android.settingslib.collapsingtoolbar.R.id.content_frame,
                            new LightRingSettingsFragment(), TAG_LIGHTRING)
                    .commit();
        }
    }
}
