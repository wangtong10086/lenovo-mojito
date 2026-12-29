// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;

/** A schema-3 primary stays readable by the installed recovery ROM. Full metadata is
 * usable only after its own commit confirmation, and only for the exact primary projection.
 * An interrupted metadata write must not match a later older-ROM update by coincidence.
 */
public final class CompatiblePolicyStorage implements PolicyStore.Storage {
    public static final String PRIMARY="environment.bin";
    public static final String CURRENT="environment.capabilities-current";
    public static final String PREVIOUS="environment.capabilities-previous";
    public static final String COMMITTED="environment.capabilities-committed";
    public interface Files {
        byte[] read(String name) throws IOException;
        void writeAtomic(String name,byte[] bytes) throws IOException;
        void backup(byte[] bytes,int schema) throws IOException;
    }
    private final Files files;
    public CompatiblePolicyStorage(Files files){this.files=files;}
    private static byte[] digest(byte[] bytes){
        try{return MessageDigest.getInstance("SHA-256").digest(bytes);}
        catch(NoSuchAlgorithmException impossible){throw new AssertionError(impossible);}
    }
    private static boolean confirmed(byte[] full,byte[] seal){
        // Existing schema-4 records predate the seal; their validated projection remains
        // the migration authority. All schema-5 writes require a confirmation digest.
        return ByteBuffer.wrap(full).getInt(4)==4 || seal!=null&&MessageDigest.isEqual(digest(full),seal);
    }
    @Override public byte[] read() throws IOException {
        byte[] primary=files.read(PRIMARY);
        if(primary==null)return null;
        byte[] seal=files.read(COMMITTED);boolean incomplete=false;
        for(String slot:new String[]{CURRENT,PREVIOUS}){
            byte[] full=files.read(slot);
            if(full!=null&&Arrays.equals(PolicyStore.legacyProjection(full),primary)){
                if(confirmed(full,seal))return full;
                incomplete=true;
            }
        }
        if(incomplete)throw new IOException("Policy metadata commit is not confirmed");
        // An older authorized ROM updated the primary. Use its frozen capabilities;
        // unmatched full metadata cannot restore newer grants or scene configuration.
        return primary;
    }
    @Override public void backupBeforeMigration(byte[] bytes,int schema)throws IOException{files.backup(bytes,schema);}
    @Override public void writeAtomic(byte[] full) throws IOException {
        byte[] projection=PolicyStore.legacyProjection(full);
        byte[] primary=files.read(PRIMARY),current=files.read(CURRENT),seal=files.read(COMMITTED);
        if(current!=null&&primary!=null&&Arrays.equals(PolicyStore.legacyProjection(current),primary)&&confirmed(current,seal))
            files.writeAtomic(PREVIOUS,current);
        files.writeAtomic(CURRENT,full);
        files.writeAtomic(PRIMARY,projection);
        files.writeAtomic(COMMITTED,digest(full));
    }
}
