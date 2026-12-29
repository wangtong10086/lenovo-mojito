// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;

/** Concrete DownloadProvider network subscriptions; a revoked stream cannot be reactivated. */
public final class NetworkProxySubscriptions {
    public record State(long sequence,long version,boolean allowed) { }
    public record Delivery(String credential,int ownerUid,int proxyUid,State state) { }
    /** Immutable view of this exact request, not an owner-wide connectivity decision. */
    public record Origin(int sourceUid,int ownerUid,int proxyUid,String installation,String request,
            State state,boolean acknowledged) { }
    private static final class Entry {
        final int source,owner,proxy;final String installation,request;
        State state;long acknowledged;boolean terminal;
        Entry(int source,int owner,int proxy,String installation,String request){
            this.source=source;this.owner=owner;this.proxy=proxy;this.installation=installation;this.request=request;
        }
    }
    private final Map<String,Entry> entries=new HashMap<>();
    private long sequence;
    public synchronized Delivery register(int source,int owner,int proxy,String installation,String request,long version){
        if(source<0||owner<0||proxy<0||installation.isEmpty()||request.isEmpty()||request.length()>128)
            throw new IllegalArgumentException("Invalid download origin");
        if(entries.size()>=4096)throw new IllegalStateException("Active download limit");
        String credential=UUID.randomUUID().toString();
        Entry entry=new Entry(source,owner,proxy,installation,request);
        entry.state=new State(++sequence,version,true);entries.put(credential,entry);
        return new Delivery(credential,owner,proxy,entry.state);
    }
    public synchronized List<Delivery> publish(int uid,String installation,long version,boolean allowed){
        List<Delivery> result=new ArrayList<>();
        for(var row:entries.entrySet()){
            Entry e=row.getValue();if(e.owner!=uid)continue;
            boolean permit=allowed&&!e.terminal&&e.installation.equals(installation);
            if(!permit)e.terminal=true;
            if(e.state.version()!=version||e.state.allowed()!=permit){
                e.state=new State(++sequence,version,permit);
                result.add(new Delivery(row.getKey(),uid,e.proxy,e.state));
            }
        }
        return List.copyOf(result);
    }
    /** A recycled child loses its delegated streams without revoking its parent's other work. */
    public synchronized List<Delivery> revokeOrigin(int source,long version){
        List<Delivery> result=new ArrayList<>();
        entries.forEach((key,e)->{
            if(e.source==source){
                e.terminal=true;e.state=new State(++sequence,version,false);
                result.add(new Delivery(key,e.owner,e.proxy,e.state));
            }
        });return List.copyOf(result);
    }
    public synchronized List<Delivery> pending(int uid){
        List<Delivery> result=new ArrayList<>();
        entries.forEach((id,e)->{if(e.owner==uid&&e.acknowledged!=e.state.sequence())
            result.add(new Delivery(id,uid,e.proxy,e.state));});return List.copyOf(result);
    }
    public synchronized int acknowledge(String credential,int proxy,long seq){
        Entry e=require(credential,proxy);
        if(seq>e.state.sequence()||seq<=0)throw new IllegalArgumentException("Unknown snapshot sequence");
        if(seq==e.state.sequence())e.acknowledged=seq;
        return e.owner;
    }
    public synchronized int remove(String credential,int proxy){
        Entry e=require(credential,proxy);entries.remove(credential);return e.owner;
    }
    public synchronized int source(String credential,int proxy){return require(credential,proxy).source;}
    public synchronized Origin origin(String credential,int proxy){
        Entry e=require(credential,proxy);
        return new Origin(e.source,e.owner,e.proxy,e.installation,e.request,e.state,
                e.acknowledged==e.state.sequence());
    }
    public synchronized Set<Integer> sources(){
        Set<Integer> result=new HashSet<>();for(Entry e:entries.values())result.add(e.owner);return Set.copyOf(result);
    }
    public synchronized boolean complete(int uid){return pending(uid).isEmpty();}
    private Entry require(String key,int proxy){
        Entry e=entries.get(key);
        if(e==null||e.proxy!=proxy)throw new SecurityException("Unknown or wrong-proxy download");return e;
    }
}
