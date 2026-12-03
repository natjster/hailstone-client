package org.projecthailstone.hailstone;

import android.content.Context;
import android.content.SharedPreferences;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.util.Base64;
import android.util.Log;

import java.security.GeneralSecurityException;
import java.security.InvalidKeyException;
import java.security.KeyStore;
import java.security.MessageDigest;
import java.security.UnrecoverableKeyException;
import java.util.Arrays;

import javax.crypto.AEADBadTagException;
import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/**
 * Hardware-backed AndroidKeyStore AES-256-GCM credential storage for Hailstone saved passwords.
 * Invoked from native C++ via JNI (src/platform/credentials.cpp).
 */
public final class AndroidCredentials {
    private static final String TAG = "HailstoneCreds";
    private static final String ANDROID_KEYSTORE = "AndroidKeyStore";
    private static final String KEY_ALIAS = "org.projecthailstone.hailstone.credentials.v1";
    private static final String PREFS_NAME = "hailstone_credentials";
    private static final String TRANSFORMATION = "AES/GCM/NoPadding";
    private static final byte BLOB_VERSION = 1;
    private static final int GCM_IV_BYTES = 12;
    private static final int GCM_TAG_BITS = 128;
    private static final int GCM_TAG_BYTES = GCM_TAG_BITS / 8;

    private static final Object LOCK = new Object();

    private AndroidCredentials() {}

    public static boolean isAvailable(Context context) {
        if (context == null) {
            return false;
        }
        synchronized (LOCK) {
            try {
                return getOrCreateKey(false) != null;
            } catch (Exception e) {
                Log.w(TAG, "AndroidKeyStore unavailable: " + e);
                return false;
            }
        }
    }

    /**
     * Returns Object[2]: [0] = byte[] password (or null if not found / error), [1] = String error (or null).
     */
    public static Object[] load(Context context, byte[] server, byte[] username) {
        if (context == null || server == null || username == null) {
            return new Object[] { null, "invalid credential lookup arguments" };
        }
        synchronized (LOCK) {
            try {
                SharedPreferences prefs = prefs(context);
                String entryKey = storageKey(server, username);
                String encoded = prefs.getString(entryKey, null);
                if (encoded == null || encoded.isEmpty()) {
                    return new Object[] { null, null };
                }

                byte[] blob;
                try {
                    blob = Base64.decode(encoded, Base64.NO_WRAP);
                } catch (IllegalArgumentException badBase64) {
                    prefs.edit().remove(entryKey).commit();
                    return new Object[] { null, null };
                }
                if (blob.length < 1 + GCM_IV_BYTES + GCM_TAG_BYTES || blob[0] != BLOB_VERSION) {
                    prefs.edit().remove(entryKey).commit();
                    return new Object[] { null, null };
                }

                SecretKey key = getOrCreateKey(false);
                if (key == null) {
                    return new Object[] { null, "AndroidKeyStore key unavailable" };
                }

                Cipher cipher = Cipher.getInstance(TRANSFORMATION);
                GCMParameterSpec spec = new GCMParameterSpec(GCM_TAG_BITS, blob, 1, GCM_IV_BYTES);
                cipher.init(Cipher.DECRYPT_MODE, key, spec);
                byte[] plaintext = cipher.doFinal(blob, 1 + GCM_IV_BYTES, blob.length - 1 - GCM_IV_BYTES);
                return new Object[] { plaintext, null };
            } catch (AEADBadTagException | UnrecoverableKeyException | InvalidKeyException e) {
                // Key was invalidated (e.g., backup restore or lock-screen reset) or ciphertext corrupted:
                // drop the unreadable entry so the user can sign in and re-save cleanly.
                Log.w(TAG, "Stored credential unreadable (" + e.getClass().getSimpleName() + "); clearing entry");
                try {
                    prefs(context).edit().remove(storageKey(server, username)).commit();
                } catch (Exception ignored) {
                }
                return new Object[] { null, null };
            } catch (Exception e) {
                Log.w(TAG, "Failed to load credential: " + e);
                return new Object[] { null, "reading AndroidKeyStore failed: " + describe(e) };
            }
        }
    }

    /**
     * Encrypts and stores the password. Returns null on success, or an error string on failure.
     */
    public static String save(Context context, byte[] server, byte[] username, byte[] password) {
        if (context == null || server == null || username == null || password == null) {
            return "invalid credential save arguments";
        }
        synchronized (LOCK) {
            try {
                try {
                    return saveWithKey(context, server, username, password, getOrCreateKey(false));
                } catch (UnrecoverableKeyException | InvalidKeyException e) {
                    Log.w(TAG, "AndroidKeyStore key invalidated; regenerating key and retrying save");
                    SecretKey fresh = getOrCreateKey(true);
                    return saveWithKey(context, server, username, password, fresh);
                }
            } catch (Exception e) {
                Log.w(TAG, "Failed to save credential: " + e);
                return "saving to AndroidKeyStore failed: " + describe(e);
            }
        }
    }

    /**
     * Erases the saved password if present. Returns null on success, or an error string on failure.
     */
    public static String erase(Context context, byte[] server, byte[] username) {
        if (context == null || server == null || username == null) {
            return "invalid credential erase arguments";
        }
        synchronized (LOCK) {
            try {
                String entryKey = storageKey(server, username);
                boolean ok = prefs(context).edit().remove(entryKey).commit();
                return ok ? null : "could not commit credential removal";
            } catch (Exception e) {
                Log.w(TAG, "Failed to erase credential: " + e);
                return "removing from AndroidKeyStore failed: " + describe(e);
            }
        }
    }

    private static String saveWithKey(Context context, byte[] server, byte[] username, byte[] password, SecretKey key)
            throws GeneralSecurityException {
        if (key == null) {
            return "AndroidKeyStore key unavailable";
        }
        Cipher cipher = Cipher.getInstance(TRANSFORMATION);
        cipher.init(Cipher.ENCRYPT_MODE, key);
        byte[] iv = cipher.getIV();
        if (iv == null || iv.length != GCM_IV_BYTES) {
            return "unexpected AES-GCM IV length from AndroidKeyStore";
        }
        byte[] ciphertext = cipher.doFinal(password);
        byte[] blob = new byte[1 + iv.length + ciphertext.length];
        blob[0] = BLOB_VERSION;
        System.arraycopy(iv, 0, blob, 1, iv.length);
        System.arraycopy(ciphertext, 0, blob, 1 + iv.length, ciphertext.length);
        String encoded = Base64.encodeToString(blob, Base64.NO_WRAP);
        Arrays.fill(blob, (byte) 0);
        Arrays.fill(ciphertext, (byte) 0);

        String entryKey = storageKey(server, username);
        boolean ok = prefs(context).edit().putString(entryKey, encoded).commit();
        return ok ? null : "could not persist encrypted credential";
    }

    private static SharedPreferences prefs(Context context) {
        return context.getApplicationContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }

    private static SecretKey getOrCreateKey(boolean forceRegenerate) throws Exception {
        KeyStore ks = KeyStore.getInstance(ANDROID_KEYSTORE);
        ks.load(null);
        if (forceRegenerate && ks.containsAlias(KEY_ALIAS)) {
            ks.deleteEntry(KEY_ALIAS);
        }
        if (ks.containsAlias(KEY_ALIAS)) {
            KeyStore.Entry entry = ks.getEntry(KEY_ALIAS, null);
            if (entry instanceof KeyStore.SecretKeyEntry) {
                SecretKey existing = ((KeyStore.SecretKeyEntry) entry).getSecretKey();
                if (existing != null) {
                    return existing;
                }
            }
            ks.deleteEntry(KEY_ALIAS);
        }
        KeyGenerator keyGen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE);
        KeyGenParameterSpec spec = new KeyGenParameterSpec.Builder(
                KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .setUserAuthenticationRequired(false)
                .build();
        keyGen.init(spec);
        return keyGen.generateKey();
    }

    private static String storageKey(byte[] server, byte[] username) throws GeneralSecurityException {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        md.update(server);
        md.update((byte) 0);
        md.update(username);
        byte[] digest = md.digest();
        StringBuilder sb = new StringBuilder(3 + digest.length * 2);
        sb.append("v1_");
        for (byte b : digest) {
            sb.append(Character.forDigit((b >>> 4) & 0xf, 16));
            sb.append(Character.forDigit(b & 0xf, 16));
        }
        return sb.toString();
    }

    private static String describe(Exception e) {
        String msg = e.getMessage();
        return (msg != null && !msg.isEmpty()) ? msg : e.getClass().getSimpleName();
    }
}
