// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import static org.junit.Assert.*;

import java.io.IOException;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Test;
import org.mojito.privacy.EnvironmentTemplates.AppTemplate;
import org.mojito.privacy.EnvironmentTemplates.ApplyMode;
import org.mojito.privacy.EnvironmentTemplates.ScopeKind;
import org.mojito.privacy.EnvironmentTemplates.ScopeSelector;
import org.mojito.privacy.EnvironmentTemplates.ScopeTemplate;
import org.mojito.privacy.EnvironmentTemplates.TemplateRule;
import org.mojito.privacy.EnvironmentTemplates.TemplateStore;

public class EnvironmentTemplatesTest {
    private static final class MemoryStorage implements TemplateStore.Storage {
        byte[] data;
        boolean failWrite;

        @Override
        public byte[] read() {
            return data == null ? null : data.clone();
        }

        @Override
        public void writeAtomic(byte[] bytes) throws IOException {
            if (failWrite) {
                throw new IOException("simulated write failure");
            }
            data = bytes.clone();
        }
    }

    @Test
    public void builtinAppAndScopeCatalogsAreValidAndComplete() {
        List<AppTemplate> appTemplates = EnvironmentTemplates.builtinAppTemplates();
        assertEquals(8, appTemplates.size());
        for (AppTemplate tpl : appTemplates) {
            assertTrue(tpl.builtin());
            assertTrue(tpl.id().startsWith(EnvironmentTemplates.BUILTIN_PREFIX));
            assertFalse(tpl.rules().isEmpty());
            tpl.rules().forEach((access, rule) -> rule.validateForAccess(access));
        }

        List<ScopeTemplate> scopeTemplates = EnvironmentTemplates.builtinScopeTemplates();
        assertTrue(scopeTemplates.size() >= 30);
        // Every scoped resource must have at least two built-in scope templates.
        List<ResourceAccess> scopedAccesses = List.of(
                new ResourceAccess(Resource.PACKAGES, Operation.DISCOVER),
                new ResourceAccess(Resource.IPC, Operation.CALL),
                new ResourceAccess(Resource.IPC, Operation.DELEGATE),
                new ResourceAccess(Resource.ACCESSIBILITY, Operation.USE),
                new ResourceAccess(Resource.INPUT_METHOD, Operation.USE),
                new ResourceAccess(Resource.CONTACTS, Operation.READ),
                new ResourceAccess(Resource.CALENDAR, Operation.READ),
                new ResourceAccess(Resource.ACCOUNTS, Operation.READ),
                new ResourceAccess(Resource.ACCOUNTS, Operation.CALL),
                new ResourceAccess(Resource.MEDIA, Operation.READ),
                new ResourceAccess(Resource.FILES, Operation.READ),
                new ResourceAccess(Resource.EXPORT, Operation.EXPORT),
                new ResourceAccess(Resource.NOTIFICATIONS, Operation.READ),
                new ResourceAccess(Resource.NOTIFICATIONS, Operation.OBSERVE));
        TemplateStore store = new TemplateStore(new MemoryStorage());
        for (ResourceAccess access : scopedAccesses) {
            assertNotNull("Primary scope kind missing for " + access, ScopeKind.primaryForAccess(access));
            List<ScopeTemplate> matches = store.listScopeTemplatesFor(access, null, 0, "com.example.app", "inst-1");
            assertTrue("Expected >= 2 built-in sub-templates for " + access, matches.size() >= 2);
        }
        // Non-scoped resource returns null primary ScopeKind.
        assertNull(ScopeKind.primaryForAccess(new ResourceAccess(Resource.NETWORK, Operation.CONNECT)));
        assertNull(ScopeKind.primaryForAccess(new ResourceAccess(Resource.NOTIFICATIONS, Operation.WRITE)));
    }

    @Test
    public void customAppTemplateCrudAndPersistenceRoundTrip() throws Exception {
        MemoryStorage storage = new MemoryStorage();
        TemplateStore store = new TemplateStore(storage);
        assertTrue(store.healthy());

        Map<ResourceAccess, TemplateRule> rules = Map.of(
                new ResourceAccess(Resource.NETWORK, Operation.CONNECT),
                TemplateRule.of(ResourceRule.Action.ALLOW),
                new ResourceAccess(Resource.PACKAGES, Operation.DISCOVER),
                TemplateRule.withScope(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                        Set.of("com.tencent.mm", "com.android.chrome")),
                new ResourceAccess(Resource.IPC, Operation.CALL),
                TemplateRule.withPeers(ResourceRule.Lifetime.FOREGROUND, Set.of("com.google.android.gms")),
                new ResourceAccess(Resource.CLIPBOARD, Operation.READ),
                new TemplateRule(ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS,
                        Set.of(), Map.of("text", "sanitized"), Set.of()),
                new ResourceAccess(Resource.CONTACTS, Operation.READ),
                TemplateRule.withScope(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                        Set.of("field:_id", "field:display_name")));
        Map<String, String> scene = Map.of("latitude", "39.9042", "longitude", "116.4074");
        AppTemplate created = new AppTemplate("work-social", "Work Social", "Custom work profile",
                false, 1000L, 1000L, rules, scene);
        store.saveAppTemplate(created);

        // Reload from persisted bytes and verify identical structure.
        TemplateStore reloaded = new TemplateStore(storage);
        assertTrue(reloaded.healthy());
        AppTemplate fetched = reloaded.getAppTemplate("work-social");
        assertEquals(created, fetched);

        // Rename preserves rules/scene and updates timestamp.
        AppTemplate renamed = reloaded.renameAppTemplate("work-social", "Work Chat", "Updated desc", 2000L);
        assertEquals("Work Chat", renamed.name());
        assertEquals("Updated desc", renamed.description());
        assertEquals(2000L, renamed.updatedAt());
        assertEquals(rules, renamed.rules());
        assertEquals(scene, renamed.mockScene());

        // Built-in templates cannot be modified, renamed, or deleted.
        assertThrows(IllegalArgumentException.class,
                () -> reloaded.renameAppTemplate("builtin:strict_privacy", "Hacked", "", 3000L));
        assertThrows(IllegalArgumentException.class,
                () -> reloaded.deleteAppTemplate("builtin:strict_privacy"));

        assertTrue(reloaded.deleteAppTemplate("work-social"));
        assertNull(reloaded.getAppTemplate("work-social"));
        assertFalse(reloaded.deleteAppTemplate("work-social"));
    }

    @Test
    public void customScopeTemplatesEnforceInstallationIsolationAndRoundTrip() throws Exception {
        MemoryStorage storage = new MemoryStorage();
        TemplateStore store = new TemplateStore(storage);

        ScopeTemplate portablePkg = new ScopeTemplate(
                "my-pay-apps", "My Payment Apps", "User allowlist", false,
                ScopeKind.PACKAGES, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                Set.of("com.tencent.mm", "com.eg.android.AlipayGphone"),
                "", -1, "", 100L, 100L);
        store.saveScopeTemplate(portablePkg);

        String fileUuid = UUID.randomUUID().toString();
        ScopeTemplate boundFiles = new ScopeTemplate(
                "work-docs-set", "Work Docs", "Bound to app A installation 1", false,
                ScopeKind.FILE_OBJECTS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                Set.of(fileUuid), "com.example.editor", 0, "inst-alpha", 100L, 100L);
        store.saveScopeTemplate(boundFiles);

        TemplateStore reloaded = new TemplateStore(storage);
        assertEquals(portablePkg, reloaded.getScopeTemplate("my-pay-apps"));
        assertEquals(boundFiles, reloaded.getScopeTemplate("work-docs-set"));

        ResourceAccess filesRead = new ResourceAccess(Resource.FILES, Operation.READ);
        // Visible only for exact matching (userId, packageName, installation).
        assertTrue(reloaded.listScopeTemplatesFor(filesRead, ScopeKind.FILE_OBJECTS, 0,
                "com.example.editor", "inst-alpha").stream().anyMatch(t -> t.id().equals("work-docs-set")));
        assertFalse(reloaded.listScopeTemplatesFor(filesRead, ScopeKind.FILE_OBJECTS, 0,
                "com.example.other", "inst-alpha").stream().anyMatch(t -> t.id().equals("work-docs-set")));
        assertFalse(reloaded.listScopeTemplatesFor(filesRead, ScopeKind.FILE_OBJECTS, 0,
                "com.example.editor", "inst-beta").stream().anyMatch(t -> t.id().equals("work-docs-set")));
        assertFalse(reloaded.listScopeTemplatesFor(filesRead, ScopeKind.FILE_OBJECTS, 10,
                "com.example.editor", "inst-alpha").stream().anyMatch(t -> t.id().equals("work-docs-set")));

        // Explicit FILE_OBJECTS without installation binding is rejected.
        assertThrows(IllegalArgumentException.class, () -> new ScopeTemplate(
                "unbound-files", "Bad", "", false,
                ScopeKind.FILE_OBJECTS, "", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                Set.of(fileUuid), "", -1, "", 100L, 100L));

        // Invalid personal-data field rejected.
        assertThrows(IllegalArgumentException.class, () -> new ScopeTemplate(
                "bad-field", "Bad Field", "", false,
                ScopeKind.PROVIDER_FIELDS, "CONTACTS", ScopeSelector.EXPLICIT,
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                Set.of("field:nonexistent_column"), "", -1, "", 100L, 100L));
    }

    @Test
    public void fullTemplateRejectsInstallationBoundUuidsAndUnsafeRules() {
        // IPC ALLOW without logicalPeers rejected.
        assertThrows(IllegalArgumentException.class, () -> new AppTemplate(
                "bad-ipc", "Bad IPC", "", false, 0L, 0L,
                Map.of(new ResourceAccess(Resource.IPC, Operation.CALL),
                        TemplateRule.of(ResourceRule.Action.ALLOW)),
                Map.of()));
        // FILES unscoped ALLOW rejected.
        assertThrows(IllegalArgumentException.class, () -> new AppTemplate(
                "bad-files", "Bad Files", "", false, 0L, 0L,
                Map.of(new ResourceAccess(Resource.FILES, Operation.READ),
                        TemplateRule.of(ResourceRule.Action.ALLOW)),
                Map.of()));
        // Personal-data object:<uuid> rejected in portable app template.
        assertThrows(IllegalArgumentException.class, () -> new AppTemplate(
                "bad-obj", "Bad Obj", "", false, 0L, 0L,
                Map.of(new ResourceAccess(Resource.CONTACTS, Operation.READ),
                        TemplateRule.withScope(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS,
                                Set.of("object:" + UUID.randomUUID()))),
                Map.of()));
        // Custom ID cannot use builtin: prefix.
        assertThrows(IllegalArgumentException.class, () -> new AppTemplate(
                "builtin:fake", "Fake", "", false, 0L, 0L, Map.of(), Map.of()));
        // ApplyMode parsing.
        assertEquals(ApplyMode.REPLACE, ApplyMode.parse("replace"));
        assertEquals(ApplyMode.MERGE, ApplyMode.parse("MERGE"));
        assertThrows(IllegalArgumentException.class, () -> ApplyMode.parse("invalid"));
    }

    @Test
    public void corruptedStoreFailsClosedWhileKeepingBuiltinsReadable() throws Exception {
        MemoryStorage storage = new MemoryStorage();
        TemplateStore store = new TemplateStore(storage);
        store.saveAppTemplate(new AppTemplate("good", "Good", "", false, 1L, 1L,
                Map.of(new ResourceAccess(Resource.NETWORK, Operation.CONNECT),
                        TemplateRule.of(ResourceRule.Action.DENY)), Map.of()));

        // Flip a byte to corrupt checksum.
        storage.data[storage.data.length - 1] ^= 0x55;
        TemplateStore corrupted = new TemplateStore(storage);
        assertFalse(corrupted.healthy());
        assertNotNull(corrupted.storageError());
        assertNotNull(corrupted.getAppTemplate("builtin:strict_privacy"));
        assertNull(corrupted.getAppTemplate("good"));
        // Writes must fail closed without overwriting corrupted storage.
        assertThrows(IOException.class, () -> corrupted.saveAppTemplate(
                new AppTemplate("other", "Other", "", false, 2L, 2L, Map.of(), Map.of())));
    }
}
