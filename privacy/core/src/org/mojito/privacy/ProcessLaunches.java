// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.HashMap;
import java.util.Map;

/** Trusted launch intervals, serialized by the service's policy lock. */
public final class ProcessLaunches {
    private long sequence;
    private final java.util.Set<Integer> uncertain=new java.util.HashSet<>();
    private final Map<Long,Integer> owners=new HashMap<>();
    public long begin(int owner){long ticket=++sequence;owners.put(ticket,owner);return ticket;}
    public int finish(long ticket){
        Integer owner=owners.remove(ticket);
        if(owner==null)throw new IllegalStateException("Unknown launch ticket");
        return owner;
    }
    public int fail(long ticket){
        Integer owner=owners.get(ticket);
        if(owner==null)throw new IllegalStateException("Unknown launch ticket");
        uncertain.add(owner);return owner;
    }
    public boolean pendingUser(int user){return owners.values().stream().anyMatch(uid->uid/100000==user);}
    public boolean failedUser(int user){return uncertain.stream().anyMatch(uid->uid/100000==user);}
    public boolean failed(int owner){return uncertain.contains(owner);}
    public boolean pending(int owner){return owners.containsValue(owner);}
}
