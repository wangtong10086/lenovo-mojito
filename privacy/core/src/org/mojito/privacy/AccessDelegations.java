// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;
import java.util.function.IntPredicate;

/** Volatile, source-bound capabilities. Only a trusted Binder entrypoint may issue them. */
public final class AccessDelegations {
    public record Grant(int sourceUid, int proxyUid, List<Installation> installations,
            ResourceAccess access, Set<String> scope, long version, long session, long expires) {
        public Grant { installations=List.copyOf(installations);scope=Set.copyOf(scope); }
    }
    private final Map<String,Grant> grants=new HashMap<>();
    public synchronized String issue(int sourceUid,int proxyUid,List<Installation> installations,
            ResourceAccess access,Set<String> scope,long version,long session,long now,long duration) {
        if(sourceUid<0||proxyUid<0||installations.isEmpty()||duration<=0||duration>120000)
            throw new IllegalArgumentException("Invalid bounded delegation");
        grants.values().removeIf(g->g.expires()<=now);
        if(grants.size()>=4096)throw new IllegalStateException("Outstanding delegation limit");
        String credential=UUID.randomUUID().toString();
        grants.put(credential,new Grant(sourceUid,proxyUid,installations,access,scope,version,session,Math.addExact(now,duration)));
        return credential;
    }
    public synchronized Grant inspect(String credential,int proxyUid,long now) {
        Grant grant=grants.get(credential);
        if(grant==null||grant.proxyUid()!=proxyUid||grant.expires()<=now)
            throw new SecurityException("Unknown, expired or wrong-proxy delegation");
        return grant;
    }
    public synchronized Grant resolve(String credential,int proxyUid,ResourceAccess access,
            Set<String> objects,List<Installation> current,long version,long session,long now) {
        Grant grant=inspect(credential,proxyUid,now);
        if(!grant.access().equals(access)||!grant.installations().equals(current)
                ||grant.version()!=version||grant.session()!=session
                ||(!grant.scope().isEmpty()&&!grant.scope().containsAll(objects)))
            throw new SecurityException("Delegation identity, operation, scope or version changed");
        // An empty request must not turn a finite object capability into whole-resource access.
        if(objects.isEmpty()&&!grant.scope().isEmpty())throw new SecurityException("Object required by delegation");
        return grant;
    }
    public synchronized void revokeSource(int uid){grants.values().removeIf(g->g.sourceUid()==uid);}
    public synchronized void revokeMatching(IntPredicate predicate){
        grants.values().removeIf(g->predicate.test(g.sourceUid())||predicate.test(g.proxyUid()));
    }
    public synchronized void revoke(String credential){grants.remove(credential);}
}
