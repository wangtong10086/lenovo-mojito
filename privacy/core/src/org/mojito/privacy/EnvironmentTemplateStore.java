// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;
import org.mojito.privacy.EnvironmentTemplates.AppTemplate;
import org.mojito.privacy.EnvironmentTemplates.ScopeKind;
import org.mojito.privacy.EnvironmentTemplates.ScopeSelector;
import org.mojito.privacy.EnvironmentTemplates.ScopeTemplate;
import org.mojito.privacy.EnvironmentTemplates.TemplateRule;
import org.mojito.privacy.EnvironmentTemplates.TemplateStore;

/** Package-private backing store, binary codec, and CRUD logic for {@link TemplateStore}. */
final class EnvironmentTemplateStore {
    private static final int STORE_MAGIC = 0x58543137; // "XT17"
    private static final int STORE_SCHEMA = 1;

    private final TemplateStore.Storage storage;
    private final Map<String, AppTemplate> customApps = new LinkedHashMap<>();
    private final Map<String, ScopeTemplate> customScopes = new LinkedHashMap<>();
    private boolean healthy = true;
    private String storageError;

    EnvironmentTemplateStore(TemplateStore.Storage storage) {
        this.storage = Objects.requireNonNull(storage);
        try {
            byte[] data = storage.read();
            if (data != null && data.length > 0) {
                decode(data, customApps, customScopes);
            }
        } catch (IOException | RuntimeException e) {
            healthy = false;
            storageError = e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
            customApps.clear();
            customScopes.clear();
        }
    }

    synchronized boolean healthy() {
        return healthy;
    }

    synchronized String storageError() {
        return storageError;
    }

    synchronized List<AppTemplate> listAppTemplates() {
        List<AppTemplate> builtins = EnvironmentBuiltinTemplates.APP_TEMPLATES;
        List<AppTemplate> result = new ArrayList<>(builtins.size() + customApps.size());
        result.addAll(builtins);
        List<AppTemplate> customs = new ArrayList<>(customApps.values());
        customs.sort(Comparator.comparing(AppTemplate::name, String.CASE_INSENSITIVE_ORDER)
                .thenComparing(AppTemplate::id));
        result.addAll(customs);
        return List.copyOf(result);
    }

    synchronized AppTemplate getAppTemplate(String id) {
        if (id == null) {
            return null;
        }
        AppTemplate builtin = EnvironmentBuiltinTemplates.APP_BY_ID.get(id);
        return builtin != null ? builtin : customApps.get(id);
    }

    synchronized AppTemplate saveAppTemplate(AppTemplate template) throws IOException {
        requireHealthy();
        Objects.requireNonNull(template, "template required");
        if (template.builtin() || EnvironmentBuiltinTemplates.APP_BY_ID.containsKey(template.id())) {
            throw new IllegalArgumentException("Built-in templates cannot be modified");
        }
        if (!customApps.containsKey(template.id())
                && customApps.size() >= EnvironmentTemplates.MAX_CUSTOM_APP_TEMPLATES) {
            throw new IllegalStateException(
                    "Custom app template limit reached (" + EnvironmentTemplates.MAX_CUSTOM_APP_TEMPLATES + ")");
        }
        Map<String, AppTemplate> nextApps = new LinkedHashMap<>(customApps);
        nextApps.put(template.id(), template);
        persist(nextApps, customScopes);
        customApps.clear();
        customApps.putAll(nextApps);
        return template;
    }

    synchronized AppTemplate renameAppTemplate(String id, String newName,
            String newDescription, long now) throws IOException {
        requireHealthy();
        if (EnvironmentBuiltinTemplates.APP_BY_ID.containsKey(id)) {
            throw new IllegalArgumentException("Built-in templates cannot be renamed");
        }
        AppTemplate existing = customApps.get(id);
        if (existing == null) {
            throw new IllegalArgumentException("Unknown template: " + id);
        }
        String desc = newDescription == null ? existing.description() : newDescription;
        AppTemplate updated = new AppTemplate(existing.id(), newName, desc, false,
                existing.createdAt(), Math.max(now, existing.updatedAt()),
                existing.rules(), existing.mockScene());
        Map<String, AppTemplate> nextApps = new LinkedHashMap<>(customApps);
        nextApps.put(id, updated);
        persist(nextApps, customScopes);
        customApps.clear();
        customApps.putAll(nextApps);
        return updated;
    }

    synchronized boolean deleteAppTemplate(String id) throws IOException {
        requireHealthy();
        if (EnvironmentBuiltinTemplates.APP_BY_ID.containsKey(id)) {
            throw new IllegalArgumentException("Built-in templates cannot be deleted");
        }
        if (!customApps.containsKey(id)) {
            return false;
        }
        Map<String, AppTemplate> nextApps = new LinkedHashMap<>(customApps);
        nextApps.remove(id);
        persist(nextApps, customScopes);
        customApps.clear();
        customApps.putAll(nextApps);
        return true;
    }

    synchronized List<ScopeTemplate> listScopeTemplates() {
        List<ScopeTemplate> builtins = EnvironmentBuiltinTemplates.SCOPE_TEMPLATES;
        List<ScopeTemplate> result = new ArrayList<>(builtins.size() + customScopes.size());
        result.addAll(builtins);
        List<ScopeTemplate> customs = new ArrayList<>(customScopes.values());
        customs.sort(Comparator.comparing(ScopeTemplate::kind)
                .thenComparing(ScopeTemplate::domain)
                .thenComparing(ScopeTemplate::name, String.CASE_INSENSITIVE_ORDER)
                .thenComparing(ScopeTemplate::id));
        result.addAll(customs);
        return List.copyOf(result);
    }

    synchronized List<ScopeTemplate> listScopeTemplatesFor(
            ResourceAccess access, ScopeKind filterKind, int userId, String packageName, String installation) {
        List<ScopeTemplate> result = new ArrayList<>();
        for (ScopeTemplate template : listScopeTemplates()) {
            if (filterKind != null && template.kind() != filterKind) {
                continue;
            }
            if (access != null && !template.matchesTarget(access, userId, packageName, installation)) {
                continue;
            }
            if (access == null && template.isInstallationBound()) {
                if (packageName == null || installation == null
                        || template.boundUserId() != userId
                        || !template.boundPackage().equals(packageName)
                        || !template.boundInstallation().equals(installation)) {
                    continue;
                }
            }
            result.add(template);
        }
        return List.copyOf(result);
    }

    synchronized ScopeTemplate getScopeTemplate(String id) {
        if (id == null) {
            return null;
        }
        ScopeTemplate builtin = EnvironmentBuiltinTemplates.SCOPE_BY_ID.get(id);
        return builtin != null ? builtin : customScopes.get(id);
    }

    synchronized ScopeTemplate saveScopeTemplate(ScopeTemplate template) throws IOException {
        requireHealthy();
        Objects.requireNonNull(template, "scope template required");
        if (template.builtin() || EnvironmentBuiltinTemplates.SCOPE_BY_ID.containsKey(template.id())) {
            throw new IllegalArgumentException("Built-in scope templates cannot be modified");
        }
        if (!customScopes.containsKey(template.id())
                && customScopes.size() >= EnvironmentTemplates.MAX_CUSTOM_SCOPE_TEMPLATES) {
            throw new IllegalStateException(
                    "Custom scope template limit reached (" + EnvironmentTemplates.MAX_CUSTOM_SCOPE_TEMPLATES + ")");
        }
        Map<String, ScopeTemplate> nextScopes = new LinkedHashMap<>(customScopes);
        nextScopes.put(template.id(), template);
        persist(customApps, nextScopes);
        customScopes.clear();
        customScopes.putAll(nextScopes);
        return template;
    }

    synchronized ScopeTemplate renameScopeTemplate(String id, String newName,
            String newDescription, long now) throws IOException {
        requireHealthy();
        if (EnvironmentBuiltinTemplates.SCOPE_BY_ID.containsKey(id)) {
            throw new IllegalArgumentException("Built-in scope templates cannot be renamed");
        }
        ScopeTemplate existing = customScopes.get(id);
        if (existing == null) {
            throw new IllegalArgumentException("Unknown scope template: " + id);
        }
        String desc = newDescription == null ? existing.description() : newDescription;
        ScopeTemplate updated = new ScopeTemplate(existing.id(), newName, desc, false,
                existing.kind(), existing.domain(), existing.selector(),
                existing.actionHint(), existing.lifetimeHint(), existing.items(),
                existing.boundPackage(), existing.boundUserId(), existing.boundInstallation(),
                existing.createdAt(), Math.max(now, existing.updatedAt()));
        Map<String, ScopeTemplate> nextScopes = new LinkedHashMap<>(customScopes);
        nextScopes.put(id, updated);
        persist(customApps, nextScopes);
        customScopes.clear();
        customScopes.putAll(nextScopes);
        return updated;
    }

    synchronized boolean deleteScopeTemplate(String id) throws IOException {
        requireHealthy();
        if (EnvironmentBuiltinTemplates.SCOPE_BY_ID.containsKey(id)) {
            throw new IllegalArgumentException("Built-in scope templates cannot be deleted");
        }
        if (!customScopes.containsKey(id)) {
            return false;
        }
        Map<String, ScopeTemplate> nextScopes = new LinkedHashMap<>(customScopes);
        nextScopes.remove(id);
        persist(customApps, nextScopes);
        customScopes.clear();
        customScopes.putAll(nextScopes);
        return true;
    }

    private void requireHealthy() throws IOException {
        if (!healthy) {
            throw new IOException("Template storage is corrupted and needs recovery: " + storageError);
        }
    }

    private void persist(Map<String, AppTemplate> apps, Map<String, ScopeTemplate> scopes) throws IOException {
        byte[] encoded = encode(apps, scopes);
        storage.writeAtomic(encoded);
    }

    private static byte[] sha256(byte[] bytes) {
        try {
            return MessageDigest.getInstance("SHA-256").digest(bytes);
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private static byte[] encode(Map<String, AppTemplate> apps, Map<String, ScopeTemplate> scopes)
            throws IOException {
        ByteArrayOutputStream buffer = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(buffer);
        out.writeInt(STORE_MAGIC);
        out.writeInt(STORE_SCHEMA);

        List<AppTemplate> orderedApps = new ArrayList<>(apps.values());
        orderedApps.sort(Comparator.comparing(AppTemplate::id));
        out.writeInt(orderedApps.size());
        for (AppTemplate tpl : orderedApps) {
            out.writeUTF(tpl.id());
            out.writeUTF(tpl.name());
            out.writeUTF(tpl.description());
            out.writeLong(tpl.createdAt());
            out.writeLong(tpl.updatedAt());

            out.writeInt(tpl.rules().size());
            List<ResourceAccess> accesses = new ArrayList<>(tpl.rules().keySet());
            accesses.sort(Comparator.comparing((ResourceAccess a) -> a.resource().name())
                    .thenComparing(a -> a.operation().name()));
            for (ResourceAccess access : accesses) {
                TemplateRule rule = tpl.rules().get(access);
                out.writeUTF(access.resource().name());
                out.writeUTF(access.operation().name());
                out.writeUTF(rule.action().name());
                out.writeUTF(rule.lifetime().name());
                writeStrings(out, rule.scope());
                writeStrings(out, rule.logicalPeers());
                out.writeInt(rule.mock().size());
                for (var entry : new TreeMap<>(rule.mock()).entrySet()) {
                    out.writeUTF(entry.getKey());
                    out.writeUTF(entry.getValue());
                }
            }

            out.writeInt(tpl.mockScene().size());
            for (var entry : new TreeMap<>(tpl.mockScene()).entrySet()) {
                out.writeUTF(entry.getKey());
                out.writeUTF(entry.getValue());
            }
        }

        List<ScopeTemplate> orderedScopes = new ArrayList<>(scopes.values());
        orderedScopes.sort(Comparator.comparing(ScopeTemplate::id));
        out.writeInt(orderedScopes.size());
        for (ScopeTemplate tpl : orderedScopes) {
            out.writeUTF(tpl.id());
            out.writeUTF(tpl.name());
            out.writeUTF(tpl.description());
            out.writeUTF(tpl.kind().name());
            out.writeUTF(tpl.domain());
            out.writeUTF(tpl.selector().name());
            out.writeUTF(tpl.actionHint().name());
            out.writeUTF(tpl.lifetimeHint().name());
            writeStrings(out, tpl.items());
            out.writeUTF(tpl.boundPackage());
            out.writeInt(tpl.boundUserId());
            out.writeUTF(tpl.boundInstallation());
            out.writeLong(tpl.createdAt());
            out.writeLong(tpl.updatedAt());
        }

        out.flush();
        if (buffer.size() > EnvironmentTemplates.MAX_STORE_BYTES - 32) {
            throw new IOException("Template store capacity exceeded");
        }
        byte[] payload = buffer.toByteArray();
        buffer.write(sha256(payload));
        return buffer.toByteArray();
    }

    private static void decode(byte[] bytes, Map<String, AppTemplate> appsOut,
            Map<String, ScopeTemplate> scopesOut) throws IOException {
        if (bytes.length < 48 || bytes.length > EnvironmentTemplates.MAX_STORE_BYTES) {
            throw new IOException("Invalid template store length");
        }
        byte[] payload = Arrays.copyOf(bytes, bytes.length - 32);
        byte[] checksum = Arrays.copyOfRange(bytes, payload.length, bytes.length);
        if (!MessageDigest.isEqual(sha256(payload), checksum)) {
            throw new IOException("Template store checksum mismatch");
        }
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(payload));
        if (in.readInt() != STORE_MAGIC) {
            throw new IOException("Unknown template store magic");
        }
        int schema = in.readInt();
        if (schema != STORE_SCHEMA) {
            throw new IOException("Unsupported template store schema: " + schema);
        }

        int appCount = readCount(in, EnvironmentTemplates.MAX_CUSTOM_APP_TEMPLATES);
        Map<String, AppTemplate> parsedApps = new LinkedHashMap<>();
        int maxRules = Resource.ALL.length * Operation.ALL.length;
        for (int i = 0; i < appCount; i++) {
            String id = in.readUTF();
            String name = in.readUTF();
            String desc = in.readUTF();
            long createdAt = in.readLong();
            long updatedAt = in.readLong();
            int ruleCount = readCount(in, maxRules);
            Map<ResourceAccess, TemplateRule> rules = new HashMap<>();
            for (int j = 0; j < ruleCount; j++) {
                Resource resource = Resource.valueOf(in.readUTF());
                Operation op = Operation.valueOf(in.readUTF());
                ResourceRule.Action action = ResourceRule.Action.valueOf(in.readUTF());
                ResourceRule.Lifetime lifetime = ResourceRule.Lifetime.valueOf(in.readUTF());
                Set<String> scope = readStrings(in, EnvironmentTemplates.MAX_SCOPE_ITEMS);
                Set<String> peers = readStrings(in, EnvironmentTemplates.MAX_SCOPE_ITEMS);
                int mockCount = readCount(in, 64);
                Map<String, String> mock = new HashMap<>();
                for (int k = 0; k < mockCount; k++) {
                    String key = in.readUTF();
                    String value = in.readUTF();
                    if (mock.put(key, value) != null) {
                        throw new IOException("Duplicate template mock field");
                    }
                }
                ResourceAccess access = ResourceAccess.of(resource, op);
                if (rules.put(access, new TemplateRule(action, lifetime, scope, mock, peers)) != null) {
                    throw new IOException("Duplicate template rule operation");
                }
            }
            int sceneCount = readCount(in, 32);
            Map<String, String> scene = new HashMap<>();
            for (int j = 0; j < sceneCount; j++) {
                String key = in.readUTF();
                String value = in.readUTF();
                if (scene.put(key, value) != null) {
                    throw new IOException("Duplicate template scene field");
                }
            }
            AppTemplate tpl = new AppTemplate(id, name, desc, false, createdAt, updatedAt, rules, scene);
            if (parsedApps.put(id, tpl) != null) {
                throw new IOException("Duplicate app template ID: " + id);
            }
        }

        int scopeCount = readCount(in, EnvironmentTemplates.MAX_CUSTOM_SCOPE_TEMPLATES);
        Map<String, ScopeTemplate> parsedScopes = new LinkedHashMap<>();
        for (int i = 0; i < scopeCount; i++) {
            String id = in.readUTF();
            String name = in.readUTF();
            String desc = in.readUTF();
            ScopeKind kind = ScopeKind.valueOf(in.readUTF());
            String domain = in.readUTF();
            ScopeSelector selector = ScopeSelector.valueOf(in.readUTF());
            ResourceRule.Action actionHint = ResourceRule.Action.valueOf(in.readUTF());
            ResourceRule.Lifetime lifetimeHint = ResourceRule.Lifetime.valueOf(in.readUTF());
            Set<String> items = readStrings(in, EnvironmentTemplates.MAX_SCOPE_ITEMS);
            String boundPackage = in.readUTF();
            int boundUserId = in.readInt();
            String boundInstallation = in.readUTF();
            long createdAt = in.readLong();
            long updatedAt = in.readLong();
            ScopeTemplate tpl = new ScopeTemplate(id, name, desc, false, kind, domain, selector,
                    actionHint, lifetimeHint, items, boundPackage, boundUserId, boundInstallation,
                    createdAt, updatedAt);
            if (parsedScopes.put(id, tpl) != null) {
                throw new IOException("Duplicate scope template ID: " + id);
            }
        }
        if (in.available() != 0) {
            throw new IOException("Trailing data in template store");
        }
        appsOut.putAll(parsedApps);
        scopesOut.putAll(parsedScopes);
    }

    private static int readCount(DataInputStream in, int max) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > max) {
            throw new IOException("Invalid store count: " + n);
        }
        return n;
    }

    private static void writeStrings(DataOutputStream out, Set<String> values) throws IOException {
        out.writeInt(values.size());
        for (String v : new TreeSet<>(values)) {
            out.writeUTF(v);
        }
    }

    private static Set<String> readStrings(DataInputStream in, int max) throws IOException {
        int n = readCount(in, max);
        Set<String> result = new LinkedHashSet<>(n);
        for (int i = 0; i < n; i++) {
            if (!result.add(in.readUTF())) {
                throw new IOException("Duplicate string entry");
            }
        }
        return result;
    }
}
