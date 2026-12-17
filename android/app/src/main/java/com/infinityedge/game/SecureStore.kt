package com.infinityedge.game

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Secret storage backed by an Android Keystore AES-256-GCM key. Only the
 * ciphertext (IV + tag + payload, base64) is written to private SharedPreferences;
 * the key material never leaves the Keystore. Used for the Nostr identity nsec
 * and the NIP-47 NWC connection URI (which carries the wallet secret).
 */
class SecureStore(context: Context) {
    private val prefs = context.applicationContext.getSharedPreferences("ie_secure", Context.MODE_PRIVATE)

    private fun getOrCreateKey(): SecretKey? {
        return try {
            val ks = KeyStore.getInstance("AndroidKeyStore")
            ks.load(null)
            val existing = ks.getKey(ALIAS, null) as? SecretKey
            if (existing != null) return existing
            val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
            val spec = KeyGenParameterSpec.Builder(
                ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .build()
            gen.init(spec)
            gen.generateKey()
        } catch (e: Exception) {
            android.util.Log.e("InfinityEdge", "SecureStore key unavailable: ${e.message}")
            null
        }
    }

    @Synchronized
    fun put(key: String, value: String) {
        try {
            val secret = getOrCreateKey() ?: return
            // Android Keystore generates the GCM IV itself (a caller-provided
            // IV is rejected); store it alongside the ciphertext.
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.ENCRYPT_MODE, secret)
            val iv = cipher.iv
            val ct = cipher.doFinal(value.toByteArray(Charsets.UTF_8))
            val blob = ByteArray(iv.size + ct.size)
            System.arraycopy(iv, 0, blob, 0, iv.size)
            System.arraycopy(ct, 0, blob, iv.size, ct.size)
            prefs.edit().putString(key, Base64.encodeToString(blob, Base64.NO_WRAP)).apply()
        } catch (e: Exception) {
            android.util.Log.e("InfinityEdge", "SecureStore put failed: ${e.message}")
        }
    }

    @Synchronized
    fun get(key: String): String? {
        return try {
            val encoded = prefs.getString(key, null) ?: return null
            val blob = Base64.decode(encoded, Base64.DEFAULT)
            if (blob.size < 29) return null
            val iv = blob.copyOfRange(0, 12)
            val ct = blob.copyOfRange(12, blob.size)
            val secret = getOrCreateKey() ?: return null
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, secret, GCMParameterSpec(128, iv))
            String(cipher.doFinal(ct), Charsets.UTF_8)
        } catch (e: Exception) {
            android.util.Log.e("InfinityEdge", "SecureStore get failed: ${e.message}")
            null
        }
    }

    @Synchronized
    fun remove(key: String) {
        prefs.edit().remove(key).apply()
    }

    companion object {
        private const val ALIAS = "InfinityEdgeSecretsV1"
    }
}
