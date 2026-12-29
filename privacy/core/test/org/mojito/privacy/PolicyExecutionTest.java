// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import static org.junit.Assert.*;
import java.io.IOException;
import java.util.List;
import java.util.Map;
import org.junit.Test;

public class PolicyExecutionTest {
    private static final Installation A = new Installation(new Identity(0, "test.a", "a".repeat(64)),
            "00000000-0000-4000-8000-000000000001");
    private static final Installation B = new Installation(new Identity(0, "test.b", "b".repeat(64)),
            "00000000-0000-4000-8000-000000000002");
    private static final ResourceAccess RUN = new ResourceAccess(Resource.BACKGROUND, Operation.RUN);
    private static final Policy ALLOWED = Policy.DEFAULT.with(RUN, ResourceRule.ALLOW);
    private static class Memory implements PolicyStore.Storage {
        byte[] bytes;
        boolean fail;
        public byte[] read() { return bytes; }
        public void backupBeforeMigration(byte[] data, int schema) {}
        public void writeAtomic(byte[] data) throws IOException {
            if (fail) throw new IOException("disk full");
            bytes = data.clone();
        }
    }
    private static PolicyStore.Snapshot execution(PolicyStore store, Installation id) {
        return store.executionSnapshot(List.of(id), true, Map.of(id, ALLOWED));
    }
    @Test public void otherApplicationSaveKeepsExecution() throws Exception {
        PolicyStore store = new PolicyStore(new Memory());
        var before = execution(store, A);
        store.update(List.of(B), Policy.LOCKDOWN, store.version());
        assertEquals(before, execution(store, A));
        assertTrue(store.version() > before.version());
    }
    @Test public void denyRestoreWithoutReadRetiresOldRun() throws Exception {
        PolicyStore store = new PolicyStore(new Memory());
        long original = execution(store, A).version();
        store.update(List.of(A), Policy.DEFAULT.with(RUN, ResourceRule.DENY), store.version());
        store.update(List.of(A), Policy.DEFAULT, store.version());
        assertTrue(execution(store, A).version() > original);
        assertFalse(store.operationCurrent(List.of(A), Map.of(A, ALLOWED), RUN, original));
    }
    @Test public void ipcChangeKeepsUninterruptedRunButNewRunDenialRevokes() throws Exception {
        PolicyStore store = new PolicyStore(new Memory());
        long original = execution(store, A).version();
        store.update(List.of(A), Policy.DEFAULT.with(Resource.IPC, Operation.CALL, ResourceRule.DENY), store.version());
        assertTrue(execution(store, A).version() > original);
        assertTrue(store.operationCurrent(List.of(A), Map.of(A, ALLOWED), RUN, original));
        store.update(List.of(A), Policy.DEFAULT.with(RUN, ResourceRule.DENY), store.version());
        assertFalse(store.operationCurrent(List.of(A), Map.of(A, ALLOWED), RUN, original));
    }
    @Test public void failedSaveAndEquivalentDefaultKeepExecution() throws Exception {
        Memory memory = new Memory();
        PolicyStore store = new PolicyStore(memory);
        var before = execution(store, A);
        memory.fail = true;
        assertThrows(IOException.class, () -> store.update(List.of(A), Policy.LOCKDOWN, store.version()));
        assertEquals(before, execution(store, A));
        memory.fail = false;
        store.update(List.of(A), ALLOWED, store.version());
        assertEquals(before, execution(store, A));
    }
    @Test public void sharedUidAndChangedRoleDefaultsAdvanceExecution() throws Exception {
        PolicyStore store = new PolicyStore(new Memory());
        Map<Installation,Policy> defaults = Map.of(A, ALLOWED, B, ALLOWED);
        var shared = store.executionSnapshot(List.of(A, B), true, defaults);
        store.update(List.of(B), Policy.DEFAULT.with(RUN, ResourceRule.DENY), store.version());
        var denied = store.executionSnapshot(List.of(B, A), true, defaults);
        assertTrue(denied.version() > shared.version());
        assertEquals(ResourceRule.Action.DENY, denied.policy().rule(RUN).action());
        long old = execution(store, A).version();
        var roleChange = store.executionSnapshot(List.of(A), true, Map.of(A, Policy.LOCKDOWN));
        assertTrue(roleChange.version() > old);
        assertFalse(store.operationCurrent(List.of(A), Map.of(A, ALLOWED), RUN, old));
    }
    @Test public void ordinaryInternetDefaultAllowsNetworkUntilExplicitlyDeniedOrRestricted() throws Exception {
        PolicyStore store = new PolicyStore(new Memory());
        Policy internetDefault = Policy.DEFAULT.with(Resource.NETWORK, Operation.CONNECT, ResourceRule.ALLOW);
        var defaultSnap = store.executionSnapshot(List.of(A), true, Map.of(A, internetDefault));
        assertFalse(defaultSnap.policy().denyNetwork());
        assertEquals(ResourceRule.Action.ALLOW,
                defaultSnap.policy().rule(Resource.NETWORK, Operation.CONNECT).action());
        assertEquals(ResourceRule.Action.ASK,
                defaultSnap.policy().rule(Resource.LOCATION, Operation.READ).action());
        assertEquals(ResourceRule.Action.ASK,
                defaultSnap.policy().rule(Resource.IPC, Operation.CALL).action());

        store.update(List.of(A), Policy.DEFAULT.with(Resource.NETWORK, Operation.CONNECT, ResourceRule.DENY),
                store.version());
        var deniedSnap = store.executionSnapshot(List.of(A), true, Map.of(A, internetDefault));
        assertTrue(deniedSnap.policy().denyNetwork());
        assertEquals(ResourceRule.Action.DENY,
                deniedSnap.policy().rule(Resource.NETWORK, Operation.CONNECT).action());

        store.update(List.of(A), Policy.DEFAULT, store.version());
        var restoredSnap = store.executionSnapshot(List.of(A), true, Map.of(A, internetDefault));
        assertFalse(restoredSnap.policy().denyNetwork());

        var mixedSharedUid = store.executionSnapshot(
                List.of(A, B), true, Map.of(A, internetDefault, B, Policy.DEFAULT));
        assertTrue(mixedSharedUid.policy().denyNetwork());
        assertEquals(ResourceRule.Action.ASK,
                mixedSharedUid.policy().rule(Resource.NETWORK, Operation.CONNECT).action());

        assertTrue(defaultSnap.policy().restrict(Policy.LOCKDOWN).denyNetwork());
    }
}
