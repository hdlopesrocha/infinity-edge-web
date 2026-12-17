package com.infinityedge.game

import com.google.gson.JsonArray
import com.google.gson.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.security.KeyPairGenerator
import java.security.Signature
import java.security.spec.ECGenParameterSpec

/** JVM unit tests for the Kotlin multiplayer signalling crypto port. */
class MpCryptoTest {
    private fun p256() = KeyPairGenerator.getInstance("EC").apply {
        initialize(ECGenParameterSpec("secp256r1"))
    }.generateKeyPair()

    @Test fun hostCertificateVerifiesAndTamperingFails() {
        val hostSk = NostrCrypto.hexDecode("dc9f5ce0e583107ffe1a4d44b9a7f60e864a96242b546dbd861b529149c34161")
        val hostPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(hostSk))
        val kp = p256()
        val spki = MpCrypto.b64(kp.public.encoded)
        val created = System.currentTimeMillis() / 1000
        val expires = created + 86400
        val sig = MpCrypto.signHostCert("room1", hostPub, created, expires, spki, hostSk)
        assertTrue(MpCrypto.verifyHostCert("room1", hostPub, spki, created, expires, sig))
        assertFalse(MpCrypto.verifyHostCert("room2", hostPub, spki, created, expires, sig))
        assertFalse(MpCrypto.verifyHostCert("room1", hostPub, spki, created, created - 10, sig))
    }

    @Test fun answerSignatureVerifiesAsP256() {
        val kp = p256()
        val spki = MpCrypto.b64(kp.public.encoded)
        val hostPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(NostrCrypto.randomBytes(32).also {
            // ensure valid secret key
            it[0] = 1
        }))
        val sdp = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\n"
        val sig = MpCrypto.b64(kp.public.let {
            val signer = Signature.getInstance("SHA256withECDSA")
            // Sign with the private key and convert DER -> raw via the helper.
            val signer2 = Signature.getInstance("SHA256withECDSA")
            signer2.initSign(kp.private)
            signer2.update(MpCrypto.answerPayload("room1", hostPub, "", sdp))
            MpCrypto.derEcdsaToRaw(signer2.sign())!!
        })
        assertTrue(MpCrypto.verifyAnswer(spki, "room1", hostPub, hostPub, "", sdp, sig))
        assertFalse(MpCrypto.verifyAnswer(spki, "room1", hostPub, hostPub, "", sdp + "x", sig))
        assertFalse(MpCrypto.verifyAnswer(spki, "room1", hostPub, "", hostPub, sdp, sig))
    }

    @Test fun hostSignAnswerMatchesWebCryptoRawEcdsa() {
        val kp = p256()
        val spki = MpCrypto.b64(kp.public.encoded)
        val hostPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(NostrCrypto.randomBytes(32).also { it[0] = 3 }))
        val sdp = "v=0\r\no=- 42 2 IN IP4 127.0.0.1\r\n"
        val sig = MpCrypto.signAnswerP256(kp.private.encoded, "room9", hostPub, "", sdp)
        assertEquals(88, sig.length) // 64 raw bytes in base64 = 88 chars with '='
        assertTrue(MpCrypto.verifyAnswer(spki, "room9", hostPub, hostPub, "", sdp, sig))
        assertFalse(MpCrypto.verifyAnswer(spki, "room9", hostPub, hostPub, "", sdp + "x", sig))
    }

    @Test fun authChallengeVerifies() {
        val hostSk = NostrCrypto.hexDecode("dc9f5ce0e583107ffe1a4d44b9a7f60e864a96242b546dbd861b529149c34161")
        val hostPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(hostSk))
        val guestPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(NostrCrypto.randomBytes(32).also { it[0] = 2 }))
        val nonce = "00112233445566778899aabbccddeeff"
        val sig = MpCrypto.signAuth(hostSk, "room1", hostPub, guestPub, nonce)
        assertTrue(MpCrypto.verifyAuth(hostPub, "room1", guestPub, nonce, sig))
        assertFalse(MpCrypto.verifyAuth(hostPub, "room1", guestPub, nonce + "00", sig))
    }

    @Test fun passwordSealRoundTripAndPlaintext() {
        val salt = NostrCrypto.hexEncode(NostrCrypto.randomBytes(16))
        val key = MpCrypto.deriveKey("secret-pass", salt)
        val key2 = MpCrypto.deriveKey("secret-pass", salt)
        val wrong = MpCrypto.deriveKey("wrong", salt)
        val msg = JsonObject().apply {
            addProperty("v", 1); addProperty("room", "r1"); addProperty("to", "host"); addProperty("kind", "offer")
            addProperty("offerId", "o1"); addProperty("sdp", "v=0\r\n"); addProperty("sig", "abcd")
        }
        val sealed = MpCrypto.sealSignal(key, msg)
        assertTrue(sealed.has("enc"))
        assertFalse(sealed.has("sdp"))
        assertNull(MpCrypto.openSignal(wrong, sealed))
        val open = MpCrypto.openSignal(key2, sealed)
        assertNotNull(open)
        assertEquals("v=0\r\n", open!!.get("sdp").asString)
        assertEquals("offer", open.get("kind").asString)
        // Unprotected messages pass through only without a key.
        val plain = JsonObject().apply { addProperty("kind", "join"); addProperty("name", "Pilot") }
        val openPlain = MpCrypto.openSignal(null, plain)
        assertEquals("Pilot", openPlain!!.get("name").asString)
        assertNull(MpCrypto.openSignal(key, plain))
    }

    @Test fun signalContentKeepsRoutingFields() {
        val body = JsonObject().apply {
            addProperty("kind", "answer"); addProperty("offerId", "abc"); addProperty("sdp", "sdp")
        }
        val content = MpCrypto.signalContent("room", "host", body, "sid1")
        assertTrue(content.contains("\"v\":1"))
        assertTrue(content.contains("\"room\":\"room\""))
        assertTrue(content.contains("\"to\":\"host\""))
        assertTrue(content.contains("\"sid\":\"sid1\""))
        assertTrue(content.contains("\"offerId\":\"abc\""))
        assertEquals("30333:host:room", MpCrypto.roomCoordinate("host", "room"))
    }
}
