// SPDX-License-Identifier: Apache-2.0
// A read-only JCA signing service for AOSP SignApk. Only the publisher's
// offline preparation step supplies a signing key. No network or APK parser.
package community.mojito;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.security.*;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.*;

public final class MojitoSignatures extends Provider {
    private static volatile Path repository;

    public MojitoSignatures(String directory) {
        super("MojitoSignatures", "1", "Offline signature responses for TB522FU");
        repository = Path.of(directory);
        put("KeyStore.MOJITO", Store.class.getName());
        put("Signature.SHA256withRSA", Response.class.getName());
        put("Signature.SHA256withRSA SupportedKeyClasses", Handle.class.getName());
    }

    private static final class Handle implements PrivateKey {
        public String getAlgorithm() { return "RSA"; }
        public String getFormat() { return null; }
        public byte[] getEncoded() { return null; }
    }

    public static final class Store extends KeyStoreSpi {
        private Certificate certificate;

        @Override public void engineLoad(InputStream stream, char[] password) throws IOException {
            try (InputStream in = Files.newInputStream(repository.resolve("platform.x509.pem"))) {
                certificate = CertificateFactory.getInstance("X.509").generateCertificate(in);
            } catch (GeneralSecurityException error) {
                throw new IOException(error);
            }
        }

        @Override public KeyStore.Entry engineGetEntry(String name, KeyStore.ProtectionParameter p) {
            if (!engineContainsAlias(name)) return null;
            return new KeyStore.PrivateKeyEntry(new Handle(), new Certificate[]{certificate});
        }
        @Override public Key engineGetKey(String name, char[] password) {
            return engineContainsAlias(name) ? new Handle() : null;
        }
        @Override public Certificate[] engineGetCertificateChain(String name) {
            return engineContainsAlias(name) ? new Certificate[]{certificate} : null;
        }
        @Override public Certificate engineGetCertificate(String name) {
            return engineContainsAlias(name) ? certificate : null;
        }
        @Override public boolean engineContainsAlias(String name) { return "platform".equals(name); }
        @Override public boolean engineIsKeyEntry(String name) { return engineContainsAlias(name); }
        @Override public String engineGetCertificateAlias(Certificate c) {
            return certificate.equals(c) ? "platform" : null;
        }
        @Override public Enumeration<String> engineAliases() {
            return Collections.enumeration(List.of("platform"));
        }
        @Override public boolean engineIsCertificateEntry(String name) { return false; }
        @Override public Date engineGetCreationDate(String name) { return null; }
        @Override public int engineSize() { return 1; }
        @Override public void engineDeleteEntry(String n) { throw readOnly(); }
        @Override public void engineSetCertificateEntry(String n, Certificate c) { throw readOnly(); }
        @Override public void engineSetKeyEntry(String n, Key k, char[] p, Certificate[] c) {
            throw readOnly();
        }
        @Override public void engineSetKeyEntry(String n, byte[] k, Certificate[] c) {
            throw readOnly();
        }
        @Override public void engineStore(OutputStream s, char[] p) { throw readOnly(); }
        private UnsupportedOperationException readOnly() { return new UnsupportedOperationException(); }
    }

    public static final class Response extends SignatureSpi {
        private final ByteArrayOutputStream data = new ByteArrayOutputStream();

        @Override protected void engineInitSign(PrivateKey key) throws InvalidKeyException {
            if (!(key instanceof Handle)) throw new InvalidKeyException();
            data.reset();
        }
        @Override protected void engineUpdate(byte b) { data.write(b); }
        @Override protected void engineUpdate(byte[] b, int start, int length) {
            data.write(b, start, length);
        }
        @Override protected byte[] engineSign() throws SignatureException {
            byte[] request = data.toByteArray();
            data.reset();
            try {
                String id = HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(request));
                Path file = repository.resolve(id + ".sig");
                String record = System.getProperty("mojito.publisher.pk8");
                byte[] result;
                if (record != null) {
                    // Explicit publisher mode, using a fresh response directory.
                    var key = KeyFactory.getInstance("RSA").generatePrivate(
                            new PKCS8EncodedKeySpec(Files.readAllBytes(Path.of(record))));
                    Signature signer = Signature.getInstance("SHA256withRSA", "SunRsaSign");
                    signer.initSign(key);
                    signer.update(request);
                    result = signer.sign();
                } else {
                    if (Files.size(file) != 256) throw new SignatureException("Bad response size");
                    result = Files.readAllBytes(file);
                }
                Store store = new Store();
                store.engineLoad(null, null);
                Signature verifier = Signature.getInstance("SHA256withRSA", "SunRsaSign");
                verifier.initVerify(store.engineGetCertificate("platform"));
                verifier.update(request);
                if (!verifier.verify(result)) throw new SignatureException("Untrusted response");
                if (record != null && !Files.exists(file)) {
                    Files.write(file, result, StandardOpenOption.CREATE_NEW);
                }
                return result;
            } catch (GeneralSecurityException | IOException error) {
                throw new SignatureException("Missing or invalid project signature", error);
            }
        }

        @Override protected void engineInitVerify(PublicKey k) throws InvalidKeyException {
            throw new InvalidKeyException();
        }
        @Override protected boolean engineVerify(byte[] b) throws SignatureException {
            throw new SignatureException();
        }
        @Override @Deprecated protected void engineSetParameter(String s, Object o) {
            throw new UnsupportedOperationException();
        }
        @Override @Deprecated protected Object engineGetParameter(String s) {
            throw new UnsupportedOperationException();
        }
    }
}
