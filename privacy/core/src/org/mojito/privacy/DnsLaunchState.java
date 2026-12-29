// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

/** DNS prerequisite epochs; an observation cannot acknowledge old-process retirement. */
public final class DnsLaunchState {
    public record Snapshot(long epoch,boolean endpoint,boolean retiring,String failure) {
        public boolean ready(){return endpoint&&!retiring&&failure==null;}
    }
    private long epoch;
    private boolean endpoint,retiring=true;
    private String failure;
    public synchronized Snapshot snapshot(){return new Snapshot(epoch,endpoint,retiring,failure);}
    public synchronized long invalidate(){epoch++;endpoint=false;retiring=true;failure=null;return epoch;}
    public synchronized boolean observe(long expected,boolean available){
        if(expected!=epoch)return false;
        boolean changed=endpoint!=available;endpoint=available;return changed;
    }
    public synchronized boolean retired(long expected,String error){
        if(expected!=epoch)return false;
        retiring=error!=null;failure=error;return true;
    }
}
