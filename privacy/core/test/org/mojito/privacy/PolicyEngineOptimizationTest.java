// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import static org.junit.Assert.*;

import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import org.junit.Test;

/** Unit tests for zero-allocation policy engine redesign, lock-free AccessSessions, and zero-regex IpcTargets. */
public class PolicyEngineOptimizationTest {
    private static final String DIGEST_A = "a".repeat(64);
    private static final String DIGEST_B = "b".repeat(64);
    private static final Installation INST_A = new Installation(
            new Identity(0, "com.example.alpha", DIGEST_A), "00000000-0000-4000-8000-000000000001");
    private static final Installation INST_B = new Installation(
            new Identity(0, "com.example.beta", DIGEST_B), "00000000-0000-4000-8000-000000000002");

    @Test
    public void operationResourceAndAccessSingletonsAreCached() {
        assertArrayEquals(Operation.values(), Operation.ALL);
        assertArrayEquals(Resource.values(), Resource.ALL);
        assertSame(Resource.shippedV3Operations(), Resource.shippedV3Operations());
        assertEquals(7, Resource.shippedV3Operations().size());

        int totalValid = 0;
        for (Resource r : Resource.ALL) {
            Set<Operation> ops = r.operations();
            assertSame("operations() must return cached Set for " + r, ops, r.operations());
            Set<Operation> v2 = r.legacyV2Operations();
            assertSame("legacyV2Operations() must return cached Set for " + r, v2, r.legacyV2Operations());
            assertEquals(ops.size(), r.operationsArray.length);
            for (Operation op : Operation.ALL) {
                if (ops.contains(op)) {
                    totalValid++;
                    ResourceAccess cached1 = ResourceAccess.of(r, op);
                    ResourceAccess cached2 = ResourceAccess.of(r, op);
                    ResourceAccess direct = new ResourceAccess(r, op);
                    assertSame(cached1, cached2);
                    assertEquals(direct, cached1);
                    assertEquals(direct.hashCode(), cached1.hashCode());
                } else {
                    assertThrows(IllegalArgumentException.class, () -> ResourceAccess.of(r, op));
                    assertThrows(IllegalArgumentException.class, () -> new ResourceAccess(r, op));
                }
            }
        }
        assertEquals(ResourceAccess.COUNT, totalValid);
        assertThrows(NullPointerException.class, () -> ResourceAccess.of(null, Operation.READ));
        assertThrows(NullPointerException.class, () -> ResourceAccess.of(Resource.NETWORK, null));
    }

    @Test
    public void resourceRuleSingletonsIdempotenceAndV14Permutations() {
        assertSame(ResourceRule.ASK, ResourceRule.of(ResourceRule.Action.ASK));
        assertSame(ResourceRule.ALLOW, ResourceRule.of(ResourceRule.Action.ALLOW));
        assertSame(ResourceRule.DENY, ResourceRule.of(ResourceRule.Action.DENY));
        assertSame(ResourceRule.MOCK, ResourceRule.of(ResourceRule.Action.MOCK));
        assertThrows(NullPointerException.class, () -> ResourceRule.of(null));

        ResourceRule fgScoped = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.FOREGROUND, Set.of("a", "b"), Map.of());
        ResourceRule fgScopedCopy = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.FOREGROUND, Set.of("b", "a"), Map.of());
        ResourceRule mockText = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of(), Map.of("text", "hi"));

        // Idempotence & singleton fast-paths.
        assertSame(fgScoped, fgScoped.restrict(fgScoped));
        assertSame(fgScoped, fgScoped.restrict(fgScopedCopy));
        assertSame(fgScoped, fgScoped.restrict(ResourceRule.ALLOW));
        assertSame(fgScoped, ResourceRule.ALLOW.restrict(fgScoped));
        assertSame(mockText, mockText.restrict(ResourceRule.ALLOW));
        assertSame(mockText, ResourceRule.ALLOW.restrict(mockText));
        assertSame(ResourceRule.MOCK, ResourceRule.ALLOW.restrict(ResourceRule.MOCK));
        assertSame(ResourceRule.MOCK, ResourceRule.MOCK.restrict(ResourceRule.ALLOW));
        assertSame(ResourceRule.DENY, ResourceRule.DENY.restrict(fgScoped));
        assertSame(ResourceRule.DENY, fgScoped.restrict(ResourceRule.DENY));
        assertSame(ResourceRule.ASK, ResourceRule.ASK.restrict(fgScoped));

        // restrictAll single-element & singleton fast-paths.
        assertSame(ResourceRule.ALLOW, ResourceRule.restrictAll(null));
        assertSame(ResourceRule.ALLOW, ResourceRule.restrictAll(List.of()));
        assertSame(fgScoped, ResourceRule.restrictAll(List.of(fgScoped)));
        assertThrows(NullPointerException.class, () -> ResourceRule.restrictAll(Collections.singletonList(null)));
        assertSame(ResourceRule.ALLOW, ResourceRule.restrictAll(List.of(ResourceRule.ALLOW, ResourceRule.ALLOW)));
        assertSame(ResourceRule.MOCK, ResourceRule.restrictAll(List.of(ResourceRule.ALLOW, ResourceRule.MOCK)));

        // V-14 3-way permutation invariance.
        ResourceRule scopeAB = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.FOREGROUND, Set.of("a", "b"), Map.of());
        ResourceRule scopeBC = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.SESSION, Set.of("b", "c"), Map.of());
        ResourceRule mockB = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of("b", "d"), Map.of("k", "v"));
        ResourceRule expected = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.SESSION, Set.of("b"), Map.of("k", "v"));
        List<List<ResourceRule>> perms = List.of(
                List.of(scopeAB, scopeBC, mockB),
                List.of(scopeAB, mockB, scopeBC),
                List.of(scopeBC, scopeAB, mockB),
                List.of(scopeBC, mockB, scopeAB),
                List.of(mockB, scopeAB, scopeBC),
                List.of(mockB, scopeBC, scopeAB));
        for (List<ResourceRule> perm : perms) {
            assertEquals(expected, ResourceRule.restrictAll(perm));
        }

        // ASK must never mask disjoint scopes or conflicting mocks in any permutation.
        ResourceRule scopeOnlyA = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("a"), Map.of());
        ResourceRule scopeOnlyC = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("c"), Map.of());
        ResourceRule mockOther = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of("b"), Map.of("k", "other"));
        for (List<ResourceRule> perm : List.of(
                List.of(ResourceRule.ASK, scopeOnlyA, scopeOnlyC),
                List.of(scopeOnlyA, ResourceRule.ASK, scopeOnlyC),
                List.of(scopeOnlyC, scopeOnlyA, ResourceRule.ASK),
                List.of(ResourceRule.ASK, mockB, mockOther),
                List.of(mockB, ResourceRule.ASK, mockOther),
                List.of(mockOther, mockB, ResourceRule.ASK))) {
            assertSame(ResourceRule.DENY, ResourceRule.restrictAll(perm));
        }
    }

    @Test
    public void flatPolicyOrdinalTableEqualityHashCodeAndOperations() {
        // Absent vs explicit ASK must remain distinct in operationRules() and equals().
        assertTrue(Policy.DEFAULT.operationRules().isEmpty());
        assertTrue(Policy.DEFAULT.rules().isEmpty());
        Policy explicitAsk = Policy.DEFAULT.with(Resource.NETWORK, ResourceRule.ASK);
        assertEquals(1, explicitAsk.operationRules().size());
        assertEquals(1, explicitAsk.rules().size());
        assertNotEquals(Policy.DEFAULT, explicitAsk);
        assertEquals(ResourceRule.ASK, Policy.DEFAULT.rule(Resource.NETWORK, Operation.CONNECT));
        assertEquals(ResourceRule.ASK, explicitAsk.rule(Resource.NETWORK, Operation.CONNECT));

        Policy removed = explicitAsk.without(Set.of(ResourceAccess.of(Resource.NETWORK, Operation.CONNECT)));
        assertEquals(Policy.DEFAULT, removed);
        assertEquals(Policy.DEFAULT.hashCode(), removed.hashCode());
        assertSame(Policy.DEFAULT, Policy.DEFAULT.without(Set.of(ResourceAccess.of(Resource.NETWORK, Operation.CONNECT))));

        // Unsupported operations throw IAE on rule() and with().
        assertThrows(IllegalArgumentException.class, () -> Policy.DEFAULT.rule(Resource.NETWORK, Operation.READ));
        assertThrows(IllegalArgumentException.class,
                () -> Policy.DEFAULT.with(Resource.NETWORK, Operation.READ, ResourceRule.ALLOW));
        assertThrows(NullPointerException.class, () -> Policy.DEFAULT.rule(null, Operation.READ));
        assertThrows(NullPointerException.class, () -> Policy.DEFAULT.rule(Resource.NETWORK, null));
        assertThrows(NullPointerException.class, () -> Policy.DEFAULT.rule((ResourceAccess) null));
        assertThrows(NullPointerException.class, () -> Policy.DEFAULT.rule((Resource) null));

        // Multi-op resource summary uses V-14 restriction (disjoint scopes + ASK => DENY).
        ResourceRule scA = new ResourceRule(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("a"), Map.of());
        ResourceRule scB = new ResourceRule(ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("b"), Map.of());
        Policy mixedClip = Policy.DEFAULT
                .with(Resource.CLIPBOARD, Operation.READ, scA)
                .with(Resource.CLIPBOARD, Operation.WRITE, scB);
        assertEquals(ResourceRule.DENY, mixedClip.rule(Resource.CLIPBOARD));

        // restrictConfigured modifies ONLY entries present in ceiling.
        Policy base = Policy.DEFAULT.with(Resource.NETWORK, ResourceRule.ALLOW)
                .with(Resource.CLIPBOARD, Operation.READ, ResourceRule.ALLOW);
        Policy ceiling = Policy.DEFAULT.with(Resource.CLIPBOARD, Operation.READ, ResourceRule.DENY);
        Policy capped = base.restrictConfigured(ceiling);
        assertEquals(ResourceRule.ALLOW, capped.rule(Resource.NETWORK, Operation.CONNECT));
        assertEquals(ResourceRule.DENY, capped.rule(Resource.CLIPBOARD, Operation.READ));
        assertFalse(capped.operationRules().containsKey(ResourceAccess.of(Resource.CLIPBOARD, Operation.WRITE)));
        assertSame(base, base.restrictConfigured(Policy.DEFAULT));

        // withDefaults fills ASK/absent entries from defaults while keeping explicit rules.
        Policy defaults = Policy.systemAppDefaults(true);
        Policy withDef = Policy.DEFAULT.with(Resource.NETWORK, ResourceRule.DENY).withDefaults(defaults);
        assertTrue(withDef.denyNetwork());
        assertFalse(withDef.filterPackages());
        assertEquals(ResourceAccess.COUNT, withDef.operationRules().size());

        // Exact hashCode parity with Objects.hash(operationRules(), sceneFields()) across all constructors/mutators.
        Policy withScene = Policy.DEFAULT
                .with(Resource.LOCATION, Operation.READ, ResourceRule.MOCK)
                .withScene(Map.of("latitude", "31.2", "longitude", "121.5"));
        Policy legacy = Policy.legacy(true, false, true, true, Set.of("com.a"), false, Set.of(), false, Set.of());
        Policy restricted = withScene.restrict(Policy.SYSTEM);
        Policy restrictedAll = Policy.restrictAll(List.of(withScene, Policy.SYSTEM, withDef));
        for (Policy p : List.of(Policy.DEFAULT, Policy.LOCKDOWN, Policy.SYSTEM, defaults,
                explicitAsk, mixedClip, capped, withDef, withScene, legacy, restricted, restrictedAll)) {
            int expectedHash = Objects.hash(p.operationRules(), p.sceneFields());
            assertEquals("hashCode mismatch for policy", expectedHash, p.hashCode());
            // Round-trip via fromOperations produces equal Policy with same hashCode.
            Policy rebuilt = Policy.fromOperations(p.operationRules(), p.sceneFields());
            assertEquals(p, rebuilt);
            assertEquals(p.hashCode(), rebuilt.hashCode());
        }
    }

    @Test
    public void accessSessionsLockFreeParityWithEffective() {
        AccessSessions sessions = new AccessSessions();
        int uid = 10042;
        List<Installation> idsA = List.of(INST_A);
        List<Installation> idsB = List.of(INST_B);

        ResourceAccess net = ResourceAccess.of(Resource.NETWORK, Operation.CONNECT);
        ResourceAccess locRead = ResourceAccess.of(Resource.LOCATION, Operation.READ);
        ResourceAccess cam = ResourceAccess.of(Resource.CAMERA, Operation.USE);
        ResourceAccess mic = ResourceAccess.of(Resource.MICROPHONE, Operation.USE);

        ResourceRule alwaysAllow = ResourceRule.ALLOW;
        ResourceRule fgMock = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.FOREGROUND, Set.of(), Map.of());
        ResourceRule sessAllow = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.SESSION, Set.of(), Map.of());
        ResourceRule sessMock = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.SESSION, Set.of(), Map.of());

        Policy policy = Policy.DEFAULT
                .with(net, alwaysAllow)
                .with(locRead, fgMock)
                .with(cam, sessAllow)
                .with(mic, sessMock);

        Runnable assertParity = () -> {
            for (List<Installation> ids : List.of(idsA, idsB)) {
                Policy eff = sessions.effective(uid, ids, policy);
                for (ResourceAccess access : List.of(net, locRead, cam, mic,
                        ResourceAccess.of(Resource.CLIPBOARD, Operation.READ))) {
                    ResourceRule saved = policy.rule(access);
                    ResourceRule expected = eff.rule(access);
                    ResourceRule actual = sessions.effectiveRule(uid, ids, access.resource(), access.operation(), saved);
                    assertEquals("effectiveRule mismatch for " + access, expected, actual);
                    boolean active = sessions.isRuleActive(uid, ids, access, saved);
                    boolean active2 = sessions.isRuleActive(uid, ids, access.resource(), access.operation(), saved);
                    assertEquals(active, active2);
                    assertEquals(active ? saved : ResourceRule.DENY, expected);
                }
            }
        };

        // Background initial state: ALWAYS active, FOREGROUND & SESSION inactive.
        assertParity.run();
        assertTrue(sessions.isRuleActive(uid, idsA, net, alwaysAllow));
        assertFalse(sessions.isRuleActive(uid, idsA, locRead, fgMock));
        assertFalse(sessions.isRuleActive(uid, idsA, cam, sessAllow));

        // Pending grant while backgrounded: stays inactive until foreground.
        sessions.grant(uid, cam, idsA);
        assertParity.run();
        assertFalse(sessions.isRuleActive(uid, idsA, cam, sessAllow));

        // Enter foreground -> FOREGROUND active, pending SESSION grant binds & activates!
        assertTrue(sessions.foreground(uid, true));
        long session1 = sessions.session(uid);
        assertParity.run();
        assertTrue(sessions.isRuleActive(uid, idsA, locRead, fgMock));
        assertTrue(sessions.isRuleActive(uid, idsA, cam, sessAllow));
        assertFalse(sessions.isRuleActive(uid, idsB, cam, sessAllow));
        assertFalse(sessions.isRuleActive(uid, idsA, mic, sessMock));

        // grantCurrentSession succeeds on current session, fails on wrong session.
        assertFalse(sessions.grantCurrentSession(uid, mic, idsA, session1 + 1));
        assertTrue(sessions.grantCurrentSession(uid, mic, idsA, session1));
        assertParity.run();
        assertTrue(sessions.isRuleActive(uid, idsA, mic, sessMock));

        // Revoke mic only: cam remains active.
        sessions.revoke(uid, mic);
        assertParity.run();
        assertTrue(sessions.isRuleActive(uid, idsA, cam, sessAllow));
        assertFalse(sessions.isRuleActive(uid, idsA, mic, sessMock));

        // Background then foreground again -> session advances; old session grant expires, FOREGROUND resumes.
        assertTrue(sessions.foreground(uid, false));
        assertParity.run();
        assertFalse(sessions.isRuleActive(uid, idsA, locRead, fgMock));
        assertFalse(sessions.isRuleActive(uid, idsA, cam, sessAllow));

        assertTrue(sessions.foreground(uid, true));
        assertParity.run();
        assertTrue(sessions.isRuleActive(uid, idsA, locRead, fgMock));
        assertFalse(sessions.isRuleActive(uid, idsA, cam, sessAllow));

        // Forget clears everything.
        sessions.grant(uid, Resource.CAMERA, idsA);
        assertTrue(sessions.isRuleActive(uid, idsA, cam, sessAllow));
        sessions.forget(uid);
        assertParity.run();
        assertFalse(sessions.isForeground(uid));
        assertEquals(0L, sessions.session(uid));
        assertFalse(sessions.isRuleActive(uid, idsA, locRead, fgMock));
        assertFalse(sessions.isRuleActive(uid, idsA, cam, sessAllow));

        // Invalid (resource, operation) throws IAE.
        assertThrows(IllegalArgumentException.class,
                () -> sessions.isRuleActive(uid, idsA, Resource.NETWORK, Operation.READ, alwaysAllow));
    }

    @Test
    public void accessSessionsConcurrentReadWriteStress() throws Exception {
        AccessSessions sessions = new AccessSessions();
        int uid = 10099;
        List<Installation> ids = List.of(INST_A);
        ResourceAccess cam = ResourceAccess.of(Resource.CAMERA, Operation.USE);
        ResourceRule sessRule = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.SESSION, Set.of(), Map.of());
        ResourceRule fgRule = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.FOREGROUND, Set.of(), Map.of());
        Policy policy = Policy.DEFAULT.with(cam, sessRule).with(Resource.LOCATION, Operation.READ, fgRule);

        AtomicBoolean stop = new AtomicBoolean(false);
        AtomicReference<Throwable> failure = new AtomicReference<>();
        ExecutorService pool = Executors.newFixedThreadPool(6);
        List<Future<?>> readers = new ArrayList<>();
        for (int t = 0; t < 4; t++) {
            readers.add(pool.submit(() -> {
                try {
                    while (!stop.get()) {
                        sessions.isRuleActive(uid, ids, cam, sessRule);
                        sessions.effectiveRule(uid, ids, Resource.CAMERA, Operation.USE, sessRule);
                        Policy eff = sessions.effective(uid, ids, policy);
                        ResourceRule r = eff.rule(cam);
                        if (r != sessRule && r != ResourceRule.DENY) {
                            throw new AssertionError("Unexpected effective rule: " + r);
                        }
                    }
                } catch (Throwable err) {
                    failure.compareAndSet(null, err);
                }
            }));
        }
        Future<?> writer = pool.submit(() -> {
            try {
                for (int i = 0; i < 4000; i++) {
                    sessions.foreground(uid, true);
                    sessions.grant(uid, cam, ids);
                    long s = sessions.session(uid);
                    sessions.grantCurrentSession(uid, cam, ids, s);
                    if ((i & 3) == 0) sessions.revoke(uid, cam);
                    sessions.foreground(uid, false);
                    if ((i & 7) == 0) sessions.forget(uid);
                }
            } catch (Throwable err) {
                failure.compareAndSet(null, err);
            } finally {
                stop.set(true);
            }
        });
        writer.get(15, TimeUnit.SECONDS);
        for (Future<?> f : readers) f.get(15, TimeUnit.SECONDS);
        pool.shutdownNow();
        assertNull("Concurrent failure: " + failure.get(), failure.get());

        // After final forget, state is clean.
        sessions.forget(uid);
        assertFalse(sessions.isRuleActive(uid, ids, cam, sessRule));
        assertFalse(sessions.isRuleActive(uid, ids, Resource.LOCATION, Operation.READ, fgRule));
    }

    @Test
    public void ipcTargetsZeroRegexAndCallerIdentityCacheReference() {
        String hex = "0123456789abcdef0123456789abcdef";
        IpcTargets.Target valid = IpcTargets.parse("10002@" + hex);
        assertEquals(10002, valid.uid());
        assertEquals(hex, valid.identity());
        assertEquals("10002@" + hex, valid.reference());
        assertEquals(16, valid.bytes().length);

        // User 0 low system UID >= 1000 and secondary user app UID accepted.
        assertEquals(1000, IpcTargets.parse("1000@" + hex).uid());
        assertEquals(110002, IpcTargets.parse("110002@" + hex).uid());

        // Invalid UIDs and hex formats rejected.
        for (String bad : List.of(
                "999@" + hex,
                "0@" + hex,
                "-10002@" + hex,
                "100999@" + hex,
                "010002@" + hex,
                "+10002@" + hex,
                "10002@" + hex.toUpperCase(Locale.ROOT),
                "10002@" + hex.substring(0, 31),
                "10002@" + hex + "0",
                "10002@" + "g".repeat(32),
                "10002",
                "10002@" + hex + "@extra",
                "@" + hex,
                "abc@" + hex,
                "\u0661\u0660\u0660\u0660\u0662@" + hex)) {
            assertThrows("Expected IAE for: " + bad, IllegalArgumentException.class, () -> IpcTargets.parse(bad));
        }
        assertThrows(NullPointerException.class, () -> IpcTargets.parse(null));
        assertThrows(NullPointerException.class, () -> new IpcTargets.Target(10002, null));
        assertThrows(IllegalArgumentException.class, () -> new IpcTargets.Target(-1, null));

        // revokedTargets short-circuit & precision.
        ResourceRule grantPeer = new ResourceRule(
                ResourceRule.Action.ALLOW, ResourceRule.Lifetime.ALWAYS, Set.of("10002@" + hex), Map.of());
        Policy callOnly = Policy.DEFAULT.with(Resource.IPC, Operation.CALL, grantPeer);
        Policy callAndDel = callOnly.with(Resource.IPC, Operation.DELEGATE, grantPeer);
        assertEquals(Set.of(), IpcTargets.revokedTargets(10001, callAndDel, callAndDel));
        assertEquals(Set.of(), IpcTargets.revokedTargets(10001, Policy.DEFAULT, Policy.LOCKDOWN));
        assertEquals(Set.of(), IpcTargets.revokedTargets(10001, callOnly, callAndDel));
        assertEquals(Set.of(valid), IpcTargets.revokedTargets(10001, callAndDel, callOnly));
        assertEquals(Set.of(valid), IpcTargets.revokedTargets(10001, callOnly, Policy.DEFAULT));

        // CallerIdentityCache.Entry precomputed kernelIdentityHex and bound ipcReference.
        CallerIdentityCache cache = new CallerIdentityCache();
        assertTrue(cache.publish(cache.begin(10055), List.of(INST_A)));
        CallerIdentityCache.Entry entry = cache.entry(10055);
        assertNotNull(entry);
        String expectedRef = IpcTargets.reference(10055, entry.kernelIdentity());
        assertEquals(HexFormat.of().formatHex(entry.kernelIdentity()), entry.kernelIdentityHex());
        String ref1 = entry.ipcReference(10055);
        String ref2 = entry.ipcReference(10055);
        assertSame("Bound UID ipcReference must return cached String instance", ref1, ref2);
        assertEquals(expectedRef, ref1);
        assertEquals(IpcTargets.reference(10056, entry.kernelIdentity()), entry.ipcReference(10056));
        assertThrows(IllegalArgumentException.class, () -> entry.ipcReference(999));
        assertThrows(IllegalArgumentException.class, () -> entry.ipcReference(-1));
        assertThrows(IllegalArgumentException.class, () -> entry.ipcReference(100500));

        // Standalone Entry (unbound) and empty Entry.
        CallerIdentityCache.Entry standalone = new CallerIdentityCache.Entry(List.of(INST_A), Map.of());
        assertEquals(entry, standalone);
        assertEquals(entry.hashCode(), standalone.hashCode());
        assertEquals(expectedRef, standalone.ipcReference(10055));

        CallerIdentityCache.Entry empty = new CallerIdentityCache.Entry(List.of(), Map.of());
        assertThrows(IllegalStateException.class, empty::kernelIdentity);
        assertThrows(IllegalStateException.class, empty::kernelIdentityHex);
        assertThrows(IllegalStateException.class, () -> empty.ipcReference(10055));
    }

    @Test
    public void mockEnvironmentMergeRuleFieldsFastPathAndConflicts() {
        // Fast path returns Map.of() singleton when empty & no scene mock fields.
        Map<String, String> emptyMerged = MockEnvironment.mergeRuleFields(Map.of(), new ResourceRule[ResourceAccess.COUNT]);
        assertSame(Map.of(), emptyMerged);
        Map<String, String> nonSceneMock = MockEnvironment.mergeRuleFields(
                Map.of(),
                Map.of(ResourceAccess.of(Resource.CLIPBOARD, Operation.READ),
                        new ResourceRule(ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS,
                                Set.of(), Map.of("text", "clipped"))));
        assertSame(Map.of(), nonSceneMock);

        // Saved fields preserved without conflict.
        Map<String, String> savedOnly = MockEnvironment.mergeRuleFields(
                Map.of("latitude", "39.9", "longitude", "116.4"),
                new ResourceRule[ResourceAccess.COUNT]);
        assertEquals("39.9", savedOnly.get("latitude"));
        assertEquals("116.4", savedOnly.get("longitude"));

        // Conflicting per-operation scene mock fragments throw IAE.
        ResourceRule lat1 = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of(), Map.of("latitude", "1.0"));
        ResourceRule lat2 = new ResourceRule(
                ResourceRule.Action.MOCK, ResourceRule.Lifetime.ALWAYS, Set.of(), Map.of("latitude", "2.0"));
        assertThrows(IllegalArgumentException.class, () -> Policy.fromOperations(Map.of(
                ResourceAccess.of(Resource.LOCATION, Operation.READ), lat1,
                ResourceAccess.of(Resource.LOCATION, Operation.OBSERVE), lat2)));
        assertThrows(IllegalArgumentException.class, () -> Policy.DEFAULT
                .with(Resource.LOCATION, Operation.READ, lat1)
                .with(Resource.LOCATION, Operation.OBSERVE, lat2));
    }

    @Test
    public void environmentTemplatesSplitLookupConsistency() {
        var apps = EnvironmentTemplates.builtinAppTemplates();
        assertEquals(8, apps.size());
        for (var tpl : apps) {
            assertSame(tpl, EnvironmentTemplates.builtinAppTemplate(tpl.id()));
        }
        var scopes = EnvironmentTemplates.builtinScopeTemplates();
        assertTrue(scopes.size() >= 30);
        for (var tpl : scopes) {
            assertSame(tpl, EnvironmentTemplates.builtinScopeTemplate(tpl.id()));
        }
    }

    @Test
    public void policyHasExplicitRuleAndSnapshotFastPaths() throws Exception {
        assertFalse(Policy.DEFAULT.hasExplicitRule(Resource.PACKAGES, Operation.DISCOVER));
        assertFalse(Policy.DEFAULT.hasExplicitRule(Resource.LOCATION, Operation.READ));

        Policy locOnly = Policy.DEFAULT.with(Resource.LOCATION, Operation.READ, ResourceRule.DENY);
        assertTrue(locOnly.hasExplicitRule(Resource.LOCATION, Operation.READ));
        assertFalse(locOnly.hasExplicitRule(Resource.PACKAGES, Operation.DISCOVER));

        Policy explicitAsk = Policy.DEFAULT.with(Resource.PACKAGES, Operation.DISCOVER, ResourceRule.ASK);
        assertTrue(explicitAsk.hasExplicitRule(Resource.PACKAGES, Operation.DISCOVER));

        // Empty store fast path returns Policy.DEFAULT without mutating state.
        PolicyStore.Storage storage = new PolicyStore.Storage() {
            byte[] data;
            @Override public byte[] read() { return data; }
            @Override public void writeAtomic(byte[] bytes) { data = bytes.clone(); }
            @Override public void backupBeforeMigration(byte[] bytes, int schema) {}
        };
        PolicyStore store = new PolicyStore(storage);
        PolicyStore.Snapshot emptySnap = store.snapshot(List.of(INST_A), true);
        assertTrue(emptySnap.healthy());
        assertSame(Policy.DEFAULT, emptySnap.policy());
        assertEquals(0L, emptySnap.version());

        // Single-installation fast path matches multi-installation path after rule write.
        store.update(List.of(INST_A), locOnly, 0L);
        PolicyStore.Snapshot singleSnap = store.snapshot(List.of(INST_A), true);
        assertTrue(singleSnap.healthy());
        assertEquals(1L, singleSnap.version());
        assertEquals(ResourceRule.Action.DENY, singleSnap.policy().rule(Resource.LOCATION, Operation.READ).action());
        assertEquals(ResourceRule.Action.ASK, singleSnap.policy().rule(Resource.PACKAGES, Operation.DISCOVER).action());
    }

    @Test
    public void accessAuditRecordBatchPreservesCountsAndBounds() {
        AccessAudit audit = new AccessAudit();
        AccessAudit.Key denyKey = new AccessAudit.Key(
                10123, "com.example.app", Resource.PACKAGES, Operation.DISCOVER.name(),
                1L, ResourceRule.Action.DENY, "pm.shouldFilterApplication");
        AccessAudit.Key allowKey = new AccessAudit.Key(
                10123, "com.example.app", Resource.DEVICE_INFO, Operation.READ.name(),
                1L, ResourceRule.Action.ALLOW, "settings.android_id");

        audit.recordBatch(denyKey, 1000L, 1200L, 250L);
        audit.recordBatch(denyKey, 900L, 1500L, 50L);
        audit.recordBatch(allowKey, 2000L, 2100L, 17L);

        assertEquals(1, audit.nonAllowEventCount());
        assertEquals(1, audit.allowEventCount());
        List<AccessAudit.Event> snap = audit.snapshot(2500L);
        assertEquals(2, snap.size());

        AccessAudit.Event denyEv = snap.stream().filter(e -> e.key().equals(denyKey)).findFirst().orElseThrow();
        assertEquals(900L, denyEv.first());
        assertEquals(1500L, denyEv.last());
        assertEquals(300L, denyEv.count());

        AccessAudit.Event allowEv = snap.stream().filter(e -> e.key().equals(allowKey)).findFirst().orElseThrow();
        assertEquals(2000L, allowEv.first());
        assertEquals(2100L, allowEv.last());
        assertEquals(17L, allowEv.count());
    }
}
