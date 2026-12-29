// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;

/** Independent firewall owner; a failed backend call never becomes an acknowledged grant. */
public final class UidNetworkRules {
    public interface Backend { void setAndAcknowledge(int uid, boolean denied); }
    private final Backend backend;
    private final ProcessOwners owners;
    private final Map<Integer,Boolean> applied=new HashMap<>();
    public UidNetworkRules(Backend backend, ProcessOwners owners){this.backend=Objects.requireNonNull(backend);this.owners=Objects.requireNonNull(owners);}

    public synchronized void beforeStart(int uid,int ownerUid,boolean denied){
        if(uid<0||ownerUid<0)throw new IllegalArgumentException("Invalid UID");
        // The new UID cannot run until the backend has acknowledged its policy.
        backend.setAndAcknowledge(uid,denied);
        owners.bind(uid,ownerUid);applied.put(uid,denied);
    }
    public synchronized void applyOwner(int ownerUid,boolean denied){
        Set<Integer> targets=owners.members(ownerUid);
        RuntimeException failed=null;
        for(int uid:targets){
            try{backend.setAndAcknowledge(uid,denied);owners.bind(uid,ownerUid);applied.put(uid,denied);}
            catch(RuntimeException e){if(failed==null)failed=e;else failed.addSuppressed(e);}
        }
        if(failed!=null)throw failed;
    }
    public synchronized void forget(int uid){
        // Leave a deny tombstone until reuse is explicitly bound to its new owner.
        backend.setAndAcknowledge(uid,true);owners.forget(uid);applied.remove(uid);
    }
    public synchronized boolean acknowledgedDenied(int uid){return Boolean.TRUE.equals(applied.get(uid));}
}
