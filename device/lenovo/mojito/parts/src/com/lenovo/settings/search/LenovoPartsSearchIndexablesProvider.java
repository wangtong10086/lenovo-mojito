/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.search;

import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_CLASS_NAME;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_ENTRIES;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_ICON_RESID;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_INTENT_ACTION;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_INTENT_TARGET_CLASS;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_INTENT_TARGET_PACKAGE;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_KEY;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_KEYWORDS;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_PAYLOAD;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_PAYLOAD_TYPE;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_RANK;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_SCREEN_TITLE;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_SUMMARY_OFF;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_SUMMARY_ON;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_TITLE;
import static android.provider.SearchIndexablesContract.COLUMN_INDEX_RAW_USER_ID;
import static android.provider.SearchIndexablesContract.INDEXABLES_RAW_COLUMNS;
import static android.provider.SearchIndexablesContract.INDEXABLES_XML_RES_COLUMNS;
import static android.provider.SearchIndexablesContract.NON_INDEXABLES_KEYS_COLUMNS;

import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.provider.SearchIndexablesProvider;

import com.lenovo.settings.R;
import com.lenovo.settings.battery.BypassChargingSettingsActivity;
import com.lenovo.settings.lightring.LightRingSettingsActivity;
import com.lenovo.settings.peripheral.KeyboardSettingsActivity;
import com.lenovo.settings.peripheral.StylusSettingsActivity;
import com.lenovo.settings.sound.dolby.DolbySettingsActivity;
import com.lenovo.settings.thermal.ThermalSettingsActivity;

/**
 * Exposes all LenovoParts hardware preference screens and key sub-settings to Android Settings
 * Search in both English and Simplified Chinese.
 */
public class LenovoPartsSearchIndexablesProvider extends SearchIndexablesProvider {

    private static final String PACKAGE_NAME = "com.lenovo.settings";

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor queryXmlResources(String[] projection) {
        return new MatrixCursor(INDEXABLES_XML_RES_COLUMNS);
    }

    @Override
    public Cursor queryRawData(String[] projection) {
        final Context context = getContext();
        final MatrixCursor cursor = new MatrixCursor(INDEXABLES_RAW_COLUMNS);
        if (context == null) {
            return cursor;
        }

        // 1. Stylus (Tab Pen Pro 2)
        addRow(cursor, context, "lenovo_stylus",
                R.string.stylus_title, R.string.stylus_entry_summary,
                R.string.stylus_title, R.string.stylus_search_keywords,
                R.drawable.ic_settings_stylus, StylusSettingsActivity.class);
        addRow(cursor, context, "lenovo_stylus_mode",
                R.string.stylus_switch_title, R.string.stylus_switch_summary,
                R.string.stylus_title, R.string.stylus_search_keywords,
                R.drawable.ic_settings_stylus, StylusSettingsActivity.class);
        addRow(cursor, context, "lenovo_stylus_model",
                R.string.stylus_pen_type_title, R.string.stylus_pen_type_summary,
                R.string.stylus_title, R.string.stylus_search_keywords,
                R.drawable.ic_settings_stylus, StylusSettingsActivity.class);
        addRow(cursor, context, "lenovo_stylus_wakeup",
                R.string.stylus_wakeup_title, R.string.stylus_wakeup_summary,
                R.string.stylus_title, R.string.stylus_search_keywords,
                R.drawable.ic_settings_stylus, StylusSettingsActivity.class);

        // 2. Pogo Keyboard & Touchpad (17EF:62DA)
        addRow(cursor, context, "lenovo_keyboard",
                R.string.keyboard_title, R.string.keyboard_entry_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);
        addRow(cursor, context, "lenovo_keyboard_touchpad_speed",
                R.string.keyboard_touchpad_speed_title, R.string.keyboard_touchpad_speed_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);
        addRow(cursor, context, "lenovo_keyboard_backlight",
                R.string.keyboard_backlight_title, R.string.keyboard_backlight_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);
        addRow(cursor, context, "lenovo_keyboard_fnlock",
                R.string.keyboard_fnlock_title, R.string.keyboard_fnlock_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);
        addRow(cursor, context, "lenovo_keyboard_led_sync",
                R.string.keyboard_led_sync_title, R.string.keyboard_led_sync_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);
        addRow(cursor, context, "lenovo_keyboard_lid_sleep",
                R.string.keyboard_lid_sleep_title, R.string.keyboard_lid_sleep_summary,
                R.string.keyboard_title, R.string.keyboard_search_keywords,
                R.drawable.ic_settings_keyboard, KeyboardSettingsActivity.class);

        // 3. Rear RGB Lightring
        addRow(cursor, context, "lenovo_lightring",
                R.string.lightring_title, R.string.lightring_enable_summary,
                R.string.lightring_title, R.string.lightring_search_keywords,
                R.drawable.ic_settings_lightring, LightRingSettingsActivity.class);

        // 4. Dolby Atmos
        addRow(cursor, context, "lenovo_dolby",
                R.string.dolby_title, R.string.dolby_master_summary,
                R.string.dolby_title, R.string.dolby_search_keywords,
                R.drawable.ic_settings_dolby, DolbySettingsActivity.class);

        // 5. Bypass Charging & Charge Limit
        addRow(cursor, context, "lenovo_bypass",
                R.string.bypass_settings_title, R.string.bypass_charging_summary,
                R.string.bypass_settings_title, R.string.bypass_search_keywords,
                R.drawable.ic_battery_bypass, BypassChargingSettingsActivity.class);

        // 6. Thermal & Performance Profile
        addRow(cursor, context, "lenovo_thermal",
                R.string.thermal_title, R.string.thermal_profile_summary,
                R.string.thermal_title, R.string.thermal_search_keywords,
                R.drawable.ic_settings_thermal, ThermalSettingsActivity.class);

        return cursor;
    }

    @Override
    public Cursor queryNonIndexableKeys(String[] projection) {
        return new MatrixCursor(NON_INDEXABLES_KEYS_COLUMNS);
    }

    private static void addRow(MatrixCursor cursor, Context context, String key,
            int titleRes, int summaryRes, int screenTitleRes, int keywordsRes,
            int iconRes, Class<?> targetActivity) {
        Object[] row = new Object[INDEXABLES_RAW_COLUMNS.length];
        row[COLUMN_INDEX_RAW_RANK] = 1;
        row[COLUMN_INDEX_RAW_TITLE] = context.getString(titleRes);
        row[COLUMN_INDEX_RAW_SUMMARY_ON] = context.getString(summaryRes);
        row[COLUMN_INDEX_RAW_SUMMARY_OFF] = null;
        row[COLUMN_INDEX_RAW_ENTRIES] = null;
        row[COLUMN_INDEX_RAW_KEYWORDS] = context.getString(keywordsRes);
        row[COLUMN_INDEX_RAW_SCREEN_TITLE] = context.getString(screenTitleRes);
        row[COLUMN_INDEX_RAW_CLASS_NAME] = null;
        row[COLUMN_INDEX_RAW_ICON_RESID] = iconRes;
        row[COLUMN_INDEX_RAW_INTENT_ACTION] = Intent.ACTION_MAIN;
        row[COLUMN_INDEX_RAW_INTENT_TARGET_PACKAGE] = PACKAGE_NAME;
        row[COLUMN_INDEX_RAW_INTENT_TARGET_CLASS] = targetActivity.getName();
        row[COLUMN_INDEX_RAW_KEY] = key;
        row[COLUMN_INDEX_RAW_USER_ID] = -1;
        row[COLUMN_INDEX_RAW_PAYLOAD_TYPE] = null;
        row[COLUMN_INDEX_RAW_PAYLOAD] = null;
        cursor.addRow(row);
    }
}
