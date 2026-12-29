// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.Arrays;
import java.util.Objects;

public record ResourceAccess(Resource resource, Operation operation) {
    private static final ResourceAccess[][] TABLE;
    static final int[][] ORDINALS;
    static final ResourceAccess[] ALL;
    static final int[] ALL_HASHES;
    static final int[] RESOURCE_START;
    static final int[] RESOURCE_END;
    static final int COUNT;

    static {
        Resource[] resources = Resource.ALL;
        Operation[] ops = Operation.ALL;
        TABLE = new ResourceAccess[resources.length][ops.length];
        ORDINALS = new int[resources.length][ops.length];
        RESOURCE_START = new int[resources.length];
        RESOURCE_END = new int[resources.length];
        int total = 0;
        for (int r = 0; r < resources.length; r++) {
            Arrays.fill(ORDINALS[r], -1);
            total += resources[r].operationsArray.length;
        }
        ALL = new ResourceAccess[total];
        ALL_HASHES = new int[total];
        int idx = 0;
        for (int r = 0; r < resources.length; r++) {
            Resource res = resources[r];
            RESOURCE_START[r] = idx;
            for (Operation op : res.operationsArray) {
                ResourceAccess access = new ResourceAccess(res, op);
                TABLE[r][op.ordinal()] = access;
                ORDINALS[r][op.ordinal()] = idx;
                ALL[idx] = access;
                ALL_HASHES[idx] = access.hashCode();
                idx++;
            }
            RESOURCE_END[r] = idx;
        }
        COUNT = total;
    }

    public ResourceAccess {
        Objects.requireNonNull(resource);
        Objects.requireNonNull(operation);
        if (!resource.supportsOperation(operation)) {
            throw new IllegalArgumentException("Unsupported operation " + resource + "/" + operation);
        }
    }

    /** Returns the cached singleton ResourceAccess for a valid (resource, operation) pair. */
    public static ResourceAccess of(Resource resource, Operation operation) {
        Objects.requireNonNull(resource);
        Objects.requireNonNull(operation);
        ResourceAccess cached = TABLE[resource.ordinal()][operation.ordinal()];
        if (cached == null) {
            throw new IllegalArgumentException("Unsupported operation " + resource + "/" + operation);
        }
        return cached;
    }

    static int ordinalOf(Resource resource, Operation operation) {
        Objects.requireNonNull(resource);
        Objects.requireNonNull(operation);
        int ord = ORDINALS[resource.ordinal()][operation.ordinal()];
        if (ord < 0) {
            throw new IllegalArgumentException("Unsupported operation " + resource + "/" + operation);
        }
        return ord;
    }

    int ordinal() {
        return ORDINALS[resource.ordinal()][operation.ordinal()];
    }
}
