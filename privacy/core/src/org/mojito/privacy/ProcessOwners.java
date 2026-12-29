// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;

/** Only the trusted process-start path binds isolated children to their owner. */
public final class ProcessOwners {
    private final Map<Integer,Integer> owners = new HashMap<>();
    public synchronized void bind(int uid, int owner) {
        if (uid < 0 || owner < 0) throw new IllegalArgumentException("Invalid UID");
        owners.put(uid, owner);
    }
    public synchronized Integer ownerOf(int uid) { return owners.get(uid); }
    public synchronized Set<Integer> members(int owner) {
        Set<Integer> result = new TreeSet<>(); result.add(owner);
        owners.forEach((uid, parent) -> { if (parent == owner) result.add(uid); });
        return result;
    }
    public synchronized Set<Integer> knownUids() { return Set.copyOf(owners.keySet()); }
    public synchronized void forget(int uid) { owners.remove(uid); }
}
