// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.MessageDigest;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.Signature;
import java.security.interfaces.ECPublicKey;
import java.security.spec.X509EncodedKeySpec;

/** Wire format for the project trust domain. The statement contains synthetic claims only. */
public final class LocalDeviceProof {
    public static final String METHOD = "org.mojito.local-proof.v1";
    public static final String PROFILE = "mojito-synthetic-device-v1";
    public static final int CHALLENGE_BYTES = 32;
    public static final int MAX_PUBLIC_KEY_BYTES = 128;
    public static final int MAX_SIGNATURE_BYTES = 80;

    private static final byte[] STATEMENT_DOMAIN =
            "MOJITO_PROJECT_LOCAL_PROOF_STATEMENT_V1\n".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] KEY_DOMAIN =
            "MOJITO_PROJECT_LOCAL_PROOF_KEY_V1\n".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] PROFILE_BYTES = PROFILE.getBytes(StandardCharsets.US_ASCII);
    private static final int SUBJECT_HEX_BYTES = 64;

    private LocalDeviceProof() {}

    /** The subject is the synthetic scene revision for the original installation. */
    public static byte[] statement(byte[] challenge, String syntheticSubject) {
        if (challenge == null || challenge.length != CHALLENGE_BYTES || syntheticSubject == null
                || !syntheticSubject.matches("[0-9a-f]{64}")) {
            throw new IllegalArgumentException("Invalid local proof challenge or synthetic subject");
        }
        return ByteBuffer.allocate(STATEMENT_DOMAIN.length + CHALLENGE_BYTES + PROFILE_BYTES.length
                        + SUBJECT_HEX_BYTES)
                .put(STATEMENT_DOMAIN).put(challenge).put(PROFILE_BYTES)
                .put(syntheticSubject.getBytes(StandardCharsets.US_ASCII)).array();
    }

    /** The project issuer authorizes a separately generated local proof signing key. */
    public static byte[] keyAuthorization(byte[] signingKey) throws GeneralSecurityException {
        decodeKey(signingKey);
        return ByteBuffer.allocate(KEY_DOMAIN.length + signingKey.length)
                .put(KEY_DOMAIN).put(signingKey).array();
    }

    public static PublicKey decodeKey(byte[] encoded) throws GeneralSecurityException {
        if (encoded == null || encoded.length == 0 || encoded.length > MAX_PUBLIC_KEY_BYTES) {
            throw new GeneralSecurityException("Invalid local proof public key size");
        }
        PublicKey key = KeyFactory.getInstance("EC").generatePublic(new X509EncodedKeySpec(encoded));
        if (!(key instanceof ECPublicKey ec)
                || ec.getParams().getCurve().getField().getFieldSize() != 256
                || !MessageDigest.isEqual(key.getEncoded(), encoded)) {
            throw new GeneralSecurityException("Invalid local proof public key");
        }
        return key;
    }

    public static byte[] sign(PrivateKey key, byte[] message) throws GeneralSecurityException {
        Signature signer = Signature.getInstance("SHA256withECDSA");
        signer.initSign(key);
        signer.update(message);
        return signer.sign();
    }

    public static boolean verify(PublicKey key, byte[] message, byte[] signature)
            throws GeneralSecurityException {
        if (signature == null || signature.length == 0 || signature.length > MAX_SIGNATURE_BYTES) {
            return false;
        }
        Signature verifier = Signature.getInstance("SHA256withECDSA");
        verifier.initVerify(key);
        verifier.update(message);
        return verifier.verify(signature);
    }

    public static boolean verifyResponse(byte[] trustedIssuer, byte[] signingKey,
            byte[] authorization, byte[] challenge, String syntheticSubject, byte[] signature)
            throws GeneralSecurityException {
        return verify(decodeKey(trustedIssuer), keyAuthorization(signingKey), authorization)
                && verify(decodeKey(signingKey), statement(challenge, syntheticSubject), signature);
    }
}
