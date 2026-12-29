// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.Set;
import static org.mojito.privacy.Operation.*;

/** Typed resources, not a claim that an adapter is implemented for every resource. */
public enum Resource {
    NATIVE_FILE_PROBE(false, ops(READ), ops(READ)),
    NETWORK(false, ops(CONNECT), ops(CONNECT)),
    CLIPBOARD(true, ops(READ, WRITE, OBSERVE), ops(READ, WRITE, OBSERVE)),
    PACKAGES(true, ops(DISCOVER), ops(DISCOVER)),
    DEBUG_SETTINGS(true, ops(READ), ops(READ)),
    LOCATION(true, ops(READ, OBSERVE, WRITE), ops(READ, OBSERVE)),
    WIFI_INFO(true, ops(READ, OBSERVE, DISCOVER, CONNECT, WRITE), ops(READ, OBSERVE)),
    BLUETOOTH_INFO(true, ops(READ, OBSERVE, DISCOVER, CONNECT, WRITE), ops(READ, OBSERVE)),
    SENSORS(true, ops(READ, OBSERVE), ops(READ, OBSERVE)),
    DEVICE_INFO(true, ops(READ), ops(READ)),
    CONTACTS(true, ops(READ, WRITE, OBSERVE), ops(READ, WRITE, OBSERVE)),
    CALENDAR(true, ops(READ, WRITE, OBSERVE), ops(READ, WRITE, OBSERVE)),
    ACCOUNTS(true, ops(READ, WRITE, OBSERVE, CALL), ops(READ, WRITE)),
    MEDIA(true, ops(READ, WRITE, OBSERVE), ops(READ, WRITE, OBSERVE)),
    FILES(true, ops(READ, WRITE, OBSERVE, DELEGATE, ENUMERATE, CREATE, DELETE, RENAME, LINK), ops(READ, WRITE, OBSERVE)),
    IPC(false, ops(CALL, DELEGATE), ops(CALL)),
    CAMERA(true, ops(USE), ops(USE)),
    MICROPHONE(true, ops(USE), ops(USE)),
    SCREEN_CAPTURE(true, ops(USE), ops(USE)),
    USB(false, ops(USE), ops(USE)),
    NOTIFICATIONS(false, ops(READ, WRITE, OBSERVE), ops(READ, WRITE, OBSERVE)),
    ACCESSIBILITY(false, ops(USE), ops(USE)),
    INPUT_METHOD(false, ops(USE), ops(USE)),
    BACKGROUND(false, ops(RUN), ops(RUN)),
    EXPORT(false, ops(Operation.EXPORT), ops(Operation.EXPORT));

    public static final Resource[] ALL = values();

    /** Lazy holder avoids static initialization cycle between Resource and ResourceAccess. */
    private static final class ShippedV3Holder {
        private static final Set<ResourceAccess> OPERATIONS = Set.of(
                ResourceAccess.of(NETWORK, CONNECT),
                ResourceAccess.of(PACKAGES, DISCOVER),
                ResourceAccess.of(DEBUG_SETTINGS, READ),
                ResourceAccess.of(NATIVE_FILE_PROBE, READ),
                ResourceAccess.of(CLIPBOARD, READ),
                ResourceAccess.of(CLIPBOARD, WRITE),
                ResourceAccess.of(CLIPBOARD, OBSERVE));
    }

    public final boolean supportsMock;
    final Operation[] operationsArray;
    private final Set<Operation> operations;
    private final Set<Operation> legacyV2Operations;
    private final int operationMask;

    private static Operation[] ops(Operation... ops) {
        return ops;
    }

    Resource(boolean supportsMock, Operation[] operations, Operation[] legacyV2Operations) {
        this.supportsMock = supportsMock;
        this.operationsArray = operations;
        this.operations = Set.of(operations);
        this.legacyV2Operations = Set.of(legacyV2Operations);
        int mask = 0;
        for (Operation op : operations) {
            mask |= 1 << op.ordinal();
        }
        this.operationMask = mask;
    }

    public Set<Operation> operations() {
        return operations;
    }

    boolean supportsOperation(Operation operation) {
        return (operationMask & (1 << operation.ordinal())) != 0;
    }

    /** Frozen schema-2 interpretation: adding an operation must not enlarge an old grant. */
    public Set<Operation> legacyV2Operations() {
        return legacyV2Operations;
    }

    /** Adapters actually shipped before capability provenance was persisted. Never extend this. */
    public static Set<ResourceAccess> shippedV3Operations() {
        return ShippedV3Holder.OPERATIONS;
    }

    public boolean supportsMock(Operation operation) {
        return supportsMock
                && !(this == FILES && (operation == ENUMERATE || operation == CREATE || operation == DELETE || operation == RENAME || operation == LINK))
                && !(this == LOCATION && operation == WRITE)
                && !((this == WIFI_INFO || this == BLUETOOTH_INFO) && operation != READ && operation != OBSERVE)
                && !(this == ACCOUNTS && operation == CALL);
    }
}
