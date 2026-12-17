package com.infinityedge.game

import com.google.gson.Gson
import com.google.gson.GsonBuilder
import com.google.gson.JsonArray
import com.google.gson.JsonObject
import com.google.gson.JsonParser
import java.math.BigInteger
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.spec.IvParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * Dependency-free Nostr crypto: SHA-256, secp256k1 BIP-340 Schnorr, NIP-19
 * bech32 keys, NIP-04 ECDH/AES-CBC and NIP-01 event serialization. Ported from
 * src/game/nostr/{crypto,event,nip04,bech32}.ts so events created on Android
 * verify byte-for-byte on relays and in the Web client.
 */
object NostrCrypto {
    private val GSON: Gson = GsonBuilder().disableHtmlEscaping().create()
    private val rng = SecureRandom()

    private val FIELD_P = BigInteger("fffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc2f", 16)
    private val CURVE_N = BigInteger("fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141", 16)
    private val GX = BigInteger("79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798", 16)
    private val GY = BigInteger("483ada7726a3c4655da4fbfc0e1108a8fd17b448a68554199c47d08ffb10d4b8", 16)
    private val TWO_256 = BigInteger.ONE.shiftLeft(256)

    private data class JPoint(val x: BigInteger, val y: BigInteger, val z: BigInteger)
    private val INFINITY = JPoint(BigInteger.ZERO, BigInteger.ONE, BigInteger.ZERO)
    private val GENERATOR = JPoint(GX, GY, BigInteger.ONE)

    const val ROOM_BOARD_PUBKEY = "447eeb09c213efaad6016c25452cf2f48ec75d1a514b9a7af7c99977b12698b3"
    const val ROOM_BOARD_NPUB = "npub1g3lwkzwzz0h644spdsj52t8j7j8vwhg6299e57hhexvh0vfxnzesyvxla7"
    const val KIND_ROOM = 30333
    const val KIND_DELETE = 5
    const val KIND_DM = 4
    const val KIND_SIGNAL = 25050
    const val KIND_SCORES = 30078
    const val KIND_NWC_REQUEST = 23194
    const val KIND_NWC_RESPONSE = 23195
    const val SCORES_D = "ie3d-scores"

    // ------------------------------------------------------------------ bytes
    fun sha256(data: ByteArray): ByteArray = MessageDigest.getInstance("SHA-256").digest(data)
    fun sha256Hex(data: ByteArray): String = hexEncode(sha256(data))

    fun hexEncode(data: ByteArray): String {
        val digits = "0123456789abcdef"
        val out = StringBuilder(data.size * 2)
        for (b in data) {
            val v = b.toInt() and 0xff
            out.append(digits[v ushr 4]).append(digits[v and 15])
        }
        return out.toString()
    }

    fun hexDecode(hexIn: String): ByteArray {
        val s = if (hexIn.length % 2 == 1) "0$hexIn" else hexIn
        val out = ByteArray(s.length / 2)
        for (i in out.indices) {
            val hi = Character.digit(s[i * 2], 16)
            val lo = Character.digit(s[i * 2 + 1], 16)
            if (hi < 0 || lo < 0) return ByteArray(0)
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }

    fun bytesToBigInt(bytes: ByteArray): BigInteger = BigInteger(1, bytes)

    fun bigIntToBytes(v: BigInteger, len: Int = 32): ByteArray {
        val out = ByteArray(len)
        val raw = v.mod(BigInteger.ONE.shiftLeft(len * 8)).toByteArray()
        var src = 0
        if (raw.size > len) src = raw.size - len
        val copy = minOf(len, raw.size - src)
        System.arraycopy(raw, src + (raw.size - src - copy), out, len - copy, copy)
        return out
    }

    fun randomBytes(n: Int): ByteArray {
        val out = ByteArray(n)
        rng.nextBytes(out)
        return out
    }

    fun validSecretKey(sk: ByteArray): Boolean {
        if (sk.size != 32) return false
        val d = bytesToBigInt(sk)
        return d > BigInteger.ZERO && d < CURVE_N
    }

    // --------------------------------------------------------------- secp256k1
    private fun jDouble(p: JPoint): JPoint {
        if (p.z.signum() == 0 || p.y.signum() == 0) return INFINITY
        val a = p.x.multiply(p.x).mod(FIELD_P)
        val b = p.y.multiply(p.y).mod(FIELD_P)
        val c = b.multiply(b).mod(FIELD_P)
        var d = p.x.add(b).multiply(p.x.add(b)).subtract(a).subtract(c).mod(FIELD_P)
        d = d.shiftLeft(1).mod(FIELD_P)
        val e = a.multiply(BigInteger.valueOf(3)).mod(FIELD_P)
        val f = e.multiply(e).mod(FIELD_P)
        val x3 = f.subtract(d.shiftLeft(1)).mod(FIELD_P)
        val y3 = e.multiply(d.subtract(x3)).subtract(c.shiftLeft(3)).mod(FIELD_P)
        val z3 = p.y.multiply(p.z).shiftLeft(1).mod(FIELD_P)
        return JPoint(x3, y3, z3)
    }

    private fun jAdd(p: JPoint, q: JPoint): JPoint {
        if (p.z.signum() == 0) return q
        if (q.z.signum() == 0) return p
        val z1z1 = p.z.multiply(p.z).mod(FIELD_P)
        val z2z2 = q.z.multiply(q.z).mod(FIELD_P)
        val u1 = p.x.multiply(z2z2).mod(FIELD_P)
        val u2 = q.x.multiply(z1z1).mod(FIELD_P)
        val s1 = p.y.multiply(q.z).multiply(z2z2).mod(FIELD_P)
        val s2 = q.y.multiply(p.z).multiply(z1z1).mod(FIELD_P)
        if (u1 == u2) {
            return if (s1 != s2) INFINITY else jDouble(p)
        }
        val h = u2.subtract(u1).mod(FIELD_P)
        val h2 = h.shiftLeft(1)
        val i = h2.multiply(h2).mod(FIELD_P)
        val j = h.multiply(i).mod(FIELD_P)
        val r = s2.subtract(s1).shiftLeft(1).mod(FIELD_P)
        val v = u1.multiply(i).mod(FIELD_P)
        val x3 = r.multiply(r).subtract(j).subtract(v.shiftLeft(1)).mod(FIELD_P)
        val y3 = r.multiply(v.subtract(x3)).subtract(s1.multiply(j).shiftLeft(1)).mod(FIELD_P)
        val z3 = p.z.add(q.z).multiply(p.z.add(q.z)).subtract(z1z1).subtract(z2z2).multiply(h).mod(FIELD_P)
        return JPoint(x3, y3, z3)
    }

    private fun jMul(p: JPoint, k: BigInteger): JPoint {
        var result = INFINITY
        var addend = p
        var n = k.mod(CURVE_N)
        while (n.signum() > 0) {
            if (n.testBit(0)) result = jAdd(result, addend)
            addend = jDouble(addend)
            n = n.shiftRight(1)
        }
        return result
    }

    private fun toAffine(p: JPoint): Pair<BigInteger, BigInteger>? {
        if (p.z.signum() == 0) return null
        val zi = p.z.modInverse(FIELD_P)
        val zi2 = zi.multiply(zi).mod(FIELD_P)
        return Pair(p.x.multiply(zi2).mod(FIELD_P), p.y.multiply(zi2).multiply(zi).mod(FIELD_P))
    }

    private fun modPow(base: BigInteger, exp: BigInteger, m: BigInteger): BigInteger {
        var result = BigInteger.ONE
        var b = base.mod(m)
        var e = exp
        while (e.signum() > 0) {
            if (e.testBit(0)) result = result.multiply(b).mod(m)
            b = b.multiply(b).mod(m)
            e = e.shiftRight(1)
        }
        return result
    }

    private fun liftX(x: BigInteger): JPoint? {
        if (x.signum() < 0 || x >= FIELD_P) return null
        val c = x.multiply(x).multiply(x).add(BigInteger.valueOf(7)).mod(FIELD_P)
        val y = modPow(c, FIELD_P.add(BigInteger.ONE).shiftRight(2), FIELD_P)
        if (y.multiply(y).mod(FIELD_P) != c) return null
        return JPoint(x, if (y.testBit(0)) FIELD_P.subtract(y) else y, BigInteger.ONE)
    }

    fun schnorrPubkey(sk: ByteArray): ByteArray {
        val aff = toAffine(jMul(GENERATOR, bytesToBigInt(sk)))
            ?: throw IllegalArgumentException("invalid secret key")
        return bigIntToBytes(aff.first, 32)
    }

    fun ecdhSharedX(sk: ByteArray, peerPubkeyXOnly: ByteArray): ByteArray {
        require(validSecretKey(sk)) { "ecdh: invalid secret key" }
        require(peerPubkeyXOnly.size == 32) { "ecdh: invalid public key" }
        val point = liftX(bytesToBigInt(peerPubkeyXOnly)) ?: throw IllegalArgumentException("ecdh: invalid public key")
        val aff = toAffine(jMul(point, bytesToBigInt(sk))) ?: throw IllegalArgumentException("ecdh: point at infinity")
        return bigIntToBytes(aff.first, 32)
    }

    // ------------------------------------------------------------------ BIP340
    private fun taggedHash(tag: String, vararg msgs: ByteArray): ByteArray {
        val th = sha256(tag.toByteArray(Charsets.UTF_8))
        val out = ByteArray(th.size * 2 + msgs.sumOf { it.size })
        System.arraycopy(th, 0, out, 0, th.size)
        System.arraycopy(th, 0, out, th.size, th.size)
        var pos = th.size * 2
        for (m in msgs) {
            System.arraycopy(m, 0, out, pos, m.size)
            pos += m.size
        }
        return sha256(out)
    }

    fun schnorrSign(msg: ByteArray, sk: ByteArray, aux: ByteArray? = null): ByteArray {
        require(validSecretKey(sk)) { "schnorr: invalid secret key" }
        val d0 = bytesToBigInt(sk)
        val p = toAffine(jMul(GENERATOR, d0))!!
        val d = if (p.second.testBit(0)) CURVE_N.subtract(d0) else d0
        val auxRand = if (aux != null && aux.size == 32) aux else randomBytes(32)
        val dh = bigIntToBytes(d, 32)
        val auxHash = taggedHash("BIP0340/aux", auxRand)
        val t = ByteArray(32) { i -> (dh[i].toInt() xor auxHash[i].toInt()).toByte() }
        val px = bigIntToBytes(p.first, 32)
        val k0 = bytesToBigInt(taggedHash("BIP0340/nonce", t, px, msg)).mod(CURVE_N)
        require(k0.signum() != 0) { "schnorr: nonce is zero" }
        val rPoint = toAffine(jMul(GENERATOR, k0))!!
        val k = if (rPoint.second.testBit(0)) CURVE_N.subtract(k0) else k0
        val rx = bigIntToBytes(rPoint.first, 32)
        val e = bytesToBigInt(taggedHash("BIP0340/challenge", rx, px, msg)).mod(CURVE_N)
        val s = k.add(e.multiply(d)).mod(CURVE_N)
        return rx + bigIntToBytes(s, 32)
    }

    fun schnorrVerify(msg: ByteArray, pubkey: ByteArray, sig: ByteArray): Boolean {
        if (pubkey.size != 32 || sig.size != 64) return false
        val p = liftX(bytesToBigInt(pubkey)) ?: return false
        val r = bytesToBigInt(sig.copyOfRange(0, 32))
        val s = bytesToBigInt(sig.copyOfRange(32, 64))
        if (r >= FIELD_P || s >= CURVE_N) return false
        val e = bytesToBigInt(taggedHash("BIP0340/challenge", sig.copyOfRange(0, 32), pubkey, msg)).mod(CURVE_N)
        val sG = jMul(GENERATOR, s)
        val eP = jMul(p, e)
        val negEP = JPoint(eP.x, eP.y.negate().mod(FIELD_P), eP.z)
        val aff = toAffine(jAdd(sG, negEP)) ?: return false
        if (aff.second.testBit(0)) return false
        return aff.first == r
    }

    // ----------------------------------------------------------------- NIP-19
    private const val CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"
    private val CHARSET_MAP = CHARSET.mapIndexed { i, c -> c to i }.toMap()
    private val GEN = intArrayOf(0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3)

    private fun polymod(values: IntArray): Int {
        var chk = 1
        for (v in values) {
            val top = chk ushr 25
            chk = ((chk and 0x1ffffff) shl 5) xor v
            for (i in 0 until 5) if (((top ushr i) and 1) != 0) chk = chk xor GEN[i]
        }
        return chk
    }

    private fun hrpExpand(hrp: String): IntArray {
        val out = IntArray(hrp.length * 2 + 1)
        var p = 0
        for (c in hrp) out[p++] = c.code ushr 5
        out[p++] = 0
        for (c in hrp) out[p++] = c.code and 31
        return out
    }

    private fun convertBits(data: IntArray, from: Int, to: Int, pad: Boolean): IntArray? {
        var acc = 0
        var bits = 0
        val out = ArrayList<Int>()
        val maxv = (1 shl to) - 1
        for (value in data) {
            if (value < 0 || (value ushr from) != 0) return null
            acc = (acc shl from) or value
            bits += from
            while (bits >= to) {
                bits -= to
                out.add((acc ushr bits) and maxv)
            }
        }
        if (pad) {
            if (bits > 0) out.add((acc shl (to - bits)) and maxv)
        } else if (bits >= from || ((acc shl (to - bits)) and maxv) != 0) {
            return null
        }
        return out.toIntArray()
    }

    private fun bech32Encode(hrp: String, data: IntArray): String {
        val values = data + IntArray(6)
        val mod = polymod(hrpExpand(hrp) + values) xor 1
        val checksum = IntArray(6) { i -> (mod ushr (5 * (5 - i))) and 31 }
        val sb = StringBuilder(hrp).append('1')
        for (v in data + checksum) sb.append(CHARSET[v])
        return sb.toString()
    }

    private fun bech32Decode(input: String): Pair<String, IntArray>? {
        val s = input.lowercase()
        if (s.length < 8 || s.length > 90) return null
        val sep = s.lastIndexOf('1')
        if (sep < 1 || sep + 7 > s.length) return null
        val hrp = s.substring(0, sep)
        val data = IntArray(s.length - sep - 1)
        for (i in data.indices) {
            data[i] = CHARSET_MAP[s[sep + 1 + i]] ?: return null
        }
        if (polymod(hrpExpand(hrp) + data) != 1) return null
        return Pair(hrp, data.copyOfRange(0, data.size - 6))
    }

    private fun encodeEntity(hrp: String, bytes: ByteArray): String {
        val bits = convertBits(IntArray(bytes.size) { (bytes[it].toInt() and 0xff) }, 8, 5, true)
            ?: throw IllegalArgumentException("bech32: encode failed")
        return bech32Encode(hrp, bits)
    }

    private fun decodeEntity(str: String, hrp: String): ByteArray? {
        val dec = bech32Decode(str.trim()) ?: return null
        if (dec.first != hrp) return null
        val bytes = convertBits(dec.second, 5, 8, false) ?: return null
        return ByteArray(bytes.size) { bytes[it].toByte() }
    }

    fun npubEncode(pubkey: ByteArray): String = encodeEntity("npub", pubkey)
    fun nsecEncode(sk: ByteArray): String = encodeEntity("nsec", sk)
    fun npubDecode(input: String): ByteArray? = decodeEntity(input, "npub")?.takeIf { it.size == 32 }
    fun nsecDecode(input: String): ByteArray? = decodeEntity(input, "nsec")?.takeIf { it.size == 32 }

    fun decodeKeyEntity(input: String): Pair<String, ByteArray>? {
        npubDecode(input)?.let { return Pair("npub", it) }
        nsecDecode(input)?.let { return Pair("nsec", it) }
        return null
    }

    fun pubkeyHexFromInput(input: String): String? {
        val s = input.trim()
        if (Regex("^[0-9a-fA-F]{64}$").matches(s)) return s.lowercase()
        npubDecode(s)?.let { return hexEncode(it) }
        return null
    }

    fun shortNpub(hexOrNpub: String): String {
        val hex = pubkeyHexFromInput(hexOrNpub)
        if (hex != null) {
            try {
                val npub = npubEncode(hexDecode(hex))
                return npub.substring(0, 10) + "\u2026" + npub.substring(npub.length - 4)
            } catch (_: Exception) { /* fall through */ }
        }
        return if (hexOrNpub.length > 16) hexOrNpub.substring(0, 12) + "\u2026" + hexOrNpub.substring(hexOrNpub.length - 4) else hexOrNpub
    }

    // ----------------------------------------------------------------- NIP-04
    private fun base64(bytes: ByteArray): String = Base64.getEncoder().encodeToString(bytes)
    private fun unbase64(text: String): ByteArray? = try { Base64.getDecoder().decode(text.trim()) } catch (_: Exception) { null }

    private fun sharedKey(sk: ByteArray, peerPubkeyHex: String): ByteArray {
        val shared = ecdhSharedX(sk, hexDecode(peerPubkeyHex))
        return sha256(shared)
    }

    fun nip04Encrypt(sk: ByteArray, peerPubkeyHex: String, plaintext: String): String {
        val key = sharedKey(sk, peerPubkeyHex)
        val iv = randomBytes(16)
        val cipher = Cipher.getInstance("AES/CBC/PKCS5Padding")
        cipher.init(Cipher.ENCRYPT_MODE, SecretKeySpec(key, "AES"), IvParameterSpec(iv))
        val ct = cipher.doFinal(plaintext.toByteArray(Charsets.UTF_8))
        return base64(ct) + "?iv=" + base64(iv)
    }

    fun nip04Decrypt(sk: ByteArray, peerPubkeyHex: String, payload: String): String? {
        try {
            val sep = payload.indexOf("?iv=")
            if (sep <= 0) return null
            val ct = unbase64(payload.substring(0, sep)) ?: return null
            val iv = unbase64(payload.substring(sep + 4)) ?: return null
            if (iv.size != 16 || ct.isEmpty() || ct.size % 16 != 0) return null
            val key = sharedKey(sk, peerPubkeyHex)
            val cipher = Cipher.getInstance("AES/CBC/PKCS5Padding")
            cipher.init(Cipher.DECRYPT_MODE, SecretKeySpec(key, "AES"), IvParameterSpec(iv))
            return String(cipher.doFinal(ct), Charsets.UTF_8)
        } catch (_: Exception) {
            return null
        }
    }

    // ------------------------------------------------------------ Nostr events
    data class Event(
        val id: String,
        val pubkey: String,
        val created_at: Long,
        val kind: Int,
        val tags: List<List<String>>,
        val content: String,
        val sig: String,
    ) {
        fun tagValue(name: String): String? = tags.firstOrNull { it.isNotEmpty() && it[0] == name }?.getOrNull(1)
        fun tagValues(name: String): List<String> = tags.filter { it.isNotEmpty() && it[0] == name }.mapNotNull { it.getOrNull(1) }
        fun toJson(): JsonObject {
            val o = JsonObject()
            o.addProperty("id", id)
            o.addProperty("pubkey", pubkey)
            o.addProperty("created_at", created_at)
            o.addProperty("kind", kind)
            val ta = JsonArray()
            for (tag in tags) {
                val a = JsonArray()
                for (t in tag) a.add(t)
                ta.add(a)
            }
            o.add("tags", ta)
            o.addProperty("content", content)
            o.addProperty("sig", sig)
            return o
        }

        companion object {
            fun fromJson(o: JsonObject): Event? {
                val id = o.get("id")?.asString ?: return null
                val pubkey = o.get("pubkey")?.asString ?: return null
                val created = o.get("created_at")?.asLong ?: return null
                val kind = o.get("kind")?.asInt ?: return null
                val content = o.get("content")?.asString ?: ""
                val sig = o.get("sig")?.asString ?: return null
                val tags = ArrayList<List<String>>()
                val ta = o.getAsJsonArray("tags")
                if (ta != null) {
                    for (el in ta) {
                        if (!el.isJsonArray) continue
                        val row = ArrayList<String>()
                        for (x in el.asJsonArray) {
                            if (x.isJsonPrimitive) row.add(x.asString)
                        }
                        tags.add(row)
                    }
                }
                return Event(id, pubkey, created, kind, tags, content, sig)
            }

            fun parse(text: String): Event? {
                return try {
                    val el = JsonParser.parseString(text)
                    if (!el.isJsonObject) null else fromJson(el.asJsonObject)
                } catch (_: Exception) { null }
            }
        }
    }

    private fun serializeEventForId(pubkey: String, createdAt: Long, kind: Int, tags: List<List<String>>, content: String): String {
        val arr = JsonArray()
        arr.add(0)
        arr.add(pubkey)
        arr.add(createdAt)
        arr.add(kind)
        val ta = JsonArray()
        for (tag in tags) {
            val a = JsonArray()
            for (t in tag) a.add(t)
            ta.add(a)
        }
        arr.add(ta)
        arr.add(content)
        return GSON.toJson(arr)
    }

    fun eventId(pubkey: String, createdAt: Long, kind: Int, tags: List<List<String>>, content: String): String =
        sha256Hex(serializeEventForId(pubkey, createdAt, kind, tags, content).toByteArray(Charsets.UTF_8))

    fun signEvent(kind: Int, tags: List<List<String>>, content: String, sk: ByteArray, createdAt: Long = 0): Event {
        val ts = if (createdAt > 0) createdAt else System.currentTimeMillis() / 1000
        val pubkey = hexEncode(schnorrPubkey(sk))
        val id = eventId(pubkey, ts, kind, tags, content)
        val sig = hexEncode(schnorrSign(hexDecode(id), sk))
        return Event(id, pubkey, ts, kind, tags, content, sig)
    }

    fun verifyEvent(evt: Event): Boolean {
        return try {
            if (!Regex("^[0-9a-f]{64}$").matches(evt.id)) return false
            if (!Regex("^[0-9a-f]{64}$").matches(evt.pubkey)) return false
            if (!Regex("^[0-9a-f]{128}$").matches(evt.sig)) return false
            if (eventId(evt.pubkey, evt.created_at, evt.kind, evt.tags, evt.content) != evt.id) return false
            schnorrVerify(hexDecode(evt.id), hexDecode(evt.pubkey), hexDecode(evt.sig))
        } catch (_: Exception) { false }
    }

    fun parseEventArray(text: String): Event? {
        return try {
            val el = JsonParser.parseString(text)
            if (!el.isJsonObject) null else Event.fromJson(el.asJsonObject)
        } catch (_: Exception) { null }
    }

    fun jsonEscape(s: String): String = GSON.toJson(s)

    // ------------------------------------------------------------- score merge
    data class ProfileScore(
        val type: String, val save: String, val name: String,
        val points: Int, val timeMs: Long, val score: Int, val control: Boolean, val at: Long,
    )

    fun isBetterRun(a: ProfileScore, b: ProfileScore): Boolean {
        if (a.type == "TT") return a.timeMs < b.timeMs
        val av = if (a.type == "CTF") a.points else a.score
        val bv = if (b.type == "CTF") b.points else b.score
        return av > bv
    }

    fun profileKey(s: ProfileScore): String = "${s.type}:${s.save}:${s.name}"

    fun mergeScores(existing: List<ProfileScore>, incoming: List<ProfileScore>): List<ProfileScore> {
        val map = LinkedHashMap<String, ProfileScore>()
        for (s in existing) map[profileKey(s)] = s
        for (s in incoming) {
            val key = profileKey(s)
            val cur = map[key]
            if (cur == null || isBetterRun(s, cur)) map[key] = s
        }
        return map.values.sortedWith(compareBy({ it.type }, { it.save }, { it.name }))
    }

    fun parseScoreProfile(content: String): List<ProfileScore>? {
        return try {
            val o = JsonParser.parseString(content).asJsonObject
            if (o.get("v")?.asInt != 1) return null
            val arr = o.getAsJsonArray("scores") ?: return null
            val out = ArrayList<ProfileScore>()
            for (el in arr) {
                if (!el.isJsonObject) continue
                val s = el.asJsonObject
                val type = s.get("type")?.takeIf { it.isJsonPrimitive }?.asString ?: continue
                val save = s.get("save")?.takeIf { it.isJsonPrimitive }?.asString ?: continue
                val name = s.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: continue
                out.add(ProfileScore(
                    type = type, save = save, name = name,
                    points = s.get("points")?.takeIf { it.isJsonPrimitive }?.asInt ?: 0,
                    timeMs = s.get("timeMs")?.takeIf { it.isJsonPrimitive }?.asLong ?: 0,
                    score = s.get("score")?.takeIf { it.isJsonPrimitive }?.asInt ?: 0,
                    control = s.get("control")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
                    at = s.get("at")?.takeIf { it.isJsonPrimitive }?.asLong ?: 0,
                ))
            }
            out
        } catch (_: Exception) { null }
    }

    fun scoreProfileJson(scores: List<ProfileScore>, updated: Long = System.currentTimeMillis() / 1000): String {
        val o = JsonObject()
        o.addProperty("v", 1)
        o.addProperty("updated", updated)
        val arr = JsonArray()
        for (s in scores) {
            val so = JsonObject()
            so.addProperty("type", s.type)
            so.addProperty("save", s.save)
            so.addProperty("name", s.name)
            so.addProperty("points", s.points)
            so.addProperty("timeMs", s.timeMs)
            so.addProperty("score", s.score)
            so.addProperty("control", s.control)
            so.addProperty("at", s.at)
            arr.add(so)
        }
        o.add("scores", arr)
        return GSON.toJson(o)
    }
}
