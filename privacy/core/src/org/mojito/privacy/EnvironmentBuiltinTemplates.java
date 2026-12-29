// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import org.mojito.privacy.EnvironmentTemplates.AppTemplate;
import org.mojito.privacy.EnvironmentTemplates.ScopeKind;
import org.mojito.privacy.EnvironmentTemplates.ScopeSelector;
import org.mojito.privacy.EnvironmentTemplates.ScopeTemplate;
import org.mojito.privacy.EnvironmentTemplates.TemplateRule;

/** Package-private immutable catalog of built-in app and scope environment templates. */
final class EnvironmentBuiltinTemplates {
    static final List<AppTemplate> APP_TEMPLATES = buildBuiltinAppTemplates();
    static final Map<String, AppTemplate> APP_BY_ID = indexAppTemplates(APP_TEMPLATES);
    static final List<ScopeTemplate> SCOPE_TEMPLATES = buildBuiltinScopeTemplates();
    static final Map<String, ScopeTemplate> SCOPE_BY_ID = indexScopeTemplates(SCOPE_TEMPLATES);

    private EnvironmentBuiltinTemplates() {}

    static final class RuleBuilder {
        private final Map<ResourceAccess, TemplateRule> rules = new LinkedHashMap<>();

        RuleBuilder set(Resource resource, TemplateRule rule) {
            for (Operation op : resource.operationsArray) {
                rules.put(ResourceAccess.of(resource, op), rule);
            }
            return this;
        }

        RuleBuilder set(Resource resource, Operation op, TemplateRule rule) {
            rules.put(ResourceAccess.of(resource, op), rule);
            return this;
        }

        RuleBuilder denyAll() {
            TemplateRule deny = TemplateRule.of(ResourceRule.Action.DENY);
            for (ResourceAccess access : ResourceAccess.ALL) {
                rules.put(access, deny);
            }
            return this;
        }

        Map<ResourceAccess, TemplateRule> build() {
            return Map.copyOf(rules);
        }
    }

    static List<AppTemplate> buildBuiltinAppTemplates() {
        TemplateRule allow = TemplateRule.of(ResourceRule.Action.ALLOW);
        TemplateRule allowFg = TemplateRule.of(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.FOREGROUND);
        TemplateRule ask = TemplateRule.of(ResourceRule.Action.ASK);
        TemplateRule mock = TemplateRule.of(ResourceRule.Action.MOCK);
        TemplateRule mediaAll = TemplateRule.withScope(ResourceRule.Action.ALLOW,
                ResourceRule.Lifetime.ALWAYS, EnvironmentTemplates.allFieldScopeEntries("MEDIA"));

        List<AppTemplate> list = new ArrayList<>();

        // 1. Standard Default (all ASK -> falls back cleanly to ROM/third-party default policy).
        RuleBuilder standard = new RuleBuilder();
        for (Resource r : Resource.ALL) {
            standard.set(r, ask);
        }
        list.add(new AppTemplate(
                "builtin:standard_default",
                "Standard Default",
                "Restore ROM default privacy rules for this app",
                true, 0L, 0L, standard.build(), Map.of()));

        // 2. Strict Privacy Isolation.
        RuleBuilder strict = new RuleBuilder().denyAll()
                .set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.LOCATION, Operation.READ, mock)
                .set(Resource.LOCATION, Operation.OBSERVE, mock)
                .set(Resource.WIFI_INFO, Operation.READ, mock)
                .set(Resource.WIFI_INFO, Operation.OBSERVE, mock)
                .set(Resource.BLUETOOTH_INFO, Operation.READ, mock)
                .set(Resource.BLUETOOTH_INFO, Operation.OBSERVE, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:strict_privacy",
                "Strict Privacy Isolation",
                "Keep network usable while mocking identifiers/location and blocking personal data, IPC, and capture",
                true, 0L, 0L, strict.build(), Map.of()));

        // 3. Offline Sandbox.
        RuleBuilder offline = new RuleBuilder().denyAll()
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:offline_sandbox",
                "Offline Sandbox",
                "Block all network, background execution, wireless metadata, personal data, and cross-app interaction",
                true, 0L, 0L, offline.build(), Map.of()));

        // 4. Social & Messaging.
        RuleBuilder social = new RuleBuilder().denyAll()
                .set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.CAMERA, Operation.USE, allowFg)
                .set(Resource.MICROPHONE, Operation.USE, allowFg)
                .set(Resource.MEDIA, Operation.READ, mediaAll)
                .set(Resource.MEDIA, Operation.WRITE, mediaAll)
                .set(Resource.MEDIA, Operation.OBSERVE, mediaAll)
                .set(Resource.LOCATION, Operation.READ, ask)
                .set(Resource.LOCATION, Operation.OBSERVE, ask)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.CLIPBOARD, Operation.READ, ask)
                .set(Resource.BLUETOOTH_INFO, Operation.READ, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.OBSERVE, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.CONNECT, allowFg)
                .set(Resource.WIFI_INFO, Operation.READ, mock)
                .set(Resource.WIFI_INFO, Operation.OBSERVE, mock)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:social_chat",
                "Social & Messaging",
                "Allow foreground camera/mic/Bluetooth and media sharing while isolating identifiers, app list, and personal records",
                true, 0L, 0L, social.build(), Map.of()));

        // 5. Navigation & Travel.
        RuleBuilder nav = new RuleBuilder().denyAll()
                .set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.LOCATION, Operation.READ, allowFg)
                .set(Resource.LOCATION, Operation.OBSERVE, allowFg)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.WIFI_INFO, Operation.READ, allowFg)
                .set(Resource.WIFI_INFO, Operation.OBSERVE, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.READ, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.OBSERVE, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.CONNECT, allowFg)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.CLIPBOARD, Operation.READ, ask)
                .set(Resource.CAMERA, Operation.USE, ask)
                .set(Resource.MICROPHONE, Operation.USE, ask)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:navigation_travel",
                "Maps & Navigation",
                "Allow foreground location, wireless positioning, Bluetooth audio, and sensors while isolating identity and personal data",
                true, 0L, 0L, nav.build(), Map.of()));

        // 6. Payment & Finance Compatibility.
        RuleBuilder finance = new RuleBuilder().denyAll()
                .set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.CAMERA, Operation.USE, allowFg)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.LOCATION, Operation.READ, ask)
                .set(Resource.LOCATION, Operation.OBSERVE, ask)
                .set(Resource.WIFI_INFO, Operation.READ, mock)
                .set(Resource.WIFI_INFO, Operation.OBSERVE, mock)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:payment_finance",
                "Finance & Banking",
                "Hide developer/ADB settings and app list, enable QR camera, and block clipboard and contacts snooping",
                true, 0L, 0L, finance.build(), Map.of()));

        // 7. Media & Camera.
        RuleBuilder media = new RuleBuilder().denyAll()
                .set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.MEDIA, Operation.READ, mediaAll)
                .set(Resource.MEDIA, Operation.WRITE, mediaAll)
                .set(Resource.MEDIA, Operation.OBSERVE, mediaAll)
                .set(Resource.CAMERA, Operation.USE, allowFg)
                .set(Resource.MICROPHONE, Operation.USE, allowFg)
                .set(Resource.BLUETOOTH_INFO, Operation.READ, allow)
                .set(Resource.BLUETOOTH_INFO, Operation.OBSERVE, allow)
                .set(Resource.BLUETOOTH_INFO, Operation.CONNECT, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.DEVICE_INFO, Operation.READ, mock)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, mock)
                .set(Resource.NATIVE_FILE_PROBE, Operation.READ, ask);
        list.add(new AppTemplate(
                "builtin:media_camera",
                "Media & Camera",
                "Allow media storage, camera, microphone, and Bluetooth audio while blocking location and personal records",
                true, 0L, 0L, media.build(), Map.of()));

        // 8. Trusted Daily App.
        RuleBuilder trusted = new RuleBuilder();
        for (Resource r : Resource.ALL) {
            trusted.set(r, ask);
        }
        trusted.set(Resource.NETWORK, Operation.CONNECT, allow)
                .set(Resource.BACKGROUND, Operation.RUN, allow)
                .set(Resource.NOTIFICATIONS, Operation.WRITE, allow)
                .set(Resource.SENSORS, Operation.READ, allow)
                .set(Resource.SENSORS, Operation.OBSERVE, allow)
                .set(Resource.LOCATION, Operation.READ, allowFg)
                .set(Resource.LOCATION, Operation.OBSERVE, allowFg)
                .set(Resource.WIFI_INFO, Operation.READ, allow)
                .set(Resource.WIFI_INFO, Operation.OBSERVE, allow)
                .set(Resource.BLUETOOTH_INFO, Operation.READ, allow)
                .set(Resource.BLUETOOTH_INFO, Operation.OBSERVE, allow)
                .set(Resource.BLUETOOTH_INFO, Operation.CONNECT, allow)
                .set(Resource.CAMERA, Operation.USE, allowFg)
                .set(Resource.MICROPHONE, Operation.USE, allowFg)
                .set(Resource.MEDIA, Operation.READ, mediaAll)
                .set(Resource.MEDIA, Operation.WRITE, mediaAll)
                .set(Resource.MEDIA, Operation.OBSERVE, mediaAll)
                .set(Resource.CLIPBOARD, Operation.READ, allow)
                .set(Resource.CLIPBOARD, Operation.WRITE, allow)
                .set(Resource.DEVICE_INFO, Operation.READ, allow)
                .set(Resource.DEBUG_SETTINGS, Operation.READ, mock)
                .set(Resource.PACKAGES, Operation.DISCOVER, allow);
        list.add(new AppTemplate(
                "builtin:trusted_daily",
                "Trusted Daily App",
                "Smooth daily compatibility with developer settings masked and sensitive personal/IPC/file controls kept on Ask",
                true, 0L, 0L, trusted.build(), Map.of()));

        return List.copyOf(list);
    }

    static List<ScopeTemplate> buildBuiltinScopeTemplates() {
        List<ScopeTemplate> list = new ArrayList<>();

        // 1. PACKAGES/DISCOVER
        list.add(builtinScope("builtin:scope:packages:self_only", "Self Only (Isolated)",
                "Hide all other apps (Mock package discovery)",
                ScopeKind.PACKAGES, "", ScopeSelector.SELF_ONLY_MOCK,
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:packages:all_visible", "All Visible Apps",
                "Allow standard Android package visibility without allowlist filtering",
                ScopeKind.PACKAGES, "", ScopeSelector.ALL_UNSCOPED,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:packages:google_core", "Google Core Services",
                "GMS, GSF, Play Store, and WebView packages",
                ScopeKind.PACKAGES, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.google.android.gms",
                        "com.google.android.gsf",
                        "com.android.vending",
                        "com.google.android.webview",
                        "com.android.webview")));
        list.add(builtinScope("builtin:scope:packages:xiaomi_core", "Xiaomi Core Suite",
                "Xiaomi Account, Market, Gallery, Camera, File Explorer, and Wallet",
                ScopeKind.PACKAGES, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.xiaomi.account",
                        "com.xiaomi.market",
                        "com.miui.gallery",
                        "com.miui.tsmclient",
                        "com.mipay.wallet",
                        "com.android.camera",
                        "com.android.fileexplorer")));
        list.add(builtinScope("builtin:scope:packages:payment_browsers", "Common Payments & Browsers",
                "WeChat, Alipay, UnionPay, Google/Mi Wallet, Chrome, and Jelly",
                ScopeKind.PACKAGES, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.tencent.mm",
                        "com.eg.android.AlipayGphone",
                        "com.unionpay",
                        "com.google.android.apps.walletnfcrel",
                        "com.mipay.wallet",
                        "com.android.chrome",
                        "org.lineageos.jelly")));

        // 2. IPC_PEERS (IPC/CALL & IPC/DELEGATE)
        list.add(builtinScope("builtin:scope:ipc:none_deny", "Block All App IPC",
                "Deny cross-app IPC peers",
                ScopeKind.IPC_PEERS, "", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:ipc:platform_brokers", "System Essential Brokers",
                "IntentResolver, DocumentsUI, PermissionController, Downloads, Media, and WebView",
                ScopeKind.IPC_PEERS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.android.intentresolver",
                        "com.android.documentsui",
                        "com.android.permissioncontroller",
                        "com.android.providers.downloads",
                        "com.android.providers.media.module",
                        "com.android.webview",
                        "com.google.android.webview")));
        list.add(builtinScope("builtin:scope:ipc:google_core", "Google Core Services",
                "Allow IPC with GMS, GSF, and Play Store",
                ScopeKind.IPC_PEERS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.google.android.gms",
                        "com.google.android.gsf",
                        "com.android.vending")));
        list.add(builtinScope("builtin:scope:ipc:xiaomi_wallet_suite", "Xiaomi Card & Account Suite",
                "Allow IPC with Xiaomi Wallet, TSM, NextPay, DigitalKey, and Xiaomi Account",
                ScopeKind.IPC_PEERS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.miui.tsmclient",
                        "com.miui.nextpay",
                        "com.mipay.wallet",
                        "com.xiaomi.digitalkey",
                        "com.xiaomi.account",
                        "com.unionpay.tsmservice.mi")));
        list.add(builtinScope("builtin:scope:ipc:common_share_pay", "Common Share & Payment Peers",
                "Allow IPC with WeChat, Alipay, Chrome, and Jelly",
                ScopeKind.IPC_PEERS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.tencent.mm",
                        "com.eg.android.AlipayGphone",
                        "com.android.chrome",
                        "org.lineageos.jelly")));

        // 3. SPECIAL_TARGETS (ACCESSIBILITY/USE & INPUT_METHOD/USE)
        list.add(builtinScope("builtin:scope:special:none_deny", "Deny Target Interaction",
                "Block acting on any target app",
                ScopeKind.SPECIAL_TARGETS, "", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:special:all_apps", "All Target Apps",
                "Allow acting on all target installations without scope restriction",
                ScopeKind.SPECIAL_TARGETS, "", ScopeSelector.ALL_UNSCOPED,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:special:system_ui_tools", "System Settings & Tools",
                "Limit interaction to Settings, Launcher, and DocumentsUI",
                ScopeKind.SPECIAL_TARGETS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.android.settings",
                        "com.android.launcher3",
                        "com.android.documentsui")));
        list.add(builtinScope("builtin:scope:special:browsers_messaging", "Browsers & Messaging Apps",
                "Limit interaction to common browsers and chat apps",
                ScopeKind.SPECIAL_TARGETS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.android.chrome",
                        "org.lineageos.jelly",
                        "com.tencent.mm",
                        "org.telegram.messenger",
                        "com.whatsapp",
                        "com.google.android.apps.messaging",
                        "com.android.messaging")));

        // 4. PROVIDER_FIELDS (all 6 personal-data domains)
        // CONTACTS
        list.add(builtinScope("builtin:scope:contacts:name_only", "Basic Name Only",
                "Expose only contact ID and display name without phone numbers or emails",
                ScopeKind.PROVIDER_FIELDS, "CONTACTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "field:_id", "field:contact_id", "field:display_name", "field:has_phone_number")));
        list.add(builtinScope("builtin:scope:contacts:name_and_phone", "Name & Phone Numbers",
                "Expose display name and primary phone/contact data columns (data1-data3)",
                ScopeKind.PROVIDER_FIELDS, "CONTACTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "field:_id", "field:contact_id", "field:raw_contact_id", "field:display_name",
                        "field:has_phone_number", "field:mimetype", "field:is_primary",
                        "field:is_super_primary", "field:data1", "field:data2", "field:data3")));
        list.add(builtinScope("builtin:scope:contacts:full_fields", "All Contact Fields",
                "Allow all standard Contacts schema columns",
                ScopeKind.PROVIDER_FIELDS, "CONTACTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                EnvironmentTemplates.allFieldScopeEntries("CONTACTS")));
        list.add(builtinScope("builtin:scope:contacts:deny", "Deny Contacts Access",
                "Deny this Contacts operation",
                ScopeKind.PROVIDER_FIELDS, "CONTACTS", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // CALENDAR
        list.add(builtinScope("builtin:scope:calendar:schedule_only", "Event Title & Time Only",
                "Expose event titles and start/end times without account metadata",
                ScopeKind.PROVIDER_FIELDS, "CALENDAR", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "field:_id", "field:calendar_id", "field:title",
                        "field:dtstart", "field:dtend", "field:eventTimezone")));
        list.add(builtinScope("builtin:scope:calendar:full_fields", "All Calendar Fields",
                "Allow all standard Calendar schema columns",
                ScopeKind.PROVIDER_FIELDS, "CALENDAR", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                EnvironmentTemplates.allFieldScopeEntries("CALENDAR")));
        list.add(builtinScope("builtin:scope:calendar:deny", "Deny Calendar Access",
                "Deny this Calendar operation",
                ScopeKind.PROVIDER_FIELDS, "CALENDAR", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // ACCOUNTS
        list.add(builtinScope("builtin:scope:accounts:identity_only", "Account Name & Type Only (No Tokens)",
                "Expose account name, type, and features while blocking auth tokens and creation",
                ScopeKind.PROVIDER_FIELDS, "ACCOUNTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "field:name", "field:type", "field:features")));
        list.add(builtinScope("builtin:scope:accounts:features_only", "Account Features Check Only",
                "Minimal scope compatible with ACCOUNTS/CALL feature queries",
                ScopeKind.PROVIDER_FIELDS, "ACCOUNTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("field:features")));
        list.add(builtinScope("builtin:scope:accounts:full_fields", "All Account Fields",
                "Allow all Accounts schema columns",
                ScopeKind.PROVIDER_FIELDS, "ACCOUNTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                EnvironmentTemplates.allFieldScopeEntries("ACCOUNTS")));
        list.add(builtinScope("builtin:scope:accounts:deny", "Deny Accounts Access",
                "Deny this Accounts operation",
                ScopeKind.PROVIDER_FIELDS, "ACCOUNTS", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // MEDIA
        Set<String> mediaMetadataOnly = new LinkedHashSet<>(EnvironmentTemplates.allFieldScopeEntries("MEDIA"));
        mediaMetadataOnly.remove("field:content");
        list.add(builtinScope("builtin:scope:media:metadata_only", "Media Metadata Only (No File Content)",
                "Expose filenames, MIME types, and timestamps without reading media file bytes",
                ScopeKind.PROVIDER_FIELDS, "MEDIA", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, mediaMetadataOnly));
        list.add(builtinScope("builtin:scope:media:full_with_content", "Full Media & File Content",
                "Allow all media metadata and content columns",
                ScopeKind.PROVIDER_FIELDS, "MEDIA", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                EnvironmentTemplates.allFieldScopeEntries("MEDIA")));
        list.add(builtinScope("builtin:scope:media:deny", "Deny Media Access",
                "Deny this Media operation",
                ScopeKind.PROVIDER_FIELDS, "MEDIA", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // 4b. PROVIDER_OBJECTS (generic dynamic selectors applicable to all 6 personal-data domains)
        list.add(builtinScope("builtin:scope:provider_objects:all_registered", "All Registered Records",
                "Select every currently registered record object for this app and domain",
                ScopeKind.PROVIDER_OBJECTS, "", ScopeSelector.ALL_REGISTERED_OBJECTS,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:provider_objects:clear_objects", "Clear Record Filter (Keep Fields)",
                "Remove individual record restrictions while preserving configured field columns",
                ScopeKind.PROVIDER_OBJECTS, "", ScopeSelector.CLEAR_OBJECTS,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:provider_objects:none_deny", "Deny Record Access",
                "Clear objects and deny this operation",
                ScopeKind.PROVIDER_OBJECTS, "", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // 5. FILE_OBJECTS (FILES/* & EXPORT/EXPORT)
        list.add(builtinScope("builtin:scope:files:all_held_compatible", "All Compatible Held Files",
                "Select all currently held registered file objects compatible with this operation",
                ScopeKind.FILE_OBJECTS, "", ScopeSelector.ALL_HELD_COMPATIBLE,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:files:none_deny", "Revoke All File Objects (Deny)",
                "Clear selected file objects and deny this operation",
                ScopeKind.FILE_OBJECTS, "", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        // 6. NOTIFICATIONS (READ & OBSERVE)
        list.add(builtinScope("builtin:scope:notifications:all_unscoped", "All Notifications",
                "Allow reading/observing all notifications without receipt restriction",
                ScopeKind.NOTIFICATIONS, "", ScopeSelector.ALL_UNSCOPED,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:notifications:live_only", "Current Live Notifications Only",
                "Snapshot all currently live notification receipts in this user",
                ScopeKind.NOTIFICATIONS, "", ScopeSelector.LIVE_NOTIFICATIONS,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of()));
        list.add(builtinScope("builtin:scope:notifications:messaging_sources", "Messaging App Notifications",
                "Select active notification receipts posted by common messaging and mail apps",
                ScopeKind.NOTIFICATIONS, "", ScopeSelector.NOTIFICATIONS_BY_SOURCE_PACKAGES,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of(
                        "com.tencent.mm",
                        "org.telegram.messenger",
                        "com.whatsapp",
                        "com.google.android.apps.messaging",
                        "com.android.messaging",
                        "com.google.android.gm")));
        list.add(builtinScope("builtin:scope:notifications:none_deny", "Deny Notifications Access",
                "Deny reading or observing notifications",
                ScopeKind.NOTIFICATIONS, "", ScopeSelector.NONE_DENY,
                ResourceRule.Action.DENY, ResourceRule.Lifetime.ALWAYS, Set.of()));

        return List.copyOf(list);
    }

    private static ScopeTemplate builtinScope(
            String id, String name, String desc, ScopeKind kind, String domain,
            ScopeSelector selector, ResourceRule.Action actionHint, ResourceRule.Lifetime lifetimeHint,
            Set<String> items) {
        return new ScopeTemplate(id, name, desc, true, kind, domain, selector,
                actionHint, lifetimeHint, items, "", -1, "", 0L, 0L);
    }

    private static Map<String, AppTemplate> indexAppTemplates(List<AppTemplate> templates) {
        Map<String, AppTemplate> map = new LinkedHashMap<>();
        for (AppTemplate tpl : templates) {
            if (map.put(tpl.id(), tpl) != null) {
                throw new AssertionError("Duplicate built-in app template ID: " + tpl.id());
            }
        }
        return Map.copyOf(map);
    }

    private static Map<String, ScopeTemplate> indexScopeTemplates(List<ScopeTemplate> templates) {
        Map<String, ScopeTemplate> map = new LinkedHashMap<>();
        for (ScopeTemplate tpl : templates) {
            if (map.put(tpl.id(), tpl) != null) {
                throw new AssertionError("Duplicate built-in scope template ID: " + tpl.id());
            }
        }
        return Map.copyOf(map);
    }
}
