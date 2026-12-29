// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

/**
 * Pure-native per-app privacy management service
 * ("mojito_app_environment") for Lenovo Legion Y900 13 (TB522FU / mojito).
 *
 * <p>All methods carry explicit AIDL transaction IDs (= 1..17) so native C++ Binder
 * clients (cameraserver, audioserver) stay ABI-pinned to TRANSACTION_evaluateAccess
 * (FIRST_CALL_TRANSACTION + 16) across future extensions.
 */
interface IMojitoAppEnvironmentManager {
    /** Returns true when the native privacy service is active on this build. */
    boolean isEnabled() = 1;

    /** Returns a JSON summary of service state, policy count, audit count and service mode. */
    String getStatusJson() = 2;

    /** Lists all 25 tablet-scoped Resource enum names supported on mojito. */
    String[] listResources() = 3;

    /** Returns JSON policy state (effective rules + mock scene) for a package in userId. */
    String getPackagePolicyJson(int userId, String packageName) = 4;

    /** Sets one resource/operation rule (ALLOW, MOCK, DENY, ASK) with lifetime (ALWAYS, FOREGROUND, SESSION). */
    boolean setRule(int userId, String packageName, String resourceName,
            String operationName, String actionName, String lifetimeName) = 5;

    /** Applies a built-in or user template (applyMode: REPLACE or MERGE). */
    boolean applyTemplate(int userId, String packageName, String templateId, String applyMode) = 6;

    /** Resets a package back to default policy rules. */
    boolean resetPackage(int userId, String packageName) = 7;

    /** Lists available built-in and saved template IDs. */
    String[] listTemplates() = 8;

    /** Returns recent privacy enforcement audit events as a JSON array. */
    String getAuditLogJson(int maxEntries) = 9;

    /**
     * Evaluates SettingsProvider SSAID (ANDROID_ID) mediation for a calling UID/package.
     * Returns null for ALLOW/ASK, empty string for DENY, or 16-hex synthetic ID for MOCK.
     */
    String resolveAndroidIdForCaller(int callingUid, String callingPackage) = 10;

    /**
     * Evaluates SettingsProvider debug-settings mediation (adb_enabled / development_settings_enabled).
     * Returns true when caller should see hidden/disabled ("0") debug flags (MOCK or DENY).
     */
    boolean shouldHideDebugSettingsForCaller(int callingUid, String callingPackage) = 11;

    /**
     * Tier-2 mediator evaluation RPC for system providers, mainline APEX modules
     * (MediaProvider, Wifi, Bluetooth, Connectivity), and native media daemons
     * (cameraserver, audioserver).
     *
     * Returns: 0 = ALLOW, 1 = MOCK, 2 = DENY, 3 = ASK.
     */
    int evaluateAccess(int callingUid, String callingPackage,
            String resourceName, String operationName, String point) = 16;

    /** Lists sorted installed package names manageable by the Settings Privacy UI for userId. */
    String[] listManagedPackages(int userId) = 17;
}
