import java.security.Key;
import java.security.KeyStore;
import java.security.spec.AlgorithmParameterSpec;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/** Runs with -Xcheck:jni. All Android and provider operations are in-memory doubles. */
public final class StoreFixture {
    private static final String FILE = "org.jvav.system_store.v1";
    private static final Preferences PREFS = new Preferences();
    private static final List<byte[]> clearAfterUse = new ArrayList<>();
    private static String identifier;
    private static SecretKey wrappingKey;
    private static byte[] saved, staged;
    private static int fault, generated;

    private static native int exercise(StoreFixture context, int operation);

    public Preferences getSharedPreferences(String file, int mode) {
        assert fault != -1 && file.equals(FILE) && mode == 0;
        return PREFS;
    }

    public static final class Preferences {
        final Map<String, String> data = new HashMap<>();
        public Map<String, String> getAll() { return data; }
        public String getString(String name, String fallback) {
            assert Thread.holdsLock(this) && fallback == null;
            return data.get(name);
        }
        public Editor edit() { return new Editor(); }
        public final class Editor {
            private String encoded;
            public Editor putString(String name, String packet) {
                assert name.equals(identifier);
                byte[] envelope = Base64.getDecoder().decode(packet);
                assert envelope.length == 28 + staged.length;
                for (int i = 0; i < envelope.length; ++i)
                    assert envelope[i] == (i < 12 ? 29 : 38);
                this.encoded = packet;
                return this;
            }
            public Editor remove(String name) { assert name.equals(identifier); return this; }
            public boolean commit() {
                assert Thread.holdsLock(PREFS);
                if (fault == 1) return false;
                if (encoded == null) data.remove(identifier);
                else {
                    data.put(identifier, encoded);
                    saved = staged;
                }
                return true;
            }
        }
    }

    public static final class Store {
        private boolean loaded;
        public static Store getInstance(String provider) {
            assert provider.equals("AndroidKeyStore");
            return new Store();
        }
        public void load(KeyStore.LoadStoreParameter parameter) {
            assert parameter == null;
            loaded = true;
        }
        public Key getKey(String alias, char[] password) {
            assert loaded && alias.equals(FILE) && password == null;
            return fault == 2 ? null : wrappingKey;
        }
    }

    public static final class Spec implements AlgorithmParameterSpec {
        public static final class Builder {
            private int configured;
            public Builder(String alias, int flags) { assert alias.equals(FILE) && flags == 3; }
            public Builder setKeySize(int bits) { assert bits == 256; configured |= 1; return this; }
            public Builder setBlockModes(String[] modes) {
                assert Arrays.equals(modes, new String[]{"GCM"});
                configured |= 2;
                return this;
            }
            public Builder setEncryptionPaddings(String[] paddings) {
                assert Arrays.equals(paddings, new String[]{"NoPadding"});
                configured |= 4;
                return this;
            }
            public Spec build() { assert configured == 7; return new Spec(); }
        }
    }

    public static final class Generator {
        private boolean initialized;
        public static Generator getInstance(String algorithm, String provider) {
            assert algorithm.equals("AES") && provider.equals("AndroidKeyStore");
            return new Generator();
        }
        public void init(AlgorithmParameterSpec spec) { assert spec instanceof Spec; initialized = true; }
        public SecretKey generateKey() {
            assert initialized && wrappingKey == null && Thread.holdsLock(PREFS);
            ++generated;
            wrappingKey = new SecretKey() {
                public String getAlgorithm() { return "AES"; }
                public String getFormat() { return null; }
                public byte[] getEncoded() { throw new AssertionError("non-exportable"); }
            };
            return wrappingKey;
        }
    }

    public static final class Cipher {
        private int mode;
        private boolean aad;
        public static Cipher getInstance(String transformation) {
            assert transformation.equals("AES/GCM/NoPadding");
            return new Cipher();
        }
        public void init(int operation, Key key) {
            assert operation == 1 && key == wrappingKey;
            mode = operation;
        }
        public void init(int operation, Key key, AlgorithmParameterSpec parameters) {
            assert operation == 2 && key == wrappingKey;
            GCMParameterSpec gcm = (GCMParameterSpec) parameters;
            assert gcm.getTLen() == 128 && Arrays.equals(gcm.getIV(), getIV());
            mode = operation;
        }
        public void updateAAD(byte[] input) {
            assert Arrays.equals(input, identifier.getBytes(java.nio.charset.StandardCharsets.US_ASCII));
            aad = true;
        }
        public byte[] getIV() {
            byte[] iv = new byte[12];
            Arrays.fill(iv, (byte) 29);
            return iv;
        }
        public byte[] doFinal(byte[] input) {
            assert aad && Thread.holdsLock(PREFS);
            if (mode == 1) {
                clearAfterUse.add(input);
                if (fault == 4) throw new IllegalStateException();
                staged = input.clone();
                byte[] token = new byte[input.length + 16];
                Arrays.fill(token, (byte) 38);
                return token;
            }
            assert mode == 2 && input.length == saved.length + 16;
            for (byte b : input) assert b == 38;
            if (fault == 3) throw new IllegalStateException();
            byte[] output = saved.clone();
            clearAfterUse.add(output);
            return output;
        }
    }

    private static void check(int operation, int failure, int expected) {
        fault = failure;
        int result = exercise(new StoreFixture(), operation);
        assert result == expected : operation + "/" + failure + " returned " + result;
        assert !Thread.holdsLock(PREFS);
        for (byte[] array : clearAfterUse)
            for (byte b : array) assert b == 0 : "uncleared Java plaintext";
        clearAfterUse.clear();
    }

    public static void main(String[] args) {
        System.load(args[0]);
        identifier = args[1];
        assert exercise(null, 2) == -1;
        check(0, -1, 0);
        check(1, 0, 0);
        check(3, 1, -5);
        check(4, 1, -6);
        check(2, 2, -1);
        check(3, 2, -1);
        check(2, 3, -3);
        check(3, 4, -1);
        check(2, 0, 0);
        String packet = PREFS.data.get(identifier);
        for (String bad : new String[]{"", "⚠".repeat(40), "!".repeat(40), "A".repeat(90000)}) {
            PREFS.data.put(identifier, bad);
            check(2, 0, -3);
        }
        PREFS.data.put(identifier, packet);
        check(5, 0, 0);
        check(4, 0, 0);
        assert generated == 1 && PREFS.data.isEmpty();
        System.out.println("Android mock JNI lifecycle, failures and Java plaintext cleanup passed");
    }
}
