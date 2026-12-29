// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.io.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.atomic.AtomicLong;

public final class CoreTests {
    private static int passed;
    private static final String A="a".repeat(64), B="b".repeat(64);
    private static final Identity ONE=new Identity(0,"example.one",A), TWO=new Identity(0,"example.two",B);
    private static class Memory implements PolicyStore.Storage {
        byte[] bytes, backup; boolean fail, failBackup;
        public byte[] read() {return bytes==null?null:bytes.clone();}
        public void backupBeforeMigration(byte[] data,int schema)throws IOException {
            if(failBackup)throw new IOException("backup unavailable");backup=data.clone();
        }
        public void writeAtomic(byte[] data)throws IOException {if(fail)throw new IOException("disk full");bytes=data.clone();}
    }
    private static class PolicyFiles implements CompatiblePolicyStorage.Files {
        final Map<String,byte[]> values=new HashMap<>();String fail;
        public byte[] read(String name){byte[] value=values.get(name);return value==null?null:value.clone();}
        public void writeAtomic(String name,byte[] value)throws IOException{
            if(name.equals(fail))throw new IOException("Interrupted "+name);values.put(name,value.clone());
        }
        public void backup(byte[] bytes,int schema){values.put("backup",bytes.clone());}
    }
    @FunctionalInterface interface Case {void run()throws Exception;}
    private static void check(boolean condition) {if(!condition)throw new AssertionError();}
    private static void fails(Class<? extends Throwable> expected,Case run)throws Exception {
        try {run.run();}catch(Throwable e){if(expected.isInstance(e))return;throw new AssertionError("Wrong failure",e);}
        throw new AssertionError("Expected "+expected.getName());
    }
    private static void test(String name,Case run)throws Exception {run.run();passed++;System.out.println("PASS "+name);}
    private static final Installation I1=new Installation(ONE,"00000000-0000-4000-8000-000000000001");
    private static final Installation I2=new Installation(TWO,"00000000-0000-4000-8000-000000000002");
    private static Policy restricted(){return Policy.DEFAULT.with(Resource.NETWORK,ResourceRule.DENY).with(Resource.CLIPBOARD,ResourceRule.DENY);}
    private static ResourceRule scope(String... values){return new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of(values),Map.of());}
    private static byte[] legacy()throws Exception{
        ByteArrayOutputStream bytes=new ByteArrayOutputStream();DataOutputStream out=new DataOutputStream(bytes);
        out.writeInt(0x58453137);out.writeInt(1);out.writeLong(7);out.writeInt(1);
        out.writeInt(0);out.writeUTF("example.one");out.writeUTF(A);
        out.writeBoolean(true);out.writeBoolean(false);out.writeBoolean(true);
        out.writeBoolean(true);out.writeInt(1);out.writeUTF("example.allowed");
        out.writeBoolean(false);out.writeInt(0);out.writeBoolean(false);out.writeInt(0);out.flush();
        bytes.write(MessageDigest.getInstance("SHA-256").digest(bytes.toByteArray()));return bytes.toByteArray();
    }
    private static byte[] version2()throws Exception{
        ByteArrayOutputStream bytes=new ByteArrayOutputStream();DataOutputStream out=new DataOutputStream(bytes);
        out.writeInt(0x58453137);out.writeInt(2);out.writeLong(12);out.writeInt(1);
        out.writeInt(0);out.writeUTF(ONE.packageName());out.writeUTF(A);out.writeUTF(I1.instance());
        out.writeInt(2);
        out.writeUTF("CLIPBOARD");out.writeUTF("ALLOW");out.writeUTF("FOREGROUND");out.writeInt(0);out.writeInt(0);
        out.writeUTF("NETWORK");out.writeUTF("DENY");out.writeUTF("ALWAYS");out.writeInt(0);out.writeInt(0);
        out.writeInt(0);out.flush();bytes.write(MessageDigest.getInstance("SHA-256").digest(bytes.toByteArray()));
        return bytes.toByteArray();
    }
    private static byte[] version4Scene()throws Exception{
        ByteArrayOutputStream bytes=new ByteArrayOutputStream();DataOutputStream out=new DataOutputStream(bytes);
        out.writeInt(0x58453137);out.writeInt(4);out.writeLong(9);
        out.writeInt(2);out.writeUTF("LOCATION");out.writeUTF("READ");out.writeUTF("LOCATION");out.writeUTF("OBSERVE");
        out.writeInt(1);out.writeInt(0);out.writeUTF(ONE.packageName());out.writeUTF(A);out.writeUTF(I1.instance());
        out.writeInt(1);out.writeUTF("LOCATION");out.writeUTF("READ");out.writeUTF("MOCK");out.writeUTF("FOREGROUND");
        out.writeInt(0);out.writeInt(2);out.writeUTF("latitude");out.writeUTF("31.0");out.writeUTF("longitude");out.writeUTF("121.0");
        out.writeInt(0);out.flush();bytes.write(MessageDigest.getInstance("SHA-256").digest(bytes.toByteArray()));return bytes.toByteArray();
    }
    public static void main(String[] args)throws Exception {
        test("schema4 scene migration keeps exact backup and dormant data without new grants",()->{
            var capabilities=Set.of(new ResourceAccess(Resource.LOCATION,Operation.READ),new ResourceAccess(Resource.LOCATION,Operation.OBSERVE));
            Memory m=new Memory();m.bytes=version4Scene();byte[] original=m.bytes.clone();
            PolicyStore store=new PolicyStore(m,capabilities);check(store.healthy()&&store.storageSchema()==5&&Arrays.equals(m.backup,original));
            Policy p=store.snapshot(List.of(I1),true).policy();byte[] subject=new byte[16];
            MockEnvironment scene=MockEnvironment.from(p,subject);check(scene.latitude()==31&&scene.longitude()==121);
            check(p.rule(Resource.LOCATION,Operation.READ).lifetime()==ResourceRule.Lifetime.FOREGROUND);
            check(p.rule(Resource.LOCATION,Operation.OBSERVE).action()==ResourceRule.Action.ASK);
            Policy dormant=p.with(Resource.LOCATION,Operation.READ,ResourceRule.DENY);
            store.update(List.of(I1),dormant,store.version());
            Policy saved=new PolicyStore(m,capabilities).snapshot(List.of(I1),true).policy();
            check(MockEnvironment.from(saved,subject).equals(scene)&&saved.rule(Resource.LOCATION,Operation.READ).action()==ResourceRule.Action.DENY);
            Memory failed=new Memory();failed.bytes=original;failed.failBackup=true;PolicyStore bad=new PolicyStore(failed,capabilities);
            check(!bad.healthy()&&Arrays.equals(original,failed.bytes)&&bad.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
        });
        test("scene commits retain recovery projection and ignore metadata after older ROM edits",()->{
            PolicyFiles files=new PolicyFiles();CompatiblePolicyStorage disk=new CompatiblePolicyStorage(files);
            PolicyStore store=new PolicyStore(disk);byte[] subject=new byte[16];
            Policy dormant=MockEnvironment.edit(restricted(),Map.of("latitude","21.0"),false);
            store.update(List.of(I1),dormant,0);MockEnvironment scene=MockEnvironment.from(dormant,subject);
            check(new DataInputStream(new ByteArrayInputStream(files.read(CompatiblePolicyStorage.PRIMARY))).readLong()==0x5845313700000003L);
            files.fail=CompatiblePolicyStorage.PRIMARY;
            fails(IOException.class,()->store.update(List.of(I1),MockEnvironment.edit(dormant,Map.of("latitude","22.0"),false),1));
            PolicyStore recovered=new PolicyStore(disk);check(recovered.version()==1&&MockEnvironment.from(recovered.snapshot(List.of(I1),true).policy(),subject).equals(scene));
            files.fail=null;Memory old=new Memory();old.bytes=files.read(CompatiblePolicyStorage.PRIMARY);
            PolicyStore older=new PolicyStore(old);older.update(List.of(I1),restricted(),older.version());
            files.writeAtomic(CompatiblePolicyStorage.PRIMARY,PolicyStore.legacyProjection(old.bytes));
            // The older ROM's coincident version and rule bytes must not validate a
            // failed future metadata write. This ambiguous commit fails closed.
            PolicyStore ambiguous=new PolicyStore(disk);
            check(!ambiguous.healthy()&&ambiguous.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
            older.update(List.of(I1),restricted(),older.version());
            files.writeAtomic(CompatiblePolicyStorage.PRIMARY,PolicyStore.legacyProjection(old.bytes));
            PolicyStore reimported=new PolicyStore(disk);Policy current=reimported.snapshot(List.of(I1),true).policy();
            check(reimported.healthy()&&current.sceneFields().isEmpty()&&current.denyNetwork());
            files.fail=CompatiblePolicyStorage.COMMITTED;
            fails(IOException.class,()->reimported.update(List.of(I1),MockEnvironment.edit(current,Map.of("latitude","23"),false),reimported.version()));
            PolicyStore unsealed=new PolicyStore(disk);check(!unsealed.healthy()&&unsealed.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
        });
        test("shared UID scene disagreement denies affected grants until explicitly reconfigured",()->{
            ResourceAccess read=new ResourceAccess(Resource.LOCATION,Operation.READ);
            Policy a=MockEnvironment.edit(restricted().with(read,ResourceRule.of(ResourceRule.Action.MOCK)),Map.of("latitude","1"),false);
            Policy b=MockEnvironment.edit(a,Map.of("latitude","2"),false);
            Policy combined=a.restrict(b);check(combined.rule(read).action()==ResourceRule.Action.DENY&&combined.sceneFields().isEmpty());
            check(combined.denyNetwork());
            Policy resolved=MockEnvironment.edit(combined,Map.of("latitude","3"),false);
            check(resolved.rule(read).action()==ResourceRule.Action.DENY&&resolved.sceneFields().get("latitude").equals("3"));
            check(a.restrict(Policy.SYSTEM).sceneFields().equals(a.sceneFields()));
            check(a.without(Set.of(read)).sceneFields().equals(a.sceneFields()));
        });
        test("installation-bound IPC peers and historical operation freeze",()->{
            String peer="10002@"+"ab".repeat(16);
            ResourceRule grant=new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of(peer),Map.of());
            Policy call=Policy.DEFAULT.with(new ResourceAccess(Resource.IPC,Operation.CALL),grant);
            Policy both=call.with(new ResourceAccess(Resource.IPC,Operation.DELEGATE),grant);
            check(IpcTargets.compile(10001,call).get(IpcTargets.parse(peer))==1);
            check(IpcTargets.compile(10001,both).get(IpcTargets.parse(peer))==3);
            check(!IpcTargets.revokes(10001,call,both)&&IpcTargets.revokes(10001,both,call));
            check(IpcTargets.revokes(10001,call,Policy.DEFAULT));
            fails(IllegalArgumentException.class,()->IpcTargets.parse("010002@"+"ab".repeat(16)));
            fails(IllegalArgumentException.class,()->IpcTargets.compile(10001,Policy.DEFAULT.with(Resource.IPC,ResourceRule.ALLOW)));
            ResourceRule crossUser=new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of("110002@"+"ab".repeat(16)),Map.of());
            fails(IllegalArgumentException.class,()->IpcTargets.compile(10001,call.with(new ResourceAccess(Resource.IPC,Operation.CALL),crossUser)));
            ResourceRule conflicting=new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of("10002@"+"cd".repeat(16)),Map.of());
            fails(IllegalArgumentException.class,()->IpcTargets.compile(10001,call.with(new ResourceAccess(Resource.IPC,Operation.DELEGATE),conflicting)));
            check(Resource.IPC.legacyV2Operations().equals(Set.of(Operation.CALL)));
            check(!Resource.shippedV3Operations().contains(new ResourceAccess(Resource.IPC,Operation.CALL)));
        });

        test("download snapshots require current acknowledgement and original installation",()->{
            var proxy=new NetworkProxySubscriptions();
            var initial=proxy.register(10001,10001,10013,"install-a","request-one",4);
            check(!proxy.complete(10001));
            fails(SecurityException.class,()->proxy.acknowledge(initial.credential(),10014,initial.state().sequence()));
            proxy.acknowledge(initial.credential(),10013,initial.state().sequence());check(proxy.complete(10001));
            var denied=proxy.publish(10001,"install-a",5,false).get(0);check(!denied.state().allowed());
            proxy.acknowledge(initial.credential(),10013,initial.state().sequence());check(!proxy.complete(10001));
            proxy.acknowledge(initial.credential(),10013,denied.state().sequence());check(proxy.complete(10001));
            var changed=proxy.publish(10001,"install-b",6,true).get(0);check(!changed.state().allowed());
            proxy.acknowledge(initial.credential(),10013,changed.state().sequence());
            proxy.remove(initial.credential(),10013);check(proxy.sources().isEmpty());
            var next=proxy.register(10001,10001,10013,"install-b","request-two",6);
            check(next.state().allowed());
            var retired=proxy.publish(10001,"unresolved",6,false).get(0);check(!retired.state().allowed());
            check(retired.state().sequence()>next.state().sequence());
            var child=proxy.register(20001,10001,10013,"install-b","child",6);
            var peer=proxy.register(20002,10001,10013,"install-b","peer",6);
            proxy.acknowledge(child.credential(),10013,child.state().sequence());
            proxy.acknowledge(peer.credential(),10013,peer.state().sequence());
            var recycled=proxy.revokeOrigin(20001,6);check(recycled.size()==1);
            check(recycled.get(0).credential().equals(child.credential())&&!recycled.get(0).state().allowed());
            check(recycled.get(0).ownerUid()==10001);
            var parentDenied=proxy.publish(10001,"install-b",7,false);
            check(parentDenied.stream().anyMatch(d->d.credential().equals(peer.credential())&&!d.state().allowed()));

        });

        test("v2 migration backs up exact bytes and preserves operation restrictions and leases",()->{
            Memory m=new Memory();m.bytes=version2();byte[] before=m.bytes.clone();PolicyStore store=new PolicyStore(m);
            check(store.healthy()&&store.version()==12&&Arrays.equals(before,m.backup));
            Policy policy=store.snapshot(List.of(I1),true).policy();
            for(Operation op:Resource.CLIPBOARD.operations()){
                check(policy.rule(Resource.CLIPBOARD,op).allowsReal());
                check(policy.rule(Resource.CLIPBOARD,op).lifetime()==ResourceRule.Lifetime.FOREGROUND);
            }
            check(policy.denyNetwork());check(new PolicyStore(m).snapshot(List.of(I1),true).policy().equals(policy));
            check(new DataInputStream(new ByteArrayInputStream(m.bytes)).readLong()==0x5845313700000005L);
        });
        test("failed migration backup leaves v2 unchanged and cannot publish grants",()->{
            Memory m=new Memory();m.bytes=version2();m.failBackup=true;byte[] old=m.bytes.clone();
            PolicyStore store=new PolicyStore(m);check(!store.healthy()&&Arrays.equals(old,m.bytes));
            check(store.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
        });
        test("policy commit preserves v3 rollback and failed commit retains full previous state",()->{
            PolicyFiles files=new PolicyFiles();CompatiblePolicyStorage disk=new CompatiblePolicyStorage(files);
            PolicyStore store=new PolicyStore(disk);store.update(List.of(I1),restricted(),0);
            byte[] committed=files.read(CompatiblePolicyStorage.PRIMARY);
            check(new DataInputStream(new ByteArrayInputStream(committed)).readLong()==0x5845313700000003L);
            files.fail=CompatiblePolicyStorage.PRIMARY;
            fails(IOException.class,()->store.update(List.of(I1),Policy.SYSTEM,1));
            check(Arrays.equals(committed,files.read(CompatiblePolicyStorage.PRIMARY)));
            PolicyStore restarted=new PolicyStore(disk);
            check(restarted.healthy()&&restarted.version()==1&&restarted.snapshot(List.of(I1),true).policy().denyNetwork());
            files.fail=null;restarted.update(List.of(I1),restricted().with(Resource.NETWORK,ResourceRule.ALLOW),1);
            check(!new PolicyStore(disk).snapshot(List.of(I1),true).policy().denyNetwork());
        });
        test("older ROM policy update cannot resurrect unmatched capability grants",()->{
            PolicyFiles files=new PolicyFiles();CompatiblePolicyStorage disk=new CompatiblePolicyStorage(files);
            Set<ResourceAccess> active=new HashSet<>(Resource.shippedV3Operations());
            ResourceAccess contacts=new ResourceAccess(Resource.CONTACTS,Operation.READ);active.add(contacts);
            PolicyStore store=new PolicyStore(disk,active);
            store.update(List.of(I1),restricted().with(contacts,ResourceRule.ALLOW),0);
            Memory old=new Memory();old.bytes=files.read(CompatiblePolicyStorage.PRIMARY);
            PolicyStore oldRomModel=new PolicyStore(old);oldRomModel.update(List.of(I1),restricted(),oldRomModel.version());
            files.writeAtomic(CompatiblePolicyStorage.PRIMARY,PolicyStore.legacyProjection(old.bytes));
            PolicyStore upgraded=new PolicyStore(disk,active);
            check(upgraded.healthy()&&!upgraded.snapshot(List.of(I1),true).policy().rule(contacts).allowsReal());
            check(upgraded.snapshot(List.of(I1),true).policy().denyNetwork());
        });
        test("schema-2 file grants cannot grow to include FD delegation",()->{
            check(!Resource.FILES.legacyV2Operations().contains(Operation.DELEGATE));
            check(Resource.FILES.operations().contains(Operation.DELEGATE));
        });
        test("new adapter cannot inherit an unproven grant and unrelated consent cannot clear it",()->{
            Memory m=new Memory();PolicyStore old=new PolicyStore(m);
            old.update(List.of(I1),restricted().with(Resource.CONTACTS,scope("contact-1")),0);
            Set<ResourceAccess> active=new HashSet<>(Resource.shippedV3Operations());
            ResourceAccess contacts=new ResourceAccess(Resource.CONTACTS,Operation.READ);active.add(contacts);
            PolicyStore upgraded=new PolicyStore(m,active);
            check(upgraded.healthy()&&m.backup!=null);
            check(!upgraded.snapshot(List.of(I1),true).policy().rule(contacts).allowsReal());
            check(upgraded.snapshot(List.of(I1),true).confirmationPending());
            upgraded.update(List.of(I1),restricted(),Set.of(new ResourceAccess(Resource.NETWORK,Operation.CONNECT)),upgraded.version());
            check(upgraded.pendingOperations(List.of(I1)).contains(contacts));
            upgraded.update(List.of(I1),restricted().with(contacts,scope("contact-1")),Set.of(contacts),upgraded.version());
            PolicyStore reloaded=new PolicyStore(m,active);
            check(reloaded.snapshot(List.of(I1),true).policy().rule(contacts).allowsReal());
            check(!reloaded.pendingOperations(List.of(I1)).contains(contacts));
            check(reloaded.snapshot(List.of(I1),true).policy().denyNetwork());
        });
        test("failed capability migration preserves original bytes and publishes no grant",()->{
            Memory m=new Memory();new PolicyStore(m).update(List.of(I1),Policy.SYSTEM,0);
            byte[] original=m.bytes.clone();m.fail=true;
            PolicyStore upgraded=new PolicyStore(m,Set.of());
            check(!upgraded.healthy()&&Arrays.equals(original,m.bytes));
            check(upgraded.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
        });
        test("package retirement keeps surviving shared members and user serials",()->{
            Memory m=new Memory();PolicyStore store=new PolicyStore(m);
            Installation otherUser=new Installation(new Identity(10,ONE.packageName(),A),I1.instance());
            store.update(List.of(I1,I2,otherUser),restricted(),0);
            long version=store.version();store.retirePackage(0,ONE.packageName(),Set.of(I1.instance()));
            check(store.version()==version); // ordinary update/signing rotation retains the instance
            store.retirePackage(0,ONE.packageName(),Set.of());
            check(!store.entries().containsKey(I1)&&store.entries().containsKey(I2)&&store.entries().containsKey(otherUser));
            m.fail=true;fails(IOException.class,()->store.retainUsers(Set.of(0)));
            check(store.entries().containsKey(otherUser));m.fail=false;store.retainUsers(Set.of(0));
            check(!new PolicyStore(m).entries().containsKey(otherUser)&&store.entries().containsKey(I2));
        });
        test("read grant does not authorize writing or observing and survives v3 reload",()->{
            Memory m=new Memory();Policy p=Policy.DEFAULT.with(Resource.CLIPBOARD,Operation.READ,ResourceRule.ALLOW)
                    .with(Resource.CLIPBOARD,Operation.WRITE,ResourceRule.DENY);
            new PolicyStore(m).update(List.of(I1),p,0);Policy saved=new PolicyStore(m).snapshot(List.of(I1),true).policy();
            check(saved.rule(Resource.CLIPBOARD,Operation.READ).allowsReal());
            check(saved.rule(Resource.CLIPBOARD,Operation.WRITE).action()==ResourceRule.Action.DENY);
            check(saved.rule(Resource.CLIPBOARD,Operation.OBSERVE).action()==ResourceRule.Action.ASK);
            check(!saved.restrict(Policy.DEFAULT).rule(Resource.CLIPBOARD,Operation.READ).allowsReal());
        });
        test("session grants are operation-bound",()->{
            AccessSessions sessions=new AccessSessions();sessions.foreground(10001,true);
            ResourceAccess read=new ResourceAccess(Resource.CLIPBOARD,Operation.READ);
            sessions.grant(10001,read,List.of(I1));
            Policy p=Policy.DEFAULT.with(Resource.CLIPBOARD,new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.SESSION,Set.of(),Map.of()));
            Policy effective=sessions.effective(10001,List.of(I1),p);
            check(effective.rule(read).allowsReal());check(!effective.rule(Resource.CLIPBOARD,Operation.WRITE).allowsReal());
            sessions.foreground(10001,false);check(!sessions.effective(10001,List.of(I1),p).rule(read).allowsReal());
        });
        test("ROM defaults restore boot resources without granting the native probe or other data",()->{
            PolicyStore s=new PolicyStore(new Memory());var defaults=Map.of(I1,Policy.systemAppDefaults(true));
            Policy p=s.snapshot(List.of(I1),true,defaults).policy();
            check(!p.filterPackages()&&!p.denyNetwork()&&!p.hideDebugView()&&!p.denyClipboard());
            check(p.rule(Resource.NATIVE_FILE_PROBE).action()==ResourceRule.Action.ASK);
            check(p.rule(Resource.CONTACTS).action()==ResourceRule.Action.DENY);
            check(s.snapshot(List.of(I2),true,defaults).policy().filterPackages());
            check(Policy.systemAppDefaults(false).denyClipboard());
        });
        test("ROM defaults preserve explicit restrictions, reload and old restrictions",()->{
            Memory m=new Memory();PolicyStore s=new PolicyStore(m);var defaults=Map.of(I1,Policy.systemAppDefaults(true));
            s.update(List.of(I1),Policy.DEFAULT.with(Resource.NETWORK,ResourceRule.DENY)
                    .with(Resource.DEBUG_SETTINGS,ResourceRule.of(ResourceRule.Action.MOCK)),0);
            Policy p=new PolicyStore(m).snapshot(List.of(I1),true,defaults).policy();
            check(p.denyNetwork()&&!p.filterPackages());check(p.rule(Resource.DEBUG_SETTINGS).action()==ResourceRule.Action.MOCK);
            m.bytes=legacy();var legacy=new PolicyStore(m).snapshot(List.of(I1),true,defaults);
            check(legacy.policy().denyNetwork()&&legacy.confirmationPending());
            check(legacy.policy().visiblePackages().equals(Set.of("example.allowed")));
        });
        test("mixed shared UID cannot inherit another member's ROM defaults",()->{
            PolicyStore s=new PolicyStore(new Memory());var defaults=Map.of(I1,Policy.systemAppDefaults(true));
            Policy mixed=s.snapshot(List.of(I1,I2),true,defaults).policy();
            check(mixed.denyNetwork()&&mixed.filterPackages()&&mixed.denyClipboard());
        });
        test("ROM classification is revoked with installation cache and rejects stale lookup",()->{
            CallerIdentityCache c=new CallerIdentityCache();var old=c.begin(10143);
            check(c.publish(old,List.of(I1),Map.of(I1,Policy.systemAppDefaults(true))));
            c.invalidate(10143);check(c.entry(10143)==null);
            check(c.publish(c.begin(10143),List.of(I2)));check(c.entry(10143).defaults().isEmpty());
            check(!c.publish(old,List.of(I1),Map.of(I1,Policy.systemAppDefaults(true))));
            check(c.entry(10143).defaults().isEmpty());
        });
        test("shared UID identity is stable when PM enumeration order changes",()->{
            CallerIdentityCache cache=new CallerIdentityCache();
            cache.publish(cache.begin(10001),List.of(I2,I1));List<Installation> first=cache.get(10001);
            cache.publish(cache.begin(10001),List.of(I1,I2));check(first.equals(cache.get(10001)));
        });
        test("UID revocation rejects an in-flight stale lookup",()->{
            CallerIdentityCache c=new CallerIdentityCache();CallerIdentityCache.Load old=c.begin(10001);
            c.invalidate(10001);CallerIdentityCache.Load current=c.begin(10001);
            check(c.publish(current,List.of(I2)));check(!c.publish(old,List.of(I1)));check(c.get(10001).equals(List.of(I2)));
        });
        test("user stop rejects lookup before first publication",()->{
            CallerIdentityCache c=new CallerIdentityCache();var pending=c.begin(1010001);c.invalidateMatching(uid->uid/100000==10);
            check(!c.publish(pending,List.of(I1)));check(c.get(1010001)==null);
        });
        test("missing consent denies; another app grant stays independent",()->{
            PolicyStore s=new PolicyStore(new Memory());s.update(List.of(I1),Policy.DEFAULT.with(Resource.NETWORK,ResourceRule.ALLOW),0);
            check(!s.snapshot(List.of(I1),true).policy().denyNetwork());check(s.snapshot(List.of(I2),true).policy().denyNetwork());
        });
        test("shared UID scopes intersect and deny wins",()->{
            Policy a=restricted().with(Resource.PACKAGES,scope("example.a","example.b"));
            Policy b=Policy.DEFAULT.with(Resource.PACKAGES,scope("example.b","example.c"));
            PolicyStore s=new PolicyStore(new Memory());s.update(List.of(I1),a,0);s.update(List.of(I2),b,1);
            Policy combined=s.snapshot(List.of(I1,I2),true).policy();
            check(combined.denyNetwork());check(combined.visiblePackages().equals(Set.of("example.b")));
            check(scope("example.a").restrict(scope("example.b")).equals(ResourceRule.DENY));
        });
        test("unknown child or sandbox denies",()->{
            PolicyStore s=new PolicyStore(new Memory());check(s.snapshot(List.of(I1),false).policy().equals(Policy.LOCKDOWN));
            check(s.snapshot(List.of(),true).policy().equals(Policy.LOCKDOWN));
        });
        test("signing rotation matches verified lineage only",()->{
            check(ONE.matchesInstalled(0,"example.one",Set.of(A,B)));check(!ONE.matchesInstalled(0,"example.one",Set.of(B)));
            check(!ONE.matchesInstalled(10,"example.one",Set.of(A)));
        });
        test("reinstall and user reuse cannot inherit a grant",()->{
            PolicyStore s=new PolicyStore(new Memory());s.update(List.of(I1),Policy.SYSTEM,0);
            var reinstalled=new Installation(ONE,"00000000-0000-4000-8000-000000000003");
            var otherUser=new Installation(new Identity(10,"example.one",A),I1.instance());
            check(s.snapshot(List.of(reinstalled),true).policy().denyNetwork());check(s.snapshot(List.of(otherUser),true).policy().denyNetwork());
            check(!s.snapshot(List.of(I1),true).policy().denyNetwork());
        });
        test("v3 reload retains policy version and Mock configuration",()->{
            Memory m=new Memory();Policy p=restricted().with(Resource.CLIPBOARD,new ResourceRule(ResourceRule.Action.MOCK,ResourceRule.Lifetime.ALWAYS,Set.of(),Map.of("text","sample")));
            new PolicyStore(m).update(List.of(I1),p,0);PolicyStore s=new PolicyStore(m);
            check(s.version()==1);check(s.snapshot(List.of(I1),true).policy().rule(Resource.CLIPBOARD).mock().get("text").equals("sample"));
        });
        test("v1 migration keeps restrictions and requires grant confirmation",()->{
            Memory m=new Memory();m.bytes=legacy();PolicyStore s=new PolicyStore(m);
            var snapshot=s.snapshot(List.of(I1),true);check(s.healthy()&&s.version()==7&&snapshot.confirmationPending());
            check(snapshot.policy().denyNetwork()&&snapshot.policy().denyClipboard());
            check(snapshot.policy().rule(Resource.PACKAGES).action()==ResourceRule.Action.ASK);
            check(new PolicyStore(m).snapshot(List.of(I1),true).confirmationPending());
            s.update(List.of(I1),restricted(),Set.of(new ResourceAccess(Resource.NETWORK,Operation.CONNECT)),7);
            check(s.snapshot(List.of(I1),true).confirmationPending());
            check(s.pendingOperations(List.of(I1)).contains(new ResourceAccess(Resource.PACKAGES,Operation.DISCOVER)));
            s.update(List.of(I1),restricted(),s.pendingOperations(List.of(I1)),s.version());
            check(!s.snapshot(List.of(I1),true).confirmationPending());
        });
        test("migration failure retains bytes and denies instead of dropping restrictions",()->{
            Memory m=new Memory();m.bytes=legacy();byte[] old=m.bytes.clone();m.fail=true;PolicyStore s=new PolicyStore(m);
            check(!s.healthy()&&Arrays.equals(old,m.bytes));check(s.snapshot(List.of(I1),true).policy().equals(Policy.LOCKDOWN));
        });
        test("corruption and failed writes do not grant",()->{
            Memory m=new Memory();PolicyStore s=new PolicyStore(m);s.update(List.of(I1),restricted(),0);m.fail=true;
            fails(IOException.class,()->s.update(List.of(I1),Policy.SYSTEM,1));check(s.version()==1&&s.snapshot(List.of(I1),true).policy().denyNetwork());
            m.bytes[20]^=1;PolicyStore broken=new PolicyStore(m);check(!broken.healthy());fails(IOException.class,()->broken.update(List.of(I2),Policy.SYSTEM,0));
        });
        test("stale update rejected",()->{
            PolicyStore s=new PolicyStore(new Memory());s.update(List.of(I1),restricted(),0);
            fails(ConcurrentModificationException.class,()->s.update(List.of(I2),Policy.SYSTEM,0));
        });
        test("Mock conflict cannot reveal real data; side effects have no Mock",()->{
            var a=new ResourceRule(ResourceRule.Action.MOCK,ResourceRule.Lifetime.ALWAYS,Set.of(),Map.of("text","a"));
            var b=new ResourceRule(ResourceRule.Action.MOCK,ResourceRule.Lifetime.ALWAYS,Set.of(),Map.of("text","b"));
            check(a.restrict(b).equals(ResourceRule.DENY));check(a.restrict(ResourceRule.ALLOW).equals(a));
            fails(IllegalArgumentException.class,()->Policy.DEFAULT.with(Resource.NETWORK,a));
        });
        test("temporary grants expire with foreground session and reboot",()->{
            AccessSessions sessions=new AccessSessions();sessions.foreground(10001,true);sessions.grant(10001,Resource.NETWORK,List.of(I1));
            Policy one=Policy.DEFAULT.with(Resource.NETWORK,new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.SESSION,Set.of(),Map.of()));
            check(!sessions.effective(10001,List.of(I1),one).denyNetwork());sessions.foreground(10001,false);
            check(sessions.effective(10001,List.of(I1),one).denyNetwork());sessions.foreground(10001,true);
            check(sessions.effective(10001,List.of(I1),one).denyNetwork());check(new AccessSessions().effective(10001,List.of(I1),one).denyNetwork());
        });
        test("consent given from a prompt activates when the app resumes",()->{
            AccessSessions sessions=new AccessSessions();sessions.foreground(10001,true);sessions.foreground(10001,false);
            sessions.grant(10001,Resource.NETWORK,List.of(I1));
            Policy policy=Policy.DEFAULT.with(Resource.NETWORK,new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.SESSION,Set.of(),Map.of()));
            check(sessions.effective(10001,List.of(I1),policy).denyNetwork());sessions.foreground(10001,true);
            check(!sessions.effective(10001,List.of(I1),policy).denyNetwork());sessions.foreground(10001,false);sessions.foreground(10001,true);
            check(sessions.effective(10001,List.of(I1),policy).denyNetwork());
        });
        test("delegations bind proxy, installation, operation, scope, version and session",()->{
            AccessDelegations d=new AccessDelegations();ResourceAccess read=new ResourceAccess(Resource.FILES,Operation.READ);
            String token=d.issue(10001,1000,List.of(I1),read,Set.of("object-1"),7,3,100,1000);
            check(d.resolve(token,1000,read,Set.of("object-1"),List.of(I1),7,3,101).sourceUid()==10001);
            fails(SecurityException.class,()->d.resolve(token,10002,read,Set.of("object-1"),List.of(I1),7,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,read,Set.of(),List.of(I1),7,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,read,Set.of("object-2"),List.of(I1),7,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,new ResourceAccess(Resource.FILES,Operation.WRITE),Set.of("object-1"),List.of(I1),7,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,read,Set.of("object-1"),List.of(I2),7,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,read,Set.of("object-1"),List.of(I1),8,3,101));
            fails(SecurityException.class,()->d.resolve(token,1000,read,Set.of("object-1"),List.of(I1),7,4,101));
            fails(SecurityException.class,()->d.inspect(token,1000,1100));
            d.revokeSource(10001);fails(SecurityException.class,()->d.inspect(token,1000,102));
        });
        test("user removal revokes only that user's delegation and cleanup rejects stale enumeration",()->{
            AccessDelegations d=new AccessDelegations();ResourceAccess read=new ResourceAccess(Resource.CLIPBOARD,Operation.READ);
            String keep=d.issue(10001,1000,List.of(I1),read,Set.of(),1,1,0,1000);
            String remove=d.issue(1010001,1000,List.of(I2),read,Set.of(),1,1,0,1000);
            d.revokeMatching(uid->uid/100000==10);check(d.inspect(keep,1000,1).sourceUid()==10001);
            fails(SecurityException.class,()->d.inspect(remove,1000,1));
            PolicyStore store=new PolicyStore(new Memory());store.update(List.of(I1),restricted(),0);
            long enumerated=store.version();store.update(List.of(I2),restricted(),enumerated);
            fails(ConcurrentModificationException.class,()->store.retainUserInstallations(0,Map.of(),enumerated));
            fails(ConcurrentModificationException.class,()->store.retainUsers(Set.of(),enumerated));
            check(store.entries().containsKey(I1)&&store.entries().containsKey(I2));
        });
        test("tablet resource pruning removes cellular/SMS/CallLog/NFC while retaining 25 tablet resources",()->{
            check(Resource.ALL.length==25);
            for(String removed:List.of("CELL_INFO","SMS_READ","CALL_LOG","NFC","SMS_SEND","PHONE_CALL")){
                fails(IllegalArgumentException.class,()->Resource.valueOf(removed));
            }
            check(Resource.LOCATION.supportsMock&&Resource.WIFI_INFO.supportsMock&&Resource.BLUETOOTH_INFO.supportsMock);
            check("org.mojito.local-proof.v1".equals(LocalDeviceProof.METHOD));
            check("mojito-synthetic-device-v1".equals(LocalDeviceProof.PROFILE));
        });
        test("V-14 sharedUserId 3-package restrictAll is permutation-invariant across ASK + conflicts",()->{
            ResourceRule ask=ResourceRule.ASK;
            ResourceRule scopeA=new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of("obj.a"),Map.of());
            ResourceRule scopeB=new ResourceRule(ResourceRule.Action.ALLOW,ResourceRule.Lifetime.ALWAYS,Set.of("obj.b"),Map.of());
            ResourceRule mock1=new ResourceRule(ResourceRule.Action.MOCK,ResourceRule.Lifetime.ALWAYS,Set.of(),Map.of("text","m1"));
            ResourceRule mock2=new ResourceRule(ResourceRule.Action.MOCK,ResourceRule.Lifetime.ALWAYS,Set.of(),Map.of("text","m2"));
            // All 6 permutations of (ASK, scopeA, scopeB) must yield DENY (disjoint scopes cannot be masked by ASK).
            List<List<ResourceRule>> scopePerms=List.of(
                    List.of(ask,scopeA,scopeB),List.of(ask,scopeB,scopeA),
                    List.of(scopeA,ask,scopeB),List.of(scopeA,scopeB,ask),
                    List.of(scopeB,ask,scopeA),List.of(scopeB,scopeA,ask));
            for(var perm:scopePerms)check(ResourceRule.restrictAll(perm).equals(ResourceRule.DENY));
            // All 6 permutations of (ASK, mock1, mock2) must yield DENY (conflicting mocks cannot be masked by ASK).
            List<List<ResourceRule>> mockPerms=List.of(
                    List.of(ask,mock1,mock2),List.of(ask,mock2,mock1),
                    List.of(mock1,ask,mock2),List.of(mock1,mock2,ask),
                    List.of(mock2,ask,mock1),List.of(mock2,mock1,ask));
            for(var perm:mockPerms)check(ResourceRule.restrictAll(perm).equals(ResourceRule.DENY));
            // PolicyStore snapshot for 3 shared-UID packages must be independent of list ordering.
            Identity three=new Identity(0,"example.three",A);
            Installation i3=new Installation(three,"00000000-0000-4000-8000-000000000009");
            PolicyStore ps=new PolicyStore(new Memory());
            ps.update(List.of(I1),Policy.DEFAULT.with(Resource.PACKAGES,scopeA),0);
            ps.update(List.of(I2),Policy.DEFAULT.with(Resource.PACKAGES,scopeB),1);
            ps.update(List.of(i3),Policy.DEFAULT,2);
            Policy p1=ps.snapshot(List.of(I1,I2,i3),true).policy();
            Policy p2=ps.snapshot(List.of(i3,I1,I2),true).policy();
            Policy p3=ps.snapshot(List.of(I1,i3,I2),true).policy();
            check(p1.equals(p2)&&p2.equals(p3));
            check(p1.rule(Resource.PACKAGES,Operation.DISCOVER).equals(ResourceRule.DENY));
            // Policy.restrictAll 3-way conflicting sceneFields must clear scene in every permutation.
            Policy sc1=Policy.SYSTEM.withScene(Map.of("seed","s1"));
            Policy sc2=Policy.SYSTEM.withScene(Map.of("seed","s2"));
            Policy sc3=Policy.SYSTEM.withScene(Map.of("seed","s3"));
            check(Policy.restrictAll(List.of(sc1,sc2,sc3)).sceneFields().isEmpty());
            check(Policy.restrictAll(List.of(sc3,sc1,sc2)).sceneFields().isEmpty());
        });
        test("V-10 CallerIdentityCache userSerialsMatching collects serials by Android UID predicate",()->{
            CallerIdentityCache cache=new CallerIdentityCache();
            Installation u10App=new Installation(new Identity(12,"example.work",A),"00000000-0000-4000-8000-000000000010");
            Installation u0App=new Installation(new Identity(10,"example.owner",A),"00000000-0000-4000-8000-000000000011");
            cache.publish(cache.begin(1010123),List.of(u10App));
            cache.publish(cache.begin(10123),List.of(u0App));
            Set<Integer> u10Serials=cache.userSerialsMatching(uid->uid/100000==10);
            check(u10Serials.equals(Set.of(12)));
        });
        System.out.println("Passed "+passed+" core cases");
    }
}
