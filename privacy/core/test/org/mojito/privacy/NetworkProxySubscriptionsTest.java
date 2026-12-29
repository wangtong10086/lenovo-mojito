// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import static org.junit.Assert.*;

import org.junit.Test;

/** Request/ACK state only: native Binder process authentication requires a live producer. */
public class NetworkProxySubscriptionsTest {
    @Test public void exactRequestKeepsDelegatedSourceAndFullInstallation(){
        var subscriptions=new NetworkProxySubscriptions();
        var first=subscriptions.register(99001,10180,10013,"a@one+b@two","request-one",7);
        var second=subscriptions.register(99002,10180,10013,"a@one+b@two","request-two",7);
        var origin=subscriptions.origin(first.credential(),10013);
        assertEquals(99001,origin.sourceUid());assertEquals(10180,origin.ownerUid());
        assertEquals(10013,origin.proxyUid());assertEquals("a@one+b@two",origin.installation());
        assertEquals("request-one",origin.request());assertFalse(origin.acknowledged());
        subscriptions.acknowledge(second.credential(),10013,second.state().sequence());
        assertFalse(subscriptions.origin(first.credential(),10013).acknowledged());
        assertThrows(SecurityException.class,()->subscriptions.origin(first.credential(),10014));
        subscriptions.acknowledge(first.credential(),10013,first.state().sequence());
        assertTrue(subscriptions.origin(first.credential(),10013).acknowledged());
        // A previously returned view cannot acquire later authority by mutating in place.
        assertFalse(origin.acknowledged());
    }

    @Test public void revocationNeedsItsOwnAckAndCannotReactivateOldCredential(){
        var subscriptions=new NetworkProxySubscriptions();
        var first=subscriptions.register(10180,10180,10013,"a@one+b@two","request",7);
        subscriptions.acknowledge(first.credential(),10013,first.state().sequence());
        subscriptions.publish(10180,"a@one+b@two",8,false);
        subscriptions.acknowledge(first.credential(),10013,first.state().sequence());
        var denied=subscriptions.origin(first.credential(),10013);
        assertFalse(denied.state().allowed());assertFalse(denied.acknowledged());
        subscriptions.acknowledge(first.credential(),10013,denied.state().sequence());
        assertTrue(subscriptions.origin(first.credential(),10013).acknowledged());
        subscriptions.publish(10180,"a@one+b@two",9,true);
        var later=subscriptions.origin(first.credential(),10013);
        assertFalse(later.state().allowed());assertFalse(later.acknowledged());
        subscriptions.remove(first.credential(),10013);
        assertThrows(SecurityException.class,()->subscriptions.origin(first.credential(),10013));
    }

    @Test public void groupReplacementOrSourceRecyclingInvalidatesOnlyActualRequests(){
        var subscriptions=new NetworkProxySubscriptions();
        var first=subscriptions.register(99001,10180,10013,"a@one+b@two","first",7);
        var peer=subscriptions.register(99002,10180,10013,"a@one+b@two","peer",7);
        subscriptions.revokeOrigin(99001,8);
        assertFalse(subscriptions.origin(first.credential(),10013).state().allowed());
        assertTrue(subscriptions.origin(peer.credential(),10013).state().allowed());
        subscriptions.publish(10180,"a@one+b@replacement",9,true);
        assertFalse(subscriptions.origin(peer.credential(),10013).state().allowed());
    }
}
