package com.infinityedge.game

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** JVM unit tests for the Kotlin Nostr crypto port (no Android framework). */
class NostrCryptoTest {
    private fun hex(s: String) = NostrCrypto.hexDecode(s)
    private fun bytes(vararg v: Int) = ByteArray(v.size) { v[it].toByte() }

    @Test fun sha256Vectors() {
        assertEquals("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", NostrCrypto.sha256Hex(ByteArray(0)))
        assertEquals("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", NostrCrypto.sha256Hex("abc".toByteArray()))
    }

    @Test fun bip340Vectors() {
        data class Vec(val sk: String?, val pk: String, val aux: String?, val msg: String, val sig: String, val ok: Boolean)
        val vectors = listOf(
            Vec("0000000000000000000000000000000000000000000000000000000000000003",
                "F9308A019258C31049344F85F89D5229B531C845836F99B08601F113BCE036F9",
                "0000000000000000000000000000000000000000000000000000000000000000",
                "0000000000000000000000000000000000000000000000000000000000000000",
                "E907831F80848D1069A5371B402410364BDF1C5F8307B0084C55F1CE2DCA821525F66A4A85EA8B71E482A74F382D2CE5EBEEE8FDB2172F477DF4900D310536C0", true),
            Vec("B7E151628AED2A6ABF7158809CF4F3C762E7160F38B4DA56A784D9045190CFEF",
                "DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
                "0000000000000000000000000000000000000000000000000000000000000001",
                "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
                "6896BD60EEAE296DB48A229FF71DFE071BDE413E6D43F917DC8DCF8C78DE33418906D11AC976ABCCB20B091292BFF4EA897EFCB639EA871CFA95F6DE339E4B0A", true),
            Vec("C90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B14E5C9",
                "DD308AFEC5777E13121FA72B9CC1B7CC0139715309B086C960E18FD969774EB8",
                "C87AA53824B4D7AE2EB035A2B5BBBCCC080E76CDC6D1692C4B0B62D798E6D906",
                "7E2D58D8B3BCDF1ABADEC7829054F90DDA9805AAB56C77333024B9D0A508B75C",
                "5831AAEED7B44BB74E5EAB94BA9D4294C49BCF2A60728D8B4C200F50DD313C1BAB745879A5AD954A72C45A91C3A51D3C7ADEA98D82F8481E0E1E03674A6F3FB7", true),
            Vec("0340034003400340034003400340034003400340034003400340034003400340",
                "778CAA53B4393AC467774D09497A87224BF9FAB6F6E68B23086497324D6FD117",
                "0000000000000000000000000000000000000000000000000000000000000000", "",
                "71535DB165ECD9FBBC046E5FFAEA61186BB6AD436732FCCC25291A55895464CF6069CE26BF03466228F19A3A62DB8A649F2D560FAC652827D1AF0574E427AB63", true),
            Vec(null, "DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659", null,
                "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
                "FFF97BD5755EEEA420453A14355235D382F6472F8568A18B2F057A14602975563CC27944640AC607CD107AE10923D9EF7A73C643E166BE5EBEAFA34B1AC553E2", false),
        )
        for (v in vectors) {
            val pk = hex(v.pk)
            val assertMsg = "pk=${v.pk.take(8)}"
            val sig = hex(v.sig)
            val msg = hex(v.msg)
            assertEquals(assertMsg, v.ok, NostrCrypto.schnorrVerify(msg, pk, sig))
            if (v.sk != null) {
                val sk = hex(v.sk)
                assertEquals(assertMsg, v.pk, NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(sk)).uppercase())
                if (v.ok) {
                    val aux = hex(v.aux ?: "")
                    assertEquals(assertMsg, v.sig, NostrCrypto.hexEncode(NostrCrypto.schnorrSign(msg, sk, aux)).uppercase())
                }
            }
        }
    }

    @Test fun bech32Nip19() {
        val sk = "dc9f5ce0e583107ffe1a4d44b9a7f60e864a96242b546dbd861b529149c34161"
        val pk = "55ddfb721da817d43c8ed9eb6f4bde8ee6ec18b86852bdb1e0a495b3ef6440e2"
        val npub = "npub12hwlkusa4qtag0ywm84k7j773mnwcx9cdpftmv0q5j2m8mmygr3qqnzvxq"
        val nsec = "nsec1mj04ec89svg8lls6f4ztnflkp6ry493y9d2xm0vxrdffzjwrg9ssff5a7p"
        assertEquals(npub, NostrCrypto.npubEncode(hex(pk)))
        assertEquals(nsec, NostrCrypto.nsecEncode(hex(sk)))
        assertEquals(sk, NostrCrypto.hexEncode(NostrCrypto.nsecDecode(nsec)!!))
        assertEquals(pk, NostrCrypto.hexEncode(NostrCrypto.npubDecode(npub)!!))
        assertNull(NostrCrypto.npubDecode("npub1notvalid"))
    }

    @Test fun eventSigningAndVerification() {
        val sk = hex("dc9f5ce0e583107ffe1a4d44b9a7f60e864a96242b546dbd861b529149c34161")
        val evt = NostrCrypto.signEvent(
            kind = NostrCrypto.KIND_ROOM,
            tags = listOf(
                listOf("d", "0123456789abcdef01234567"),
                listOf("t", "ie3d-mp-room"),
                listOf("t", "CTF"),
                listOf("expiration", "1700001800"),
            ),
            content = "{\"v\":1,\"game\":\"ctf-easy\",\"type\":\"CTF\",\"title\":\"Capture the Flag - Easy\",\"host\":\"Pilot\",\"players\":2,\"max\":8,\"ice\":[\"stun:stun.l.google.com:19302\"],\"created\":1700000000}",
            sk = sk,
            createdAt = 1700000000,
        )
        assertEquals("55ddfb721da817d43c8ed9eb6f4bde8ee6ec18b86852bdb1e0a495b3ef6440e2", evt.pubkey)
        assertEquals("19313491d83de045684d785395ee4420b98d95e16530bd6382b9833b37bca114", evt.id)
        assertTrue(NostrCrypto.verifyEvent(evt))
        assertFalse(NostrCrypto.verifyEvent(evt.copy(content = evt.content + " ")))
        val parsed = NostrCrypto.Event.parse(evt.toJson().toString())
        assertNotNull(parsed)
        assertTrue(NostrCrypto.verifyEvent(parsed!!))
    }

    @Test fun nip04RoundTripAndReject() {
        val aliceSk = hex("dc9f5ce0e583107ffe1a4d44b9a7f60e864a96242b546dbd861b529149c34161")
        val bobSk = hex("01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3da")
        val alicePub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(aliceSk))
        val bobPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(bobSk))
        val payload = NostrCrypto.nip04Encrypt(aliceSk, bobPub, "hello from Android")
        assertEquals("hello from Android", NostrCrypto.nip04Decrypt(bobSk, alicePub, payload))
        assertNull(NostrCrypto.nip04Decrypt(bobSk, alicePub, "bad"))
        assertNull(NostrCrypto.nip04Decrypt(bobSk, alicePub, "AAAA?iv=AAAA"))
    }

    @Test fun scoreMergeKeepsBestRun() {
        val a = NostrCrypto.ProfileScore("TT", "save", "A", 0, 42000, 0, true, 1)
        val b = NostrCrypto.ProfileScore("TT", "save", "A", 0, 39000, 0, true, 2)
        val c = NostrCrypto.ProfileScore("CTF", "save", "A", 5, 0, 0, true, 3)
        val merged = NostrCrypto.mergeScores(listOf(a, c), listOf(b))
        assertEquals(2, merged.size)
        assertEquals(39000L, merged.first { it.type == "TT" }.timeMs)
    }
}
