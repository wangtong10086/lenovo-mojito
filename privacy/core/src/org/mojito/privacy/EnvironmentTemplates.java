// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.io.IOException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Pattern;

/**
 * Immutable models, built-in catalogs, validation rules, and fail-closed persistence store for
 * full app-environment templates and secondary-list scope sub-templates.
 */
public final class EnvironmentTemplates {
    public static final String BUILTIN_PREFIX = "builtin:";
    public static final int MAX_CUSTOM_APP_TEMPLATES = 128;
    public static final int MAX_CUSTOM_SCOPE_TEMPLATES = 256;
    public static final int MAX_STORE_BYTES = 4 * 1024 * 1024;
    public static final int MAX_ID_LENGTH = 64;
    public static final int MAX_NAME_LENGTH = 64;
    public static final int MAX_DESCRIPTION_LENGTH = 256;
    public static final int MAX_SCOPE_ITEMS = 512;

    private static final Pattern ID_PATTERN = Pattern.compile("[a-z0-9][a-z0-9._:-]{0,63}");
    private static final Pattern PACKAGE_PATTERN = Pattern.compile("[A-Za-z0-9_]+(?:\\.[A-Za-z0-9_]+)*");
    private static final Pattern FIELD_PATTERN = Pattern.compile("field:[A-Za-z_][A-Za-z0-9_]*");

    public static final Set<Resource> PERSONAL_DATA_RESOURCES = Set.of(
            Resource.CONTACTS, Resource.CALENDAR, Resource.ACCOUNTS, Resource.MEDIA);

    public static final Map<String, List<String>> DOMAIN_FIELDS = buildDomainFields();

    private EnvironmentTemplates() {}

    public enum ApplyMode {
        REPLACE,
        MERGE;

        public static ApplyMode parse(String raw) {
            if (raw == null || raw.isEmpty()) {
                return REPLACE;
            }
            return switch (raw.trim().toLowerCase(Locale.ROOT)) {
                case "replace" -> REPLACE;
                case "merge" -> MERGE;
                default -> throw new IllegalArgumentException("Apply mode must be replace or merge: " + raw);
            };
        }
    }

    public enum ScopeKind {
        PACKAGES,
        IPC_PEERS,
        SPECIAL_TARGETS,
        PROVIDER_FIELDS,
        PROVIDER_OBJECTS,
        FILE_OBJECTS,
        NOTIFICATIONS;

        public static ScopeKind parse(String raw) {
            if (raw == null || raw.isBlank()) {
                throw new IllegalArgumentException("Scope kind required");
            }
            return ScopeKind.valueOf(raw.trim().toUpperCase(Locale.ROOT));
        }

        /** Primary secondary-list kind for a resource operation, or null if non-scoped. */
        public static ScopeKind primaryForAccess(ResourceAccess access) {
            Objects.requireNonNull(access);
            return switch (access.resource()) {
                case PACKAGES -> access.operation() == Operation.DISCOVER ? PACKAGES : null;
                case IPC -> (access.operation() == Operation.CALL || access.operation() == Operation.DELEGATE)
                        ? IPC_PEERS : null;
                case ACCESSIBILITY, INPUT_METHOD -> access.operation() == Operation.USE
                        ? SPECIAL_TARGETS : null;
                case CONTACTS, CALENDAR, MEDIA ->
                        (access.operation() == Operation.READ || access.operation() == Operation.WRITE
                                || access.operation() == Operation.OBSERVE)
                                ? PROVIDER_FIELDS : null;
                case ACCOUNTS -> (access.operation() == Operation.READ || access.operation() == Operation.WRITE
                        || access.operation() == Operation.OBSERVE || access.operation() == Operation.CALL)
                        ? PROVIDER_FIELDS : null;
                case FILES, EXPORT -> FILE_OBJECTS;
                case NOTIFICATIONS -> (access.operation() == Operation.READ
                        || access.operation() == Operation.OBSERVE) ? NOTIFICATIONS : null;
                default -> null;
            };
        }

        public boolean supportsAccess(ResourceAccess access, String domain) {
            Objects.requireNonNull(access);
            return switch (this) {
                case PACKAGES -> access.resource() == Resource.PACKAGES && access.operation() == Operation.DISCOVER;
                case IPC_PEERS -> access.resource() == Resource.IPC
                        && (access.operation() == Operation.CALL || access.operation() == Operation.DELEGATE);
                case SPECIAL_TARGETS -> (access.resource() == Resource.ACCESSIBILITY
                        || access.resource() == Resource.INPUT_METHOD)
                        && access.operation() == Operation.USE;
                case PROVIDER_FIELDS, PROVIDER_OBJECTS ->
                        PERSONAL_DATA_RESOURCES.contains(access.resource())
                                && (access.operation() == Operation.READ
                                        || access.operation() == Operation.WRITE
                                        || access.operation() == Operation.OBSERVE
                                        || (access.resource() == Resource.ACCOUNTS
                                                && access.operation() == Operation.CALL))
                                && (domain == null || domain.isEmpty()
                                        || domain.equals(access.resource().name()));
                case FILE_OBJECTS -> access.resource() == Resource.FILES
                        || (access.resource() == Resource.EXPORT && access.operation() == Operation.EXPORT);
                case NOTIFICATIONS -> access.resource() == Resource.NOTIFICATIONS
                        && (access.operation() == Operation.READ || access.operation() == Operation.OBSERVE);
            };
        }
    }

    public enum ScopeSelector {
        EXPLICIT,
        ALL_UNSCOPED,
        NONE_DENY,
        SELF_ONLY_MOCK,
        ALL_HELD_COMPATIBLE,
        LIVE_NOTIFICATIONS,
        NOTIFICATIONS_BY_SOURCE_PACKAGES,
        ALL_REGISTERED_OBJECTS,
        CLEAR_OBJECTS;

        public static ScopeSelector parse(String raw) {
            if (raw == null || raw.isBlank()) {
                return EXPLICIT;
            }
            return ScopeSelector.valueOf(raw.trim().toUpperCase(Locale.ROOT));
        }
    }

    /**
     * Portable per-operation rule inside an {@link AppTemplate}. Installation-bound peer digests
     * are represented as logical package names in {@code logicalPeers} and resolved dynamically
     * against the target user's current installations at apply time.
     */
    public record TemplateRule(
            ResourceRule.Action action,
            ResourceRule.Lifetime lifetime,
            Set<String> scope,
            Map<String, String> mock,
            Set<String> logicalPeers) {

        public TemplateRule {
            Objects.requireNonNull(action, "action required");
            Objects.requireNonNull(lifetime, "lifetime required");
            scope = scope == null ? Set.of() : Set.copyOf(scope);
            mock = mock == null ? Map.of() : Map.copyOf(mock);
            logicalPeers = logicalPeers == null ? Set.of() : Set.copyOf(logicalPeers);
            if (scope.size() > MAX_SCOPE_ITEMS || logicalPeers.size() > MAX_SCOPE_ITEMS || mock.size() > 64) {
                throw new IllegalArgumentException("Template rule capacity exceeded");
            }
            if ((action == ResourceRule.Action.ASK || action == ResourceRule.Action.DENY)
                    && (lifetime != ResourceRule.Lifetime.ALWAYS
                            || !scope.isEmpty() || !mock.isEmpty() || !logicalPeers.isEmpty())) {
                throw new IllegalArgumentException("Inactive template rule cannot carry lifetime, scope, mock, or peers");
            }
            if (action != ResourceRule.Action.MOCK && !mock.isEmpty()) {
                throw new IllegalArgumentException("Mock fields require MOCK action");
            }
            for (String item : scope) {
                if (item == null || item.isEmpty() || item.length() > 256) {
                    throw new IllegalArgumentException("Invalid template scope entry");
                }
            }
            for (String peer : logicalPeers) {
                if (peer == null || !PACKAGE_PATTERN.matcher(peer).matches()) {
                    throw new IllegalArgumentException("Invalid logical peer package: " + peer);
                }
            }
            for (var entry : mock.entrySet()) {
                if (entry.getKey() == null || entry.getKey().isEmpty() || entry.getKey().length() > 128
                        || entry.getValue() == null || entry.getValue().length() > 16000) {
                    throw new IllegalArgumentException("Invalid template mock field");
                }
            }
        }

        public static TemplateRule of(ResourceRule.Action action) {
            return new TemplateRule(action, ResourceRule.Lifetime.ALWAYS, Set.of(), Map.of(), Set.of());
        }

        public static TemplateRule of(ResourceRule.Action action, ResourceRule.Lifetime lifetime) {
            return new TemplateRule(action, lifetime, Set.of(), Map.of(), Set.of());
        }

        public static TemplateRule withScope(ResourceRule.Action action, ResourceRule.Lifetime lifetime,
                Set<String> scope) {
            return new TemplateRule(action, lifetime, scope, Map.of(), Set.of());
        }

        public static TemplateRule withPeers(ResourceRule.Lifetime lifetime, Set<String> peers) {
            return new TemplateRule(ResourceRule.Action.ALLOW, lifetime, Set.of(), Map.of(), peers);
        }

        public void validateForAccess(ResourceAccess access) {
            Objects.requireNonNull(access, "access required");
            Resource resource = access.resource();
            Operation op = access.operation();
            if (!resource.supportsOperation(op)) {
                throw new IllegalArgumentException("Unsupported operation " + op + " for " + resource);
            }
            if (action == ResourceRule.Action.MOCK && !supportsMock(access)) {
                throw new IllegalArgumentException("Mock unsupported for " + resource + "/" + op);
            }
            for (String key : mock.keySet()) {
                boolean allowedKey = (resource == Resource.CLIPBOARD && op == Operation.READ && "text".equals(key))
                        || (MockEnvironment.supports(resource) && MockEnvironment.supportsField(key))
;
                if (!allowedKey) {
                    throw new IllegalArgumentException("Unsupported mock field " + key + " for " + resource + "/" + op);
                }
            }
            if (!logicalPeers.isEmpty()) {
                if (resource != Resource.IPC && resource != Resource.ACCESSIBILITY
                        && resource != Resource.INPUT_METHOD) {
                    throw new IllegalArgumentException("logicalPeers unsupported for " + resource);
                }
                if (!scope.isEmpty()) {
                    throw new IllegalArgumentException("Cannot combine raw scope and logicalPeers for " + resource);
                }
            }
            switch (resource) {
                case PACKAGES -> {
                    if (action == ResourceRule.Action.MOCK && !scope.isEmpty()) {
                        throw new IllegalArgumentException("Mock package discovery cannot specify scope");
                    }
                    for (String pkg : scope) {
                        if (!PACKAGE_PATTERN.matcher(pkg).matches()) {
                            throw new IllegalArgumentException("Invalid package scope: " + pkg);
                        }
                    }
                }
                case IPC -> {
                    if (!scope.isEmpty()) {
                        throw new IllegalArgumentException("IPC template rules must use logicalPeers, not raw digests");
                    }
                    if (action == ResourceRule.Action.ALLOW && logicalPeers.isEmpty()) {
                        throw new IllegalArgumentException("IPC ALLOW template rule requires explicit logicalPeers");
                    }
                }
                case ACCESSIBILITY, INPUT_METHOD -> {
                    if (!scope.isEmpty()) {
                        throw new IllegalArgumentException("Special-access template rules must use logicalPeers");
                    }
                }
                case FILES, EXPORT -> {
                    if (!scope.isEmpty()) {
                        throw new IllegalArgumentException("Full app templates cannot store installation-bound file UUIDs");
                    }
                    if (action == ResourceRule.Action.ALLOW) {
                        throw new IllegalArgumentException("Full app templates cannot set unscoped ALLOW on FILES/EXPORT");
                    }
                }
                case CONTACTS, CALENDAR, ACCOUNTS, MEDIA -> {
                    for (String entry : scope) {
                        if (!isPortablePersonalDataScope(resource, op, entry)) {
                            throw new IllegalArgumentException(
                                    "Full app template personal-data scope must be portable field:* entry: " + entry);
                        }
                    }
                }
                case NOTIFICATIONS -> {
                    if (!scope.isEmpty()) {
                        throw new IllegalArgumentException("Full app templates cannot store ephemeral notification UUIDs");
                    }
                }
                default -> {
                    if (!scope.isEmpty()) {
                        throw new IllegalArgumentException("Scope unsupported for " + resource);
                    }
                }
            }
        }
    }

    public record AppTemplate(
            String id,
            String name,
            String description,
            boolean builtin,
            long createdAt,
            long updatedAt,
            Map<ResourceAccess, TemplateRule> rules,
            Map<String, String> mockScene) {

        public AppTemplate {
            validateId(id, builtin);
            name = validateText(name, "Template name", MAX_NAME_LENGTH, false);
            description = validateText(description == null ? "" : description, "Template description",
                    MAX_DESCRIPTION_LENGTH, true);
            if (createdAt < 0 || updatedAt < 0) {
                throw new IllegalArgumentException("Invalid template timestamp");
            }
            rules = rules == null ? Map.of() : Map.copyOf(rules);
            mockScene = mockScene == null ? Map.of() : Map.copyOf(mockScene);
            for (var entry : rules.entrySet()) {
                Objects.requireNonNull(entry.getKey());
                Objects.requireNonNull(entry.getValue());
                entry.getValue().validateForAccess(entry.getKey());
            }
            if (!mockScene.isEmpty()) {
                MockEnvironment.validateFields(mockScene);
            }
        }
    }

    public record ScopeTemplate(
            String id,
            String name,
            String description,
            boolean builtin,
            ScopeKind kind,
            String domain,
            ScopeSelector selector,
            ResourceRule.Action actionHint,
            ResourceRule.Lifetime lifetimeHint,
            Set<String> items,
            String boundPackage,
            int boundUserId,
            String boundInstallation,
            long createdAt,
            long updatedAt) {

        public ScopeTemplate {
            validateId(id, builtin);
            name = validateText(name, "Scope template name", MAX_NAME_LENGTH, false);
            description = validateText(description == null ? "" : description, "Scope template description",
                    MAX_DESCRIPTION_LENGTH, true);
            Objects.requireNonNull(kind, "kind required");
            Objects.requireNonNull(selector, "selector required");
            Objects.requireNonNull(actionHint, "actionHint required");
            Objects.requireNonNull(lifetimeHint, "lifetimeHint required");
            domain = domain == null ? "" : domain.trim().toUpperCase(Locale.ROOT);
            items = items == null ? Set.of() : Set.copyOf(items);
            boundPackage = boundPackage == null ? "" : boundPackage.trim();
            boundInstallation = boundInstallation == null ? "" : boundInstallation.trim();
            if (createdAt < 0 || updatedAt < 0) {
                throw new IllegalArgumentException("Invalid scope template timestamp");
            }
            if (items.size() > MAX_SCOPE_ITEMS) {
                throw new IllegalArgumentException("Too many scope template items");
            }
            validateScopeTemplateInvariants(kind, domain, selector, actionHint, lifetimeHint, items,
                    boundPackage, boundUserId, boundInstallation);
        }

        public boolean isInstallationBound() {
            return !boundInstallation.isEmpty();
        }

        public boolean matchesTarget(ResourceAccess access, int userId, String packageName, String installation) {
            if (!kind.supportsAccess(access, domain)) {
                return false;
            }
            if (isInstallationBound()) {
                return boundUserId == userId
                        && boundPackage.equals(packageName)
                        && boundInstallation.equals(installation);
            }
            return true;
        }
    }

    public static boolean supportsMock(ResourceAccess access) {
        if (access.resource() == Resource.FILES) {
            return access.operation() == Operation.READ
                    || access.operation() == Operation.WRITE
                    || access.operation() == Operation.OBSERVE;
        }
        return access.resource().supportsMock(access.operation())
                && !(access.resource() == Resource.CLIPBOARD && access.operation() == Operation.WRITE);
    }

    public static boolean isPortablePersonalDataScope(Resource resource, Operation op, String entry) {
        if (entry == null || entry.isEmpty()) {
            return false;
        }
        if (FIELD_PATTERN.matcher(entry).matches()) {
            List<String> known = DOMAIN_FIELDS.get(resource.name());
            return known != null && known.contains(entry.substring(6));
        }
        return false;
    }

    public static List<String> fieldsForDomain(String domain) {
        if (domain == null) {
            return List.of();
        }
        List<String> fields = DOMAIN_FIELDS.get(domain.toUpperCase(Locale.ROOT));
        return fields == null ? List.of() : fields;
    }

    public static void validateMockSceneFields(Map<String, String> fields) {
        if (fields != null && !fields.isEmpty()) {
            MockEnvironment.validateFields(fields);
        }
    }

    public static Set<String> allFieldScopeEntries(String domain) {
        List<String> fields = fieldsForDomain(domain);
        Set<String> result = new LinkedHashSet<>(fields.size());
        for (String field : fields) {
            result.add("field:" + field);
        }
        return Set.copyOf(result);
    }

    public static String generateCustomId(String prefix, String displayName) {
        StringBuilder slug = new StringBuilder();
        if (displayName != null) {
            for (int i = 0; i < displayName.length() && slug.length() < 24; i++) {
                char c = Character.toLowerCase(displayName.charAt(i));
                if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                    slug.append(c);
                } else if (slug.length() > 0 && slug.charAt(slug.length() - 1) != '-') {
                    slug.append('-');
                }
            }
        }
        while (slug.length() > 0 && slug.charAt(slug.length() - 1) == '-') {
            slug.setLength(slug.length() - 1);
        }
        String suffix = UUID.randomUUID().toString().replace("-", "").substring(0, 8);
        String head = (prefix == null || prefix.isEmpty()) ? "custom" : prefix;
        String candidate = slug.length() > 0
                ? head + ":" + slug + "-" + suffix
                : head + ":" + suffix;
        if (candidate.length() > MAX_ID_LENGTH) {
            candidate = candidate.substring(0, MAX_ID_LENGTH);
        }
        return candidate;
    }

    public static List<AppTemplate> builtinAppTemplates() {
        return EnvironmentBuiltinTemplates.APP_TEMPLATES;
    }

    public static AppTemplate builtinAppTemplate(String id) {
        return EnvironmentBuiltinTemplates.APP_BY_ID.get(id);
    }

    public static List<ScopeTemplate> builtinScopeTemplates() {
        return EnvironmentBuiltinTemplates.SCOPE_TEMPLATES;
    }

    public static ScopeTemplate builtinScopeTemplate(String id) {
        return EnvironmentBuiltinTemplates.SCOPE_BY_ID.get(id);
    }

    /** Thread-safe, atomic-persisted template catalog combining immutable built-ins and custom entries. */
    public static final class TemplateStore {
        public interface Storage {
            byte[] read() throws IOException;
            void writeAtomic(byte[] data) throws IOException;
        }

        private final EnvironmentTemplateStore delegate;

        public TemplateStore(Storage storage) {
            this.delegate = new EnvironmentTemplateStore(storage);
        }

        public boolean healthy() { return delegate.healthy(); }
        public String storageError() { return delegate.storageError(); }
        public List<AppTemplate> listAppTemplates() { return delegate.listAppTemplates(); }
        public AppTemplate getAppTemplate(String id) { return delegate.getAppTemplate(id); }

        public AppTemplate saveAppTemplate(AppTemplate template) throws IOException {
            return delegate.saveAppTemplate(template);
        }

        public AppTemplate renameAppTemplate(String id, String newName,
                String newDescription, long now) throws IOException {
            return delegate.renameAppTemplate(id, newName, newDescription, now);
        }

        public boolean deleteAppTemplate(String id) throws IOException {
            return delegate.deleteAppTemplate(id);
        }

        public List<ScopeTemplate> listScopeTemplates() { return delegate.listScopeTemplates(); }

        public List<ScopeTemplate> listScopeTemplatesFor(
                ResourceAccess access, ScopeKind filterKind, int userId, String packageName, String installation) {
            return delegate.listScopeTemplatesFor(access, filterKind, userId, packageName, installation);
        }

        public ScopeTemplate getScopeTemplate(String id) { return delegate.getScopeTemplate(id); }

        public ScopeTemplate saveScopeTemplate(ScopeTemplate template) throws IOException {
            return delegate.saveScopeTemplate(template);
        }

        public ScopeTemplate renameScopeTemplate(String id, String newName,
                String newDescription, long now) throws IOException {
            return delegate.renameScopeTemplate(id, newName, newDescription, now);
        }

        public boolean deleteScopeTemplate(String id) throws IOException {
            return delegate.deleteScopeTemplate(id);
        }
    }

    private static void validateId(String id, boolean builtin) {
        if (id == null || id.length() > MAX_ID_LENGTH || !ID_PATTERN.matcher(id).matches()) {
            throw new IllegalArgumentException("Invalid template ID: " + id);
        }
        if (builtin && !id.startsWith(BUILTIN_PREFIX)) {
            throw new IllegalArgumentException("Built-in template ID must start with " + BUILTIN_PREFIX);
        }
        if (!builtin && id.startsWith(BUILTIN_PREFIX)) {
            throw new IllegalArgumentException("Custom template ID cannot use reserved prefix " + BUILTIN_PREFIX);
        }
    }

    private static String validateText(String raw, String label, int maxLen, boolean allowEmpty) {
        if (raw == null) {
            throw new IllegalArgumentException(label + " required");
        }
        String trimmed = raw.trim();
        if (!allowEmpty && trimmed.isEmpty()) {
            throw new IllegalArgumentException(label + " cannot be empty");
        }
        if (trimmed.length() > maxLen) {
            throw new IllegalArgumentException(label + " exceeds " + maxLen + " characters");
        }
        for (int i = 0; i < trimmed.length(); i++) {
            char c = trimmed.charAt(i);
            if (c < 0x20 || c == 0x7F) {
                throw new IllegalArgumentException(label + " contains control characters");
            }
        }
        return trimmed;
    }

    private static void validateScopeTemplateInvariants(
            ScopeKind kind,
            String domain,
            ScopeSelector selector,
            ResourceRule.Action actionHint,
            ResourceRule.Lifetime lifetimeHint,
            Set<String> items,
            String boundPackage,
            int boundUserId,
            String boundInstallation) {
        boolean hasBound = !boundPackage.isEmpty() || !boundInstallation.isEmpty() || boundUserId >= 0;
        if (hasBound) {
            if (kind != ScopeKind.FILE_OBJECTS && kind != ScopeKind.PROVIDER_OBJECTS) {
                throw new IllegalArgumentException("Only FILE_OBJECTS/PROVIDER_OBJECTS may be installation-bound");
            }
            if (boundPackage.isEmpty() || !PACKAGE_PATTERN.matcher(boundPackage).matches()
                    || boundUserId < 0 || boundInstallation.isEmpty() || boundInstallation.length() > 128) {
                throw new IllegalArgumentException("Complete installation binding (user, package, installation) required");
            }
        }

        if (kind == ScopeKind.PROVIDER_FIELDS) {
            if (!DOMAIN_FIELDS.containsKey(domain)) {
                throw new IllegalArgumentException("Valid personal-data domain required for PROVIDER_FIELDS: " + domain);
            }
        } else if (kind == ScopeKind.PROVIDER_OBJECTS) {
            if (!domain.isEmpty() && !DOMAIN_FIELDS.containsKey(domain)) {
                throw new IllegalArgumentException("Invalid personal-data domain for PROVIDER_OBJECTS: " + domain);
            }
            if (selector == ScopeSelector.EXPLICIT && (domain.isEmpty() || !hasBound)) {
                throw new IllegalArgumentException("Explicit PROVIDER_OBJECTS template requires domain and installation binding");
            }
        } else if (!domain.isEmpty()) {
            throw new IllegalArgumentException("Domain must be empty for scope kind " + kind);
        }

        if (selector == ScopeSelector.NONE_DENY) {
            if (actionHint != ResourceRule.Action.DENY || lifetimeHint != ResourceRule.Lifetime.ALWAYS
                    || !items.isEmpty()) {
                throw new IllegalArgumentException("NONE_DENY selector requires DENY, ALWAYS, and empty items");
            }
            return;
        }
        if (selector == ScopeSelector.SELF_ONLY_MOCK) {
            if (kind != ScopeKind.PACKAGES || actionHint != ResourceRule.Action.MOCK || !items.isEmpty()) {
                throw new IllegalArgumentException("SELF_ONLY_MOCK is valid only for PACKAGES with MOCK and empty items");
            }
            return;
        }
        if (selector == ScopeSelector.ALL_UNSCOPED) {
            if ((kind != ScopeKind.PACKAGES && kind != ScopeKind.SPECIAL_TARGETS && kind != ScopeKind.NOTIFICATIONS)
                    || actionHint != ResourceRule.Action.ALLOW || !items.isEmpty()) {
                throw new IllegalArgumentException("ALL_UNSCOPED unsupported for " + kind);
            }
            return;
        }
        if (selector == ScopeSelector.ALL_HELD_COMPATIBLE) {
            if (kind != ScopeKind.FILE_OBJECTS || actionHint != ResourceRule.Action.ALLOW || !items.isEmpty()) {
                throw new IllegalArgumentException("ALL_HELD_COMPATIBLE is valid only for FILE_OBJECTS ALLOW");
            }
            return;
        }
        if (selector == ScopeSelector.LIVE_NOTIFICATIONS) {
            if (kind != ScopeKind.NOTIFICATIONS || actionHint != ResourceRule.Action.ALLOW || !items.isEmpty()) {
                throw new IllegalArgumentException("LIVE_NOTIFICATIONS is valid only for NOTIFICATIONS ALLOW");
            }
            return;
        }
        if (selector == ScopeSelector.NOTIFICATIONS_BY_SOURCE_PACKAGES) {
            if (kind != ScopeKind.NOTIFICATIONS || actionHint != ResourceRule.Action.ALLOW || items.isEmpty()) {
                throw new IllegalArgumentException("NOTIFICATIONS_BY_SOURCE_PACKAGES requires non-empty package items");
            }
            for (String pkg : items) {
                if (!PACKAGE_PATTERN.matcher(pkg).matches()) {
                    throw new IllegalArgumentException("Invalid notification source package: " + pkg);
                }
            }
            return;
        }
        if (selector == ScopeSelector.ALL_REGISTERED_OBJECTS || selector == ScopeSelector.CLEAR_OBJECTS) {
            if (kind != ScopeKind.PROVIDER_OBJECTS || !items.isEmpty()
                    || (actionHint != ResourceRule.Action.ALLOW && actionHint != ResourceRule.Action.MOCK)) {
                throw new IllegalArgumentException(selector + " is valid only for PROVIDER_OBJECTS ALLOW/MOCK");
            }
            return;
        }

        // EXPLICIT selector validation per ScopeKind.
        if (actionHint != ResourceRule.Action.ALLOW && actionHint != ResourceRule.Action.MOCK) {
            throw new IllegalArgumentException("EXPLICIT scope template requires ALLOW or MOCK action");
        }
        if (actionHint == ResourceRule.Action.MOCK
                && kind != ScopeKind.PROVIDER_FIELDS && kind != ScopeKind.PROVIDER_OBJECTS) {
            throw new IllegalArgumentException("MOCK EXPLICIT scope template supported only for personal-data domains");
        }
        if (items.isEmpty()) {
            throw new IllegalArgumentException("EXPLICIT scope template requires at least one item");
        }
        switch (kind) {
            case PACKAGES, IPC_PEERS, SPECIAL_TARGETS -> {
                for (String pkg : items) {
                    if (!PACKAGE_PATTERN.matcher(pkg).matches()) {
                        throw new IllegalArgumentException("Invalid package name in scope template: " + pkg);
                    }
                }
            }
            case PROVIDER_FIELDS -> {
                List<String> validFields = DOMAIN_FIELDS.get(domain);
                for (String item : items) {
                    if (!FIELD_PATTERN.matcher(item).matches() || validFields == null
                            || !validFields.contains(item.substring(6))) {
                        throw new IllegalArgumentException("Invalid field for " + domain + ": " + item);
                    }
                }
            }
            case PROVIDER_OBJECTS -> {
                for (String item : items) {
                    if (!item.startsWith("object:")) {
                        throw new IllegalArgumentException("PROVIDER_OBJECTS item must be object:<UUID>: " + item);
                    }
                    String uuid = item.substring(7);
                    if (!UUID.fromString(uuid).toString().equals(uuid)) {
                        throw new IllegalArgumentException("Canonical object UUID required: " + item);
                    }
                }
            }
            case FILE_OBJECTS -> {
                if (!hasBound) {
                    throw new IllegalArgumentException("Explicit FILE_OBJECTS template requires installation binding");
                }
                for (String item : items) {
                    if (!UUID.fromString(item).toString().equals(item)) {
                        throw new IllegalArgumentException("Canonical file object UUID required: " + item);
                    }
                }
            }
            case NOTIFICATIONS -> {
                for (String item : items) {
                    if (!item.startsWith("object:")) {
                        throw new IllegalArgumentException("Notification item must be object:<UUID>: " + item);
                    }
                    String uuid = item.substring(7);
                    if (!UUID.fromString(uuid).toString().equals(uuid)) {
                        throw new IllegalArgumentException("Canonical notification UUID required: " + item);
                    }
                }
            }
        }
    }

    private static Map<String, List<String>> buildDomainFields() {
        Map<String, List<String>> map = new LinkedHashMap<>();
        List<String> contacts = new ArrayList<>(List.of(
                "_id", "contact_id", "raw_contact_id", "display_name", "display_name_alt",
                "lookup", "has_phone_number", "starred", "mimetype", "is_primary",
                "is_super_primary", "account_name", "account_type", "deleted"));
        for (int i = 1; i <= 15; i++) {
            contacts.add("data" + i);
        }
        map.put("CONTACTS", List.copyOf(contacts));
        map.put("CALENDAR", List.of(
                "_id", "calendar_id", "title", "dtstart", "dtend", "eventTimezone",
                "calendar_displayName", "calendar_timezone", "calendar_access_level",
                "account_name", "account_type", "ownerAccount", "name", "visible", "sync_events"));
        map.put("ACCOUNTS", List.of("name", "type", "previous_name", "features", "create", "token"));
        map.put("MEDIA", List.of(
                "_id", "_display_name", "mime_type", "title", "relative_path", "volume_name",
                "_size", "date_added", "date_modified", "media_type", "width", "height", "duration",
                "is_pending", "is_trashed", "is_favorite", "generation_added",
                "generation_modified", "content"));
        return Map.copyOf(map);
    }
}
