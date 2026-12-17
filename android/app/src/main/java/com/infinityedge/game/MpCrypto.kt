package com.infinityedge.game

import com.google.gson.JsonArray
import com.google.gson.JsonObject
import com.google.gson.JsonParser
import java.math.BigInteger
import java.security.KeyFactory
import java.security.Signature
import java.security.spec.PKCS8EncodedKeySpec
import java.security.spec.X509EncodedKeySpec
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.SecretKey
import javax.crypto.SecretKeyFactory
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.PBEKeySpec
import javax.crypto.spec.SecretKeySpec

/**
 * Pure Kotlin port of the Web multiplayer signalling crypto (src/game/mp/cert.ts
 * and mp/crypto.ts): host P-256 certificates/answer signatures, BIP-340 channel
 * challenge auth, PBKDF2-SHA256 password key derivation, AES-256-GCM sealed
 * signalling payloads, and NIP-01-style signalling JSON helpers.
 */
object MpCrypto {
    const val MP_PROTOCOL = 1
    const val KIND_OFFER = 1
    const val KIND_DELETE = 5
    const val KIND_SIGNAL = 25050
    const val KIND_ROOM = 30333
    const val KIND_DM = 4
    const val PBKDF2_ITERATIONS = 150_000

    fun b64(bytes: ByteArray): String = Base64.getEncoder().encodeToString(bytes)
    fun unb64(text: String): ByteArray? = try { Base64.getDecoder().decode(text.trim()) } catch (_: Exception) { null }
    fun sha256Hex(text: String): String = NostrCrypto.sha256Hex(text.toByteArray(Charsets.UTF_8))
    fun roomCoordinate(hostPubkey: String, roomId: String): String = "$KIND_ROOM:$hostPubkey:$roomId"

    fun certPayload(roomId: String, hostPubkey: String, created: Long, expires: Long, keySpki: String): ByteArray =
        "ie3d-mp-cert-v1|$roomId|$hostPubkey|$created|$expires|$keySpki".toByteArray(Charsets.UTF_8)

    fun verifyHostCert(roomId: String, hostPubkey: String, keySpki: String, created: Long, expires: Long, sigHex: String): Boolean {
        if (keySpki.isEmpty() || sigHex.length != 128) return false
        if (expires > 0 && expires * 1000L < System.currentTimeMillis()) return false
        return try {
            val pub = NostrCrypto.hexDecode(hostPubkey)
            val sig = NostrCrypto.hexDecode(sigHex)
            NostrCrypto.schnorrVerify(certPayload(roomId, hostPubkey, created, expires, keySpki), pub, sig)
        } catch (_: Exception) { false }
    }

    fun answerPayload(roomId: String, from: String, to: String, sdp: String): ByteArray =
        "ie3d-mp-answer-v1|$roomId|$from|$to|${sha256Hex(sdp)}".toByteArray(Charsets.UTF_8)

    private fun derInteger(v: BigInteger): ByteArray {
        var b = v.toByteArray()
        if (b.size > 1 && b[0] == 0.toByte() && (b[1].toInt() and 0x80) == 0) b = b.copyOfRange(1, b.size)
        val out = ByteArray(2 + b.size)
        out[0] = 0x02
        out[1] = b.size.toByte()
        System.arraycopy(b, 0, out, 2, b.size)
        return out
    }

    /** WebCrypto ECDSA signatures are raw r||s; Java expects ASN.1 DER. */
    fun rawEcdsaToDer(raw: ByteArray): ByteArray {
        val r = BigInteger(1, raw.copyOfRange(0, 32))
        val s = BigInteger(1, raw.copyOfRange(32, 64))
        val rb = derInteger(r)
        val sb = derInteger(s)
        val body = rb + sb
        val out = ByteArray(2 + body.size)
        out[0] = 0x30
        out[1] = body.size.toByte()
        System.arraycopy(body, 0, out, 2, body.size)
        return out
    }

    fun derEcdsaToRaw(der: ByteArray): ByteArray? {
        try {
            if (der.size < 8 || der[0] != 0x30.toByte()) return null
            var pos = 2
            if ((der[1].toInt() and 0x80) != 0) pos += (der[1].toInt() and 0x7f)
            if (der[pos] != 0x02.toByte()) return null
            val rLen = der[pos + 1].toInt()
            val r = BigInteger(1, der.copyOfRange(pos + 2, pos + 2 + rLen))
            pos += 2 + rLen
            if (der[pos] != 0x02.toByte()) return null
            val sLen = der[pos + 1].toInt()
            val s = BigInteger(1, der.copyOfRange(pos + 2, pos + 2 + sLen))
            val raw = ByteArray(64)
            val rb = NostrCrypto.bigIntToBytes(r, 32)
            val sb = NostrCrypto.bigIntToBytes(s, 32)
            System.arraycopy(rb, 0, raw, 0, 32)
            System.arraycopy(sb, 0, raw, 32, 32)
            return raw
        } catch (_: Exception) { return null }
    }

    fun verifyP256(spkiB64: String, msg: ByteArray, sigB64: String): Boolean {
        return try {
            val spki = unb64(spkiB64) ?: return false
            if (sigB64.isEmpty()) return false
            val raw = unb64(sigB64) ?: return false
            if (raw.size != 64) return false
            val pub = KeyFactory.getInstance("EC").generatePublic(X509EncodedKeySpec(spki))
            val verifier = Signature.getInstance("SHA256withECDSA")
            verifier.initVerify(pub)
            verifier.update(msg)
            verifier.verify(rawEcdsaToDer(raw))
        } catch (_: Exception) { false }
    }

    fun verifyAnswer(spkiB64: String, roomId: String, hostPubkey: String, from: String, to: String,
                     sdp: String, sigB64: String): Boolean =
        verifyP256(spkiB64, answerPayload(roomId, from, to, sdp), sigB64)

    fun authPayload(roomId: String, hostPubkey: String, guestPubkey: String, nonce: String): ByteArray =
        "ie3d-mp-auth-v1|$roomId|$hostPubkey|$guestPubkey|$nonce".toByteArray(Charsets.UTF_8)

    fun verifyAuth(hostPubkey: String, roomId: String, guestPubkey: String, nonce: String, sigHex: String): Boolean {
        if (sigHex.length != 128) return false
        return try {
            NostrCrypto.schnorrVerify(authPayload(roomId, hostPubkey, guestPubkey, nonce),
                NostrCrypto.hexDecode(hostPubkey), NostrCrypto.hexDecode(sigHex))
        } catch (_: Exception) { false }
    }

    fun signAuth(sk: ByteArray, roomId: String, hostPubkey: String, guestPubkey: String, nonce: String): String =
        NostrCrypto.hexEncode(NostrCrypto.schnorrSign(authPayload(roomId, hostPubkey, guestPubkey, nonce), sk))

    fun signAnswerP256(privateKeyPkcs8: ByteArray, roomId: String, from: String, to: String, sdp: String): String {
        val key = KeyFactory.getInstance("EC").generatePrivate(PKCS8EncodedKeySpec(privateKeyPkcs8))
        val signer = Signature.getInstance("SHA256withECDSA")
        signer.initSign(key)
        signer.update(answerPayload(roomId, from, to, sdp))
        // WebCrypto ECDSA outputs raw r||s; Java outputs ASN.1 DER.
        val raw = derEcdsaToRaw(signer.sign()) ?: ByteArray(0)
        return b64(raw)
    }

    fun spkiOf(publicKey: java.security.PublicKey): String = b64(publicKey.encoded)
    fun signP256Raw(privateKey: java.security.PrivateKey, msg: ByteArray): String {
        val signer = Signature.getInstance("SHA256withECDSA")
        signer.initSign(privateKey)
        signer.update(msg)
        return b64(derEcdsaToRaw(signer.sign()) ?: ByteArray(0))
    }

    fun signHostCert(roomId: String, hostPubkey: String, created: Long, expires: Long, keySpki: String, sk: ByteArray): String =
        NostrCrypto.hexEncode(NostrCrypto.schnorrSign(certPayload(roomId, hostPubkey, created, expires, keySpki), sk))

    fun deriveKey(password: String, saltHex: String): SecretKey {
        val salt = NostrCrypto.hexDecode(saltHex)
        val factory = SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256")
        val spec = PBEKeySpec(password.toCharArray(), salt, PBKDF2_ITERATIONS, 256)
        val raw = factory.generateSecret(spec).encoded
        return SecretKeySpec(raw, "AES")
    }

    fun encryptJson(key: SecretKey, obj: JsonObject): String {
        val iv = NostrCrypto.randomBytes(12)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(128, iv))
        val ct = cipher.doFinal(obj.toString().toByteArray(Charsets.UTF_8))
        return b64(iv + ct)
    }

    fun decryptJson(key: SecretKey, b64Text: String): JsonObject? {
        return try {
            val raw = unb64(b64Text) ?: return null
            if (raw.size < 12 + 16) return null
            val iv = raw.copyOfRange(0, 12)
            val ct = raw.copyOfRange(12, raw.size)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(128, iv))
            val plain = String(cipher.doFinal(ct), Charsets.UTF_8)
            JsonParser.parseString(plain).asJsonObject
        } catch (_: Exception) { null }
    }

    private fun copyJson(o: JsonObject): JsonObject = JsonParser.parseString(o.toString()).asJsonObject

    /** Seal sdp/candidates/name/sig into `enc`; unprotected rooms pass through. */
    fun sealSignal(key: SecretKey?, msg: JsonObject): JsonObject {
        if (key == null) return copyJson(msg)
        val rest = copyJson(msg)
        val secret = JsonObject()
        for (field in listOf("sdp", "candidates", "name", "sig")) {
            if (rest.has(field) && !rest.get(field).isJsonNull) secret.add(field, rest.remove(field))
        }
        rest.addProperty("enc", encryptJson(key, secret))
        return rest
    }

    /** Open a sealed signalling message; null when it cannot be decrypted. */
    fun openSignal(key: SecretKey?, msg: JsonObject): JsonObject? {
        if (!msg.has("enc") || msg.get("enc").isJsonNull) return if (key == null) copyJson(msg) else null
        if (key == null) return null
        val secret = decryptJson(key, msg.get("enc").asString) ?: return null
        val out = copyJson(msg)
        out.remove("enc")
        for ((k, v) in secret.entrySet()) out.add(k, v)
        return out
    }

    // ------------------------------------------------------------ event JSON
    fun signalContent(roomId: String, to: String, body: JsonObject, sid: String = ""): String {
        val o = JsonObject()
        o.addProperty("v", MP_PROTOCOL)
        o.addProperty("room", roomId)
        o.addProperty("to", to)
        if (sid.isNotEmpty()) o.addProperty("sid", sid)
        for ((k, v) in body.entrySet()) {
            if (k == "v" || k == "room" || k == "to") continue
            o.add(k, v)
        }
        return o.toString()
    }

    fun signalTags(roomId: String, to: String): List<List<String>> {
        val tags = ArrayList<List<String>>()
        tags.add(listOf("d", roomId))
        if (to.isNotEmpty()) tags.add(listOf("p", to))
        return tags
    }

    fun candidateJson(candidate: String, mid: String): JsonObject = JsonObject().apply {
        addProperty("candidate", candidate)
        addProperty("sdpMid", mid)
        addProperty("sdpMLineIndex", 0)
    }
}
