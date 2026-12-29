// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;
import java.util.*;

public final class NetworkRuleTests {
    private static int checks;
    private static void check(boolean ok){checks++;if(!ok)throw new AssertionError("case "+checks);}
    public static void main(String[] ignored){
        Map<Integer,Boolean> kernel=new HashMap<>();Set<Integer> failures=new HashSet<>();
        ProcessOwners owners=new ProcessOwners();
        UidNetworkRules rules=new UidNetworkRules((uid,deny)->{
            if(failures.contains(uid))throw new IllegalStateException("unavailable");
            kernel.put(uid,deny);
        },owners);
        rules.beforeStart(10001,10001,false);
        rules.beforeStart(20001,10001,false); // SDK sandbox
        rules.beforeStart(99001,10001,false); // isolated child
        rules.beforeStart(110001,110001,false); // same appId, another user
        rules.applyOwner(10001,true);
        check(kernel.get(10001)&&kernel.get(20001)&&kernel.get(99001));
        check(!kernel.get(110001));
        check(owners.ownerOf(99001)==10001);
        rules.forget(99001);check(kernel.get(99001)&&owners.ownerOf(99001)==null);
        rules.beforeStart(99001,10002,false);rules.applyOwner(10001,true);
        check(!kernel.get(99001)); // previous owner cannot affect reused isolated UID
        failures.add(99002);
        try{rules.beforeStart(99002,10001,false);throw new AssertionError();}catch(IllegalStateException expected){}
        check(owners.ownerOf(99002)==null);check(!rules.acknowledgedDenied(99002));
        failures.add(20001);
        try{rules.applyOwner(10001,false);throw new AssertionError();}catch(IllegalStateException expected){}
        check(rules.acknowledgedDenied(20001));check(kernel.get(20001));
        failures.clear();rules.applyOwner(10001,false);check(!kernel.get(20001));
        rules.applyOwner(10002,true);failures.add(99001);
        try{rules.forget(99001);throw new AssertionError();}catch(IllegalStateException expected){}
        check(owners.ownerOf(99001)==10002);check(kernel.get(99001));
        System.out.println("Network rule fault/lifecycle assertions: "+checks);
    }
}
