package com.infinityedge.game

import android.content.Context
import com.google.gson.JsonArray
import com.google.gson.JsonObject
import com.google.gson.JsonParser
import java.security.KeyFactory
import java.security.KeyPairGenerator
import java.security.spec.ECGenParameterSpec
import java.security.spec.X509EncodedKeySpec
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import javax.crypto.SecretKey

/** One public Nostr room as listed by the lobby (full content, kept for joining). */
data class MpRoomInfo(
    val id: String,
    val hostPubkey: String,
    val host: String,
    val game: String,
    val type: String,
    val title: String,
    val players: Int,
    val maxPlayers: Int,
    val created: Long,
    val updated: Long,
    val ice: List<String>,
    val certKey: String,
    val certCreated: Long,
    val certExpires: Long,
    val certSig: String,
    val srv: Boolean,
    val protectedRoom: Boolean,
    val salt: String,
    val sid: String,
    val eventId: String,
    val raw: NostrCrypto.Event?,
) {
    val key: String get() = "$hostPubkey:$id"
    val hasCert: Boolean get() = certKey.isNotEmpty()
}

data class MpPlayer(
    val name: String,
    val pubkey: String,
    val team: String,
    val mic: Boolean,
    val host: Boolean,
    val betAccepted: Boolean,
    val lud16: String,
)
data class MpBot(val name: String, val team: String, val ai: String)
data class MpChatLine(val from: String, val text: String, val at: Long, val system: Boolean)
data class HostGuestFrame(val from: String, val data: ByteArray)

/**
 * Native multiplayer rooms over Nostr + WebRTC (libdatachannel via
 * WebRtcNative). Host-offered browser rooms and dedicated-server rooms share
 * the same signalling/certificate/password/authentication flow as
 * src/game/mp/manager.ts; waiting-room state, chat, voice and bets are ported
 * here, while game-channel frames are forwarded to EngineHost's net queue.
 */
class MpClient(
    private val poolProvider: () -> RelayPool?,
    private val secretKeyProvider: () -> ByteArray,
    private val pubkeyProvider: () -> String,
    private val nameProvider: () -> String,
    private val lud16Provider: () -> String,
    private val enqueueNetFrame: (ByteArray) -> Unit,
    private val voice: VoiceChat,
    private val log: (String) -> Unit = {},
    private val payBetWinners: (List<Pair<String, String>>, Int, (String?) -> Unit) -> Unit =
        { _, _, done -> done("wallet unavailable") },
) {
    companion object {
        private const val KIND_OFFER = 1
        private const val KIND_SIGNAL = 25050
        private const val MP_PROTOCOL = 1
        private const val DEFAULT_ICE = "stun:stun.l.google.com:19302"
        private const val JOIN_TIMEOUT_MS = 30_000L
        private const val OFFER_ANSWER_TIMEOUT_MS = 8_000L
        private const val SIGNAL_SKEW_SEC = 120L
        private const val NUDGE_MS = 5_000L
        private const val KIND_DELETE = 5
        private const val ROOM_TTL_SEC = 30 * 60
        private const val HEARTBEAT_MS = 4 * 60 * 1000L
        private val BET_AMOUNTS = intArrayOf(0, 50, 100, 200)
    }

    private class HostSlot(var peerId: Long, var offerId: String) {
        var offerEventId: String = ""
        var guestPubkey: String = ""
        var name: String = ""
        var team: String = ""
        var mic: Boolean = false
        var betAccepted: Boolean = false
        var lud16: String = ""
        var authed: Boolean = false
        var channelOpen: Boolean = false
        var remoteSet: Boolean = false
        var offerPublished: Boolean = false
        /** Mid-match link drop: keep the slot/ship for reconnect. */
        var suspended: Boolean = false
        var reconnecting: Boolean = false
        val localCandidates = ArrayList<JsonObject>()
        val pendingRemoteCandidates = ArrayList<Pair<String, String>>()
        val pendingMessages = ArrayList<ByteArray>()
    }

    private val executor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "ie-mp").also { it.isDaemon = true }
    }
    private val scheduler: ScheduledExecutorService = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "ie-mp-timer").also { it.isDaemon = true }
    }
    private val publisher = Executors.newSingleThreadExecutor { r ->
        Thread(r, "ie-mp-pub").also { it.isDaemon = true }
    }
    private val stateLock = Any()

    // Public snapshot state (read by GameServices.statusJson).
    @Volatile private var sessionActive = false
    @Volatile private var phaseValue = "idle"  // idle|connecting|waiting|playing|error
    @Volatile private var statusValue = ""
    @Volatile private var errorValue = ""
    @Volatile private var connectedValue = false
    @Volatile private var startCounterValue = 0
    @Volatile private var pausedValue = false
    @Volatile private var pausedByValue = ""
    @Volatile private var micOnValue = false
    @Volatile private var srvValue = false
    @Volatile private var roomLevelValue = ""
    @Volatile private var roomTitleValue = ""
    @Volatile private var roomProtectedValue = false
    @Volatile private var roomMaxValue = 8
    @Volatile private var meIndexValue = 0
    @Volatile private var betAmountValue = 0
    @Volatile private var betAcceptedValue = false
    @Volatile private var betErrorValue = ""
    @Volatile private var isHostValue = false
    @Volatile private var lastSettlementJson: String = ""
    private var teamsValue: List<String> = emptyList()
    private var playersValue: List<MpPlayer> = emptyList()
    private var botsValue: List<MpBot> = emptyList()
    private var chatValue: List<MpChatLine> = emptyList()

    // Session state (executor thread only, except the volatile generation).
    @Volatile private var generation = 0
    @Volatile private var room: MpRoomInfo? = null
    private var peerId = 0L
    private var key: SecretKey? = null
    private var certSpki: String = ""
    private var signalSubId = ""
    private var pollTask: ScheduledFuture<*>? = null
    private var nudgeTask: ScheduledFuture<*>? = null
    private var joinTimeoutTask: ScheduledFuture<*>? = null
    private var answerTimeoutTask: ScheduledFuture<*>? = null
    private var authTask: ScheduledFuture<*>? = null
    private var flushTask: ScheduledFuture<*>? = null
    private var offerId: String = ""
    private var offerAnswering = false
    private var offerAnswered = false
    private var remoteOfferSet = false
    private var answerSent = false
    private var lastOffer: JsonObject? = null
    private val triedOffers = HashSet<String>()
    private val pendingRemoteCandidates = ArrayList<Pair<String, String>>()
    private val localCandidates = ArrayList<JsonObject>()
    private val seenEventIds = LinkedHashSet<String>()
    private var channelOpen = false
    private var authenticated = false
    private var authNonce = ""
    private var localAnswerSdp: String = ""
    private var serverFlow = false
    private var offerSent = false
    private var pendingStart = false
    private var lastOfferCheckMs = 0L

    // Host session state (executor thread only).
    @Volatile private var hostMode = false
    private var hostCertPrivateKey: ByteArray? = null
    private var hostSid: String = ""
    private var hostSessionStarted: Long = 0L
    private var hostIceCsv: String = DEFAULT_ICE
    private var hostCertKey: String = ""
    private var hostCertCreated: Long = 0L
    private var hostCertExpires: Long = 0L
    private var hostCertSig: String = ""
    private var hostSalt: String = ""
    private var hostCreated: Long = 0L
    private var hostType: String = "CTF"
    private var hostName: String = ""
    private var hostMaxPlayers: Int = 4
    private var hostTeamValue: String = "team1"
    private var hostHeartTask: ScheduledFuture<*>? = null
    private var hostPublishOfferCount: Int = 0
    private val hostOffers = LinkedHashMap<String, HostSlot>()
    private val hostGuests = LinkedHashMap<String, HostSlot>()
    private val hostByPeer = HashMap<Long, HostSlot>()
    private val hostGuestFrames = ConcurrentLinkedQueue<HostGuestFrame>()
    private val hostEvents = ConcurrentLinkedQueue<String>()
    @Volatile private var lastPassword: String = ""
    @Volatile private var reconnectPending = false
    @Volatile private var guestLinkLost = false

    // ------------------------------------------------------------------ state
    fun isActive(): Boolean = sessionActive

    fun appendStatus(o: JsonObject) {
        val teams: List<String>
        val players: List<MpPlayer>
        val bots: List<MpBot>
        val chat: List<MpChatLine>
        synchronized(stateLock) {
            teams = teamsValue
            players = playersValue
            bots = botsValue
            chat = chatValue
        }
        val active = sessionActive
        o.addProperty("mpActive", active)
        o.addProperty("mpPhase", phaseValue)
        o.addProperty("mpConnected", connectedValue)
        o.addProperty("mpStatus", statusValue)
        o.addProperty("mpError", errorValue)
        o.addProperty("mpStartCounter", startCounterValue)
        o.addProperty("mpPaused", pausedValue)
        o.addProperty("mpPausedBy", pausedByValue)
        o.addProperty("mpIsHost", isHostValue)
        o.addProperty("mpMicOn", micOnValue)
        o.addProperty("mpMicLevel", voice.level())
        o.addProperty("mpSrv", srvValue)
        if (!active && phaseValue == "idle") return
        val r = JsonObject()
        r.addProperty("id", room?.id ?: "")
        r.addProperty("hostPubkey", room?.hostPubkey ?: "")
        r.addProperty("host", room?.host ?: "")
        r.addProperty("level", roomLevelValue)
        r.addProperty("title", roomTitleValue)
        r.addProperty("protected", roomProtectedValue)
        r.addProperty("maxPlayers", roomMaxValue)
        r.addProperty("meIndex", meIndexValue)
        r.addProperty("phase", phaseValue)
        r.addProperty("betAmount", betAmountValue)
        r.addProperty("betAccepted", betAcceptedValue)
        r.addProperty("betError", betErrorValue)
        r.addProperty("settlement", lastSettlementJson)
        val ta = JsonArray(); for (t in teams) ta.add(t); r.add("teams", ta)
        val pa = JsonArray()
        for (p in players) {
            pa.add(JsonObject().apply {
                addProperty("name", p.name); addProperty("pubkey", p.pubkey)
                addProperty("team", p.team); addProperty("mic", p.mic)
                addProperty("host", p.host); addProperty("betAccepted", p.betAccepted)
                addProperty("lud16", p.lud16)
            })
        }
        r.add("players", pa)
        val ba = JsonArray()
        for (b in bots) {
            ba.add(JsonObject().apply {
                addProperty("name", b.name); addProperty("team", b.team); addProperty("ai", b.ai)
            })
        }
        r.add("bots", ba)
        val ca = JsonArray()
        for (c in chat) {
            ca.add(JsonObject().apply {
                addProperty("from", c.from); addProperty("text", c.text)
                addProperty("system", c.system); addProperty("at", c.at)
            })
        }
        r.add("chat", ca)
        o.add("mpRoom", r)
    }

    private fun setStatus(text: String) { statusValue = text }
    private fun setError(text: String) {
        errorValue = text
        log("mp error: $text")
    }

    private fun clearRoomState() {
        synchronized(stateLock) {
            teamsValue = emptyList()
            playersValue = emptyList()
            botsValue = emptyList()
            chatValue = emptyList()
        }
        roomLevelValue = ""
        roomTitleValue = ""
        roomProtectedValue = false
        roomMaxValue = 8
        meIndexValue = 0
        betAmountValue = 0
        betAcceptedValue = false
        betErrorValue = ""
        pausedValue = false
        pausedByValue = ""
        lastSettlementJson = ""
        startCounterValue = 0
    }

    private fun cancelTasks() {
        pollTask?.cancel(false); pollTask = null
        nudgeTask?.cancel(false); nudgeTask = null
        joinTimeoutTask?.cancel(false); joinTimeoutTask = null
        answerTimeoutTask?.cancel(false); answerTimeoutTask = null
        authTask?.cancel(false); authTask = null
        flushTask?.cancel(false); flushTask = null
    }

    // ---------------------------------------------------------------- join
    fun join(target: MpRoomInfo, password: String) {
        lastPassword = password
        reconnectPending = false
        guestLinkLost = false
        sessionActive = true
        phaseValue = "connecting"
        statusValue = "connecting to ${target.host}\u2026"
        errorValue = ""
        connectedValue = false
        srvValue = target.srv
        isHostValue = false
        micOnValue = false
        voice.disable(); voice.clear()
        clearRoomState()
        room = target
        roomLevelValue = target.game
        roomTitleValue = target.title
        roomProtectedValue = target.protectedRoom
        roomMaxValue = target.maxPlayers
        val g = ++generation
        executor.execute { joinBlocking(g, target, password) }
    }

    private fun joinBlocking(g: Int, target: MpRoomInfo, password: String) {
        if (g != generation) return
        lastPassword = password
        try {
            stopTransport(sendBye = false)
            room = target
            val raw = target.raw ?: run { fail(g, "room event unavailable"); return }
            if (!NostrCrypto.verifyEvent(raw)) { fail(g, "room event failed verification"); return }
            if (target.hasCert) {
                if (!MpCrypto.verifyHostCert(target.id, target.hostPubkey, target.certKey,
                        target.certCreated, target.certExpires, target.certSig)) {
                    fail(g, "room certificate does not verify"); return
                }
                try {
                    val spki = MpCrypto.unb64(target.certKey) ?: throw IllegalArgumentException("bad base64")
                    KeyFactory.getInstance("EC").generatePublic(X509EncodedKeySpec(spki))
                } catch (_: Exception) {
                    fail(g, "room certificate key is invalid"); return
                }
                certSpki = target.certKey
            } else certSpki = ""
            key = null
            if (target.protectedRoom) {
                if (password.isEmpty()) { fail(g, "this room is password protected"); return }
                if (target.salt.isEmpty()) { fail(g, "protected room is missing its salt"); return }
                key = MpCrypto.deriveKey(password, target.salt)
            }
            val pool = poolProvider() ?: run { fail(g, "no relay"); return }
            // Make sure relays are up (bounded wait on this worker thread).
            pool.waitOpen(4000)
            val peer = WebRtcNative.nativeCreatePeer(
                (if (target.ice.isNotEmpty()) target.ice else listOf(DEFAULT_ICE)).joinToString(","))
            if (peer == 0L) { fail(g, "WebRTC peer creation failed"); return }
            peerId = peer
            serverFlow = target.srv
            offerId = ""; offerAnswering = false; offerAnswered = false
            remoteOfferSet = false; answerSent = false; offerSent = false
            lastOffer = null; triedOffers.clear()
            pendingRemoteCandidates.clear(); localCandidates.clear()
            channelOpen = false; authenticated = false; authNonce = ""
            localAnswerSdp = ""; pendingStart = false
            phaseValue = "connecting"
            setStatus(if (serverFlow) "starting WebRTC session\u2026" else "waiting for ${target.host}\u2019s offer\u2026")
            signalSubId = "mp-sig-guest-${g}"
            val signalFilter = JsonObject().apply {
                add("kinds", JsonArray().apply { add(KIND_SIGNAL) })
                add("#d", JsonArray().apply { add(target.id) })
                add("#p", JsonArray().apply { add(pubkeyProvider()) })
            }
            val filters = if (serverFlow) listOf(signalFilter) else listOf(
                JsonObject().apply {
                    add("kinds", JsonArray().apply { add(KIND_OFFER) })
                    add("#a", JsonArray().apply { add(MpCrypto.roomCoordinate(target.hostPubkey, target.id)) })
                },
                signalFilter,
            )
            pool.subscribe(signalSubId, filters, { evt, _ ->
                executor.execute { handleSignalEvent(g, evt) }
            })
            if (serverFlow) {
                // Dedicated server rooms keep the guest-offer flow the shared
                // C++ server implements: create the "game" channel locally and
                // wait for its offer (fired via native localDescription).
                if (!WebRtcNative.nativeCreateDataChannel(peerId, "game")) {
                    fail(g, "could not create the WebRTC data channel"); return
                }
            } else {
                sendGuestJoin(g)
                nudgeTask = scheduler.scheduleAtFixedRate({
                    executor.execute { if (g == generation && !offerAnswered && !authenticated) sendGuestJoin(g) }
                }, NUDGE_MS, NUDGE_MS, TimeUnit.MILLISECONDS)
            }
            joinTimeoutTask = scheduler.schedule({
                executor.execute { if (g == generation && !authenticated) fail(g, "${target.host} did not answer") }
            }, JOIN_TIMEOUT_MS, TimeUnit.MILLISECONDS)
            pollTask = scheduler.scheduleAtFixedRate({
                executor.execute { drainWebRtcEvents(g) }
            }, 20, 20, TimeUnit.MILLISECONDS)
        } catch (e: Exception) {
            fail(g, e.message?.take(200) ?: "join failed")
        }
    }

    private fun fail(g: Int, message: String) {
        if (g != generation) return
        setError(message)
        phaseValue = "error"
        setStatus("")
        connectedValue = false
        stopTransport(sendBye = false, keepState = true)
        voice.disable(); voice.clear()
        generation++
    }

    private fun stopTransport(sendBye: Boolean, keepState: Boolean = false) {
        if (sendBye) sendByeSignal()
        cancelTasks()
        val pool = poolProvider()
        if (signalSubId.isNotEmpty()) {
            pool?.unsubscribe(signalSubId)
            signalSubId = ""
        }
        if (peerId != 0L) {
            WebRtcNative.nativeClosePeer(peerId)
            peerId = 0L
        }
        for (slot in hostByPeer.values) {
            try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
        }
        hostByPeer.clear()
        hostOffers.clear()
        hostGuests.clear()
        hostEvents.clear()
        hostHeartTask?.cancel(false); hostHeartTask = null
        hostPublishOfferCount = 0
        channelOpen = false
        authenticated = false
        offerAnswering = false
        offerAnswered = false
        remoteOfferSet = false
        answerSent = false
        pendingRemoteCandidates.clear()
        localCandidates.clear()
        voice.disable(); voice.clear()
    }

    fun leave() {
        val g = ++generation
        executor.execute {
            if (g != generation) return@execute
            val wasActive = sessionActive
            val wasHost = hostMode
            if (wasHost) publishHostDeletion()
            stopTransport(sendBye = wasActive && !wasHost)
            if (wasActive) voice.disable(); voice.clear()
            hostGuestFrames.clear()
            hostEvents.clear()
            guestLinkLost = false
            reconnectPending = false
            hostMode = false
            hostCertPrivateKey = null
            hostSid = ""
            clearRoomState()
            sessionActive = false
            phaseValue = "idle"
            statusValue = ""
            errorValue = ""
            connectedValue = false
            srvValue = false
            isHostValue = false
            micOnValue = false
            room = null
            log("mp left")
        }
    }

    private fun publishAsync(evt: NostrCrypto.Event) {
        val pool = poolProvider() ?: return
        publisher.execute { try { pool.publish(evt) } catch (_: Exception) { } }
    }

    private fun sendByeSignal() {
        val r = room ?: return
        try {
            val body = JsonObject().apply {
                addProperty("kind", "bye")
            }
            val msg = buildSignalMessage(r.id, r.hostPubkey, body, r.sid)
            val evt = NostrCrypto.signEvent(KIND_SIGNAL,
                listOf(listOf("d", r.id), listOf("p", r.hostPubkey)), msg.toString(), secretKeyProvider())
            publishAsync(evt)
        } catch (_: Exception) { }
    }

    // --------------------------------------------------------------- signals
    private fun buildSignalMessage(roomId: String, to: String, body: JsonObject, sid: String): JsonObject {
        val o = JsonObject()
        o.addProperty("v", MP_PROTOCOL)
        o.addProperty("room", roomId)
        o.addProperty("to", to)
        if (sid.isNotEmpty()) o.addProperty("sid", sid)
        for ((k, v) in body.entrySet()) {
            if (k == "v" || k == "room" || k == "to" || k == "sid") continue
            o.add(k, v)
        }
        return o
    }

    private fun sendGuestJoin(g: Int) {
        if (g != generation) return
        val r = room ?: return
        val pool = poolProvider() ?: return
        try {
            val body = MpCrypto.sealSignal(key, JsonObject().apply {
                addProperty("kind", "join")
                addProperty("name", nameProvider())
            })
            val msg = buildSignalMessage(r.id, r.hostPubkey, body, r.sid)
            val evt = NostrCrypto.signEvent(KIND_SIGNAL,
                listOf(listOf("d", r.id), listOf("p", r.hostPubkey)), msg.toString(), secretKeyProvider())
            publishAsync(evt)
        } catch (e: Exception) { log("sendGuestJoin: ${e.message}") }
    }

    private fun sendSignalDm(g: Int, to: String, roomId: String, sid: String, body: JsonObject) {
        if (g != generation) return
        if (poolProvider() == null) return
        try {
            val msg = buildSignalMessage(roomId, to, body, sid)
            val plain = msg.toString()
            val content = NostrCrypto.nip04Encrypt(secretKeyProvider(), to, plain)
            val evt = NostrCrypto.signEvent(NostrCrypto.KIND_DM, listOf(listOf("p", to)), content, secretKeyProvider())
            publishAsync(evt)
        } catch (e: Exception) { log("sendSignalDm: ${e.message}") }
    }

    private fun handleSignalEvent(g: Int, evt: NostrCrypto.Event) {
        if (g != generation) return
        if (!NostrCrypto.verifyEvent(evt)) return
        val r = room ?: return
        if (hostMode) {
            if (!seenEvent(evt.id)) return
            handleHostSignalEvent(g, evt, r)
            return
        }
        if (evt.pubkey != r.hostPubkey) return
        if (evt.kind == KIND_OFFER) {
            // Host offers are idempotent advertisements for one free slot. Do
            // not add them to the global seen-event set: on a mid-match
            // reconnect the subscription re-delivers the still-open offers,
            // and treating them as already seen stalled the reconnect until
            // the host happened to publish a new slot. Dedupe by offerId.
            if (serverFlow) return
            val coord = MpCrypto.roomCoordinate(r.hostPubkey, r.id)
            if (evt.tagValue("a") != coord) return
            val msg = try { JsonParser.parseString(evt.content).asJsonObject } catch (_: Exception) { return }
            if (msg.get("v")?.takeIf { it.isJsonPrimitive }?.asInt != MP_PROTOCOL) return
            if (msg.get("room")?.takeIf { it.isJsonPrimitive }?.asString != r.id) return
            val to = msg.get("to")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (to.isNotEmpty()) return
            if (msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString != "offer") return
            val sid = msg.get("sid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (sid.isNotEmpty() && r.sid.isNotEmpty() && sid != r.sid) return
            lastOffer = msg
            if (offerAnswered || offerAnswering) return
            val oid = msg.get("offerId")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (oid.isNotEmpty() && triedOffers.contains(oid)) return
            tryAnswerOffer(g, msg)
            return
        }
        if (!seenEvent(evt.id)) return
        if (evt.kind != KIND_SIGNAL) return
        val msg = try { JsonParser.parseString(evt.content).asJsonObject } catch (_: Exception) { return }
        if (msg.get("v")?.takeIf { it.isJsonPrimitive }?.asInt != MP_PROTOCOL) return
        if (msg.get("room")?.takeIf { it.isJsonPrimitive }?.asString != r.id) return
        if (msg.get("to")?.takeIf { it.isJsonPrimitive }?.asString != pubkeyProvider()) return
        if (evt.tagValue("d") != r.id) return
        val sid = msg.get("sid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        if (sid.isNotEmpty() && r.sid.isNotEmpty() && sid != r.sid) return
        val kind = msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        if (kind == "ice") applyHostIce(g, r, msg)
        else if (kind == "bye") fail(g, "the host closed the room")
        else if (kind == "answer" && serverFlow) onServerAnswer(g, r, msg)
    }

    /** Called from GameServices.handleDmLive; returns true when it was an MP signal. */
    fun onDm(eventId: String, from: String, plaintext: String): Boolean {
        val r = room
        if (!sessionActive || r == null) return false
        if (hostMode) {
            if (from == r.hostPubkey) return false
            val msg = try { JsonParser.parseString(plaintext).asJsonObject } catch (_: Exception) { return false }
            if (msg.get("v")?.takeIf { it.isJsonPrimitive }?.asInt != MP_PROTOCOL) return false
            if (msg.get("room")?.takeIf { it.isJsonPrimitive }?.asString != r.id) return false
            if (msg.get("to")?.takeIf { it.isJsonPrimitive }?.asString != pubkeyProvider()) return false
            val kind = msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString ?: return false
            if (kind != "answer" && kind != "ice" && kind != "bye") return false
            val g = generation
            executor.execute {
                if (g != generation) return@execute
                if (!seenEvent(eventId)) return@execute
                handleHostDmSignal(g, from, msg)
            }
            return true
        }
        if (from != r.hostPubkey) return false
        val msg = try { JsonParser.parseString(plaintext).asJsonObject } catch (_: Exception) { return false }
        if (msg.get("v")?.takeIf { it.isJsonPrimitive }?.asInt != MP_PROTOCOL) return false
        if (msg.get("room")?.takeIf { it.isJsonPrimitive }?.asString != r.id) return false
        if (msg.get("to")?.takeIf { it.isJsonPrimitive }?.asString != pubkeyProvider()) return false
        val kind = msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString ?: return false
        if (kind != "answer" && kind != "ice" && kind != "bye") return false
        val g = generation
        executor.execute {
            if (g != generation) return@execute
            if (!seenEvent(eventId)) return@execute
            val cur = room ?: return@execute
            if (kind == "bye") { fail(g, "the host closed the room"); return@execute }
            if (kind == "ice") applyHostIce(g, cur, msg)
        }
        return true
    }

    private fun onServerAnswer(g: Int, r: MpRoomInfo, msg: JsonObject) {
        if (g != generation || remoteOfferSet) return
        val sdp = msg.get("sdp")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        if (r.hasCert) {
            val sig = msg.get("sig")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (!MpCrypto.verifyAnswer(certSpki, r.id, r.hostPubkey, r.hostPubkey,
                    pubkeyProvider(), sdp, sig)) {
                log("mp: server answer failed certificate verification")
                return
            }
        }
        if (!WebRtcNative.nativeSetRemoteDescription(peerId, "answer", sdp)) return
        remoteOfferSet = true
        for ((cand, mid) in pendingRemoteCandidates) {
            WebRtcNative.nativeAddRemoteCandidate(peerId, cand, mid)
        }
        pendingRemoteCandidates.clear()
        setStatus("connecting WebRTC\u2026")
    }

    private fun applyHostIce(g: Int, r: MpRoomInfo, msg: JsonObject) {
        val body = MpCrypto.openSignal(key, msg) ?: return
        val cands = body.getAsJsonArray("candidates") ?: return
        for (el in cands) {
            if (!el.isJsonObject) continue
            val o = el.asJsonObject
            val cand = o.get("candidate")?.takeIf { it.isJsonPrimitive }?.asString ?: continue
            val mid = o.get("sdpMid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (remoteOfferSet) {
                WebRtcNative.nativeAddRemoteCandidate(peerId, cand, mid)
            } else {
                pendingRemoteCandidates.add(Pair(cand, mid))
            }
        }
    }

    private fun tryAnswerOffer(g: Int, msg: JsonObject) {
        if (g != generation) return
        val r = room ?: return
        val body = MpCrypto.openSignal(key, msg)
        if (body == null) {
            if (r.protectedRoom) fail(g, "wrong room password")
            return
        }
        val sdp = body.get("sdp")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        if (r.hasCert) {
            val sig = body.get("sig")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (!MpCrypto.verifyAnswer(certSpki, r.id, r.hostPubkey, r.hostPubkey, "", sdp, sig)) {
                log("mp: host offer failed certificate verification")
                return
            }
        }
        offerAnswering = true
        val oid = msg.get("offerId")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        if (oid.isNotEmpty()) triedOffers.add(oid)
        offerId = oid
        if (!WebRtcNative.nativeSetRemoteDescription(peerId, "offer", sdp)) {
            offerAnswering = false
            return
        }
        remoteOfferSet = true
        for ((cand, mid) in pendingRemoteCandidates) {
            WebRtcNative.nativeAddRemoteCandidate(peerId, cand, mid)
        }
        pendingRemoteCandidates.clear()
    }

    private fun flushLocalCandidates(g: Int) {
        if (g != generation) return
        flushTask = null
        if (localCandidates.isEmpty()) return
        val r = room ?: return
        if (serverFlow) {
            if (!offerSent) return
            val cands = JsonArray()
            for (c in localCandidates) cands.add(c)
            localCandidates.clear()
            publishSignal(g, JsonObject().apply {
                addProperty("kind", "ice")
                add("candidates", cands)
            }, sid = "")
            return
        }
        if (!answerSent) return
        val cands = JsonArray()
        for (c in localCandidates) cands.add(c)
        localCandidates.clear()
        val body = MpCrypto.sealSignal(key, JsonObject().apply {
            addProperty("kind", "ice")
            addProperty("offerId", offerId)
            add("candidates", cands)
        })
        sendSignalDm(g, r.hostPubkey, r.id, r.sid, body)
    }

    private fun publishSignal(g: Int, body: JsonObject, sid: String) {
        if (g != generation) return
        val r = room ?: return
        if (poolProvider() == null) return
        try {
            val msg = buildSignalMessage(r.id, r.hostPubkey, body, sid)
            val evt = NostrCrypto.signEvent(KIND_SIGNAL,
                listOf(listOf("d", r.id), listOf("p", r.hostPubkey)), msg.toString(), secretKeyProvider())
            publishAsync(evt)
        } catch (e: Exception) { log("publishSignal: ${e.message}") }
    }

    private fun scheduleCandidateFlush(g: Int, delayMs: Long = 250) {
        if (g != generation) return
        if (flushTask != null && !flushTask!!.isDone) return
        flushTask = scheduler.schedule({
            executor.execute { flushLocalCandidates(g) }
        }, delayMs, TimeUnit.MILLISECONDS)
    }

    private fun retryGuestOffer(g: Int) {
        if (g != generation) return
        val r = room ?: return
        if (authenticated) return
        offerAnswered = false
        offerAnswering = false
        offerId = ""
        answerSent = false
        remoteOfferSet = false
        localCandidates.clear()
        answerTimeoutTask?.cancel(false); answerTimeoutTask = null
        log("mp: retrying offer")
        sendGuestJoin(g)
        lastOffer?.let { tryAnswerOffer(g, it) }
    }

    // ------------------------------------------------------------- WebRTC I/O
    private fun drainWebRtcEvents(g: Int) {
        if (g != generation) return
        var guard = 0
        while (guard++ < 64) {
            val line = WebRtcNative.nativePollEvent() ?: break
            val evt = try { JsonParser.parseString(line).asJsonObject } catch (_: Exception) { continue }
            val id = evt.get("id")?.takeIf { it.isJsonPrimitive }?.asLong ?: 0L
            if (hostMode) {
                if (!hostByPeer.containsKey(id)) continue
                onHostRtcEvent(g, id, evt)
                continue
            }
            if (id != 0L && id != peerId) continue
            when (evt.get("type")?.asString ?: "") {
                "localDescription" -> onLocalDescription(g, evt)
                "localCandidate" -> onLocalCandidate(g, evt)
                "dataChannel" -> { /* channel callback arrives before open */ }
                "open" -> onChannelOpen(g)
                "message" -> {
                    val b64 = evt.get("data")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                    val bytes = MpCrypto.unb64(b64) ?: continue
                    onChannelMessage(g, bytes)
                }
                "closed" -> if (sessionActive && g == generation) onChannelClosed(g)
                "state" -> {
                    val st = evt.get("state")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                    // A failed/closed transport takes the same path as a
                    // closed channel: mid-match guests keep the room session
                    // and let EngineHost reconnect instead of failing out.
                    if ((st == "failed" || st == "closed") && sessionActive && g == generation) {
                        onChannelClosed(g)
                    }
                }
                "error" -> log("rtc: " + (evt.get("message")?.takeIf { it.isJsonPrimitive }?.asString ?: ""))
            }
        }
    }

    private fun onLocalDescription(g: Int, evt: JsonObject) {
        if (g != generation) return
        val type = evt.get("descriptionType")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val sdp = evt.get("sdp")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val r = room ?: return
        if (serverFlow) {
            if (type != "offer" || offerSent) return
            offerSent = true
            publishSignal(g, JsonObject().apply {
                addProperty("kind", "offer")
                addProperty("sdp", sdp)
                addProperty("name", nameProvider())
            }, sid = "")
            if (localCandidates.isNotEmpty()) scheduleCandidateFlush(g, 0)
            return
        }
        if (type != "answer") return
        localAnswerSdp = sdp
        if (!offerAnswering) return
        offerAnswering = false
        offerAnswered = true
        answerSent = true
        val body = MpCrypto.sealSignal(key, JsonObject().apply {
            addProperty("kind", "answer")
            addProperty("offerId", offerId)
            addProperty("sdp", sdp)
            addProperty("name", nameProvider())
        })
        sendSignalDm(g, r.hostPubkey, r.id, r.sid, body)
        answerTimeoutTask?.cancel(false)
        answerTimeoutTask = scheduler.schedule({
            executor.execute { if (g == generation && !channelOpen && !authenticated) retryGuestOffer(g) }
        }, OFFER_ANSWER_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        if (localCandidates.isNotEmpty()) scheduleCandidateFlush(g, 0)
    }

    private fun onLocalCandidate(g: Int, evt: JsonObject) {
        if (g != generation) return
        val cand = evt.get("candidate")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        if (cand.isEmpty()) return
        val mid = evt.get("mid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        val obj = JsonObject().apply {
            addProperty("candidate", cand)
            if (mid.isNotEmpty()) addProperty("sdpMid", mid) else addProperty("sdpMid", null as String?)
            addProperty("sdpMLineIndex", 0)
        }
        localCandidates.add(obj)
        if (answerSent || offerSent) scheduleCandidateFlush(g)
    }

    private fun onChannelOpen(g: Int) {
        if (g != generation) return
        channelOpen = true
        if (authenticated) return
        startAuthHandshake(g)
    }

    private fun startAuthHandshake(g: Int) {
        if (authNonce.isEmpty()) authNonce = NostrCrypto.hexEncode(NostrCrypto.randomBytes(16))
        val nonce = authNonce
        val req = JsonObject().apply {
            addProperty("t", "auth-request")
            addProperty("pubkey", pubkeyProvider())
            addProperty("nonce", nonce)
        }
        val frame = MpProtocol.encodeAuthJson(req.toString())
        fun sendReq() {
            if (g != generation || authenticated) return
            WebRtcNative.nativeSend(peerId, frame)
        }
        sendReq()
        if (authTask == null) {
            authTask = scheduler.scheduleAtFixedRate({
                executor.execute { if (g == generation && !authenticated) sendReq() }
            }, 700, 700, TimeUnit.MILLISECONDS)
        }
    }

    private fun onChannelMessage(g: Int, bytes: ByteArray) {
        if (g != generation) return
        val frame = MpProtocol.decodeFrame(bytes) ?: return
        if (frame.type == MpProtocol.MSG_AUTH) {
            if (authenticated) return
            val msg = try { JsonParser.parseString(String(frame.payload, Charsets.UTF_8)).asJsonObject } catch (_: Exception) { return }
            if (msg.get("t")?.takeIf { it.isJsonPrimitive }?.asString != "auth-ok") return
            val r = room ?: return
            val nonce = msg.get("nonce")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            val sig = msg.get("sig")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (nonce != authNonce || !MpCrypto.verifyAuth(r.hostPubkey, r.id, pubkeyProvider(), nonce, sig)) {
                fail(g, "host authentication failed"); return
            }
            authenticated = true
            connectedValue = true
            authTask?.cancel(false); authTask = null
            joinTimeoutTask?.cancel(false); joinTimeoutTask = null
            nudgeTask?.cancel(false); nudgeTask = null
            answerTimeoutTask?.cancel(false); answerTimeoutTask = null
            errorValue = ""
            setStatus("connected")
            // Hello tells the host our display name + Lightning address.
            val hello = JsonObject().apply {
                addProperty("t", "hello")
                addProperty("name", nameProvider())
                addProperty("lud16", lud16Provider())
            }
            sendRoomFrame(hello)
            if (reconnectPending) {
                reconnectPending = false
                guestLinkLost = false
                phaseValue = "playing"
                setStatus("connected")
                log("mp reconnected in ${r.id}")
            } else if (r.srv) {
                phaseValue = "playing"
                startCounterValue++
                log("mp authenticated in ${r.id}")
            } else {
                phaseValue = "waiting"
                log("mp authenticated in ${r.id}")
            }
            return
        }
        if (!authenticated) return
        if (frame.type == MpProtocol.MSG_VOICE) {
            val decoded = MpProtocol.decodeVoicePayload(frame.payload)
            if (decoded != null) voice.play(decoded.first, decoded.second)
            return
        }
        if (frame.type == MpProtocol.MSG_ROOM) {
            val msg = try { JsonParser.parseString(String(frame.payload, Charsets.UTF_8)).asJsonObject } catch (_: Exception) { return }
            handleRoomMessage(msg)
            return
        }
        enqueueNetFrame(bytes)
    }

    private fun onChannelClosed(g: Int) {
        if (g != generation) return
        if (!sessionActive) return
        if (guestLinkLost || reconnectPending) return
        if (!authenticated) {
            fail(g, "connection closed")
            return
        }
        authenticated = false
        connectedValue = false
        micOnValue = false
        voice.disable(); voice.clear()
        if (!hostMode && phaseValue == "playing" && room != null && !reconnectPending) {
            // Keep the room/session alive: EngineHost asks MpClient to
            // reconnect the RTC link and resumes from a fresh Scene.
            guestLinkLost = true
            errorValue = "connection closed"
            setStatus("reconnecting\u2026")
            cancelTasks()
            if (signalSubId.isNotEmpty()) {
                poolProvider()?.unsubscribe(signalSubId)
                signalSubId = ""
            }
            if (peerId != 0L) {
                try { WebRtcNative.nativeClosePeer(peerId) } catch (_: Exception) { }
                peerId = 0L
            }
            channelOpen = false
            offerAnswering = false
            offerAnswered = false
            remoteOfferSet = false
            answerSent = false
            pendingRemoteCandidates.clear()
            localCandidates.clear()
            log("mp: guest link lost during match")
            return
        }
        if (phaseValue != "error") {
            errorValue = "connection closed"
            phaseValue = if (phaseValue == "waiting") "error" else phaseValue
            setStatus("closed")
        }
        cancelTasks()
    }

    /** EngineHost: re-establish the match data channel after a drop. */
    fun reconnectGuest(): Boolean {
        val target = room ?: return false
        if (hostMode || !sessionActive || !guestLinkLost || reconnectPending) return false
        val pw = lastPassword
        reconnectPending = true
        guestLinkLost = false
        val g = ++generation
        phaseValue = "connecting"
        errorValue = ""
        setStatus("reconnecting\u2026")
        executor.execute { joinBlocking(g, target, pw) }
        return true
    }

    private fun sendBinaryFrame(bytes: ByteArray): Boolean {
        if (peerId == 0L || !channelOpen) return false
        return WebRtcNative.nativeSend(peerId, bytes)
    }

    /** EngineHost -> WebRTC game channel (Join/Input/Ping/Leave). */
    fun sendFrame(bytes: ByteArray): Boolean = sendBinaryFrame(bytes)

    private fun sendRoomFrame(obj: JsonObject): Boolean {
        return sendBinaryFrame(MpProtocol.encodeRoomJson(obj.toString()))
    }

    // ----------------------------------------------------------- host room
    fun hostCreate(level: String, title: String, type: String, maxPlayers: Int,
                   password: String, teamsCsv: String, iceCsv: String, botsJson: String = "") {
        sessionActive = true
        phaseValue = "connecting"
        statusValue = "publishing room\u2026"
        errorValue = ""
        connectedValue = false
        srvValue = false
        isHostValue = true
        micOnValue = false
        voice.disable(); voice.clear()
        clearRoomState()
        roomLevelValue = level
        roomTitleValue = title
        roomProtectedValue = password.trim().isNotEmpty()
        roomMaxValue = maxPlayers.coerceIn(2, 16)
        val g = ++generation
        executor.execute { hostCreateBlocking(g, level, title, type, maxPlayers.coerceIn(2, 16),
            password.trim(), teamsCsv, iceCsv, botsJson) }
    }

    private fun hostCreateBlocking(g: Int, level: String, title: String, type: String, maxPlayers: Int,
                                   password: String, teamsCsv: String, iceCsv: String, botsJson: String) {
        if (g != generation) return
        try {
            stopTransport(sendBye = false)
            hostMode = true
            val pool = poolProvider() ?: run { fail(g, "no relay"); return }
            pool.waitOpen(4000)
            val now = System.currentTimeMillis() / 1000
            val id = NostrCrypto.hexEncode(NostrCrypto.randomBytes(12))
            val hostPub = pubkeyProvider()
            val kp = KeyPairGenerator.getInstance("EC").apply {
                initialize(ECGenParameterSpec("secp256r1"))
            }.generateKeyPair()
            hostCertPrivateKey = kp.private.encoded
            hostCertKey = MpCrypto.b64(kp.public.encoded)
            hostCertCreated = now
            hostCertExpires = now + 24 * 3600
            hostCertSig = MpCrypto.signHostCert(id, hostPub, hostCertCreated, hostCertExpires, hostCertKey, secretKeyProvider())
            hostSalt = if (password.isNotEmpty()) NostrCrypto.hexEncode(NostrCrypto.randomBytes(16)) else ""
            key = if (password.isNotEmpty()) MpCrypto.deriveKey(password, hostSalt) else null
            hostSid = NostrCrypto.hexEncode(NostrCrypto.randomBytes(12))
            hostSessionStarted = now
            hostCreated = now
            hostType = type
            hostName = nameProvider()
            hostMaxPlayers = maxPlayers
            hostIceCsv = iceCsv.trim().ifEmpty { DEFAULT_ICE }
            hostTeamValue = teamsCsv.split(',').map { it.trim() }.firstOrNull { it.isNotEmpty() } ?: "team1"
            val teams = teamsCsv.split(',').map { it.trim() }.filter { it.isNotEmpty() }.distinct()
                .ifEmpty { listOf("team1", "team2") }
            val initialBots = ArrayList<MpBot>()
            if (botsJson.isNotEmpty()) {
                try {
                    val arr = JsonParser.parseString(botsJson).asJsonArray
                    for (el in arr) {
                        if (!el.isJsonObject) continue
                        val o = el.asJsonObject
                        initialBots.add(MpBot(
                            o.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: "Bot",
                            o.get("team")?.takeIf { it.isJsonPrimitive }?.asString ?: "team1",
                            o.get("ai")?.takeIf { it.isJsonPrimitive }?.asString ?: "AIGoRandomOffensive",
                        ))
                    }
                } catch (_: Exception) { }
            }
            synchronized(stateLock) {
                teamsValue = teams
                playersValue = listOf(MpPlayer(hostName, hostPub, hostTeamValue, false, true, true, lud16Provider()))
                botsValue = initialBots
                chatValue = emptyList()
            }
            isHostValue = true
            meIndexValue = 0
            betAmountValue = 0
            betAcceptedValue = true
            betErrorValue = ""
            lastSettlementJson = ""
            val r0 = MpRoomInfo(
                id = id, hostPubkey = hostPub, host = hostName, game = level, type = type,
                title = title, players = 1, maxPlayers = hostMaxPlayers, created = hostCreated,
                updated = hostCreated, ice = hostIceCsv.split(',').filter { it.isNotBlank() },
                certKey = hostCertKey, certCreated = hostCertCreated, certExpires = hostCertExpires,
                certSig = hostCertSig, srv = false, protectedRoom = password.isNotEmpty(),
                salt = hostSalt, sid = hostSid, eventId = "", raw = null,
            )
            room = r0
            val evt = buildHostRoomEvent(g)
            if (evt == null) { fail(g, "could not publish the room"); return }
            room = r0.copy(eventId = evt.id, raw = evt)
            signalSubId = "mp-sig-host-${g}"
            val filter = JsonObject().apply {
                add("kinds", JsonArray().apply { add(KIND_SIGNAL) })
                add("#d", JsonArray().apply { add(id) })
                add("#p", JsonArray().apply { add(hostPub) })
            }
            pool.subscribe(signalSubId, listOf(filter), { evt2, _ ->
                executor.execute { handleSignalEvent(g, evt2) }
            })
            pollTask = scheduler.scheduleAtFixedRate({
                executor.execute { drainWebRtcEvents(g) }
            }, 20, 20, TimeUnit.MILLISECONDS)
            hostHeartTask = scheduler.scheduleAtFixedRate({
                executor.execute {
                    if (g == generation && hostMode) {
                        buildHostRoomEvent(g)
                        ensureHostOffers(g)
                    }
                }
            }, HEARTBEAT_MS, HEARTBEAT_MS, TimeUnit.MILLISECONDS)
            phaseValue = "waiting"
            connectedValue = true
            errorValue = ""
            setStatus("room published")
            ensureHostOffers(g)
            log("mp host room $id published (max $hostMaxPlayers, protected=${password.isNotEmpty()})")
        } catch (e: Exception) {
            fail(g, e.message?.take(200) ?: "could not create room")
        }
    }

    private fun buildHostRoomEvent(g: Int): NostrCrypto.Event? {
        if (g != generation) return null
        val r = room ?: return null
        val now = System.currentTimeMillis() / 1000
        val content = JsonObject().apply {
            addProperty("v", MP_PROTOCOL)
            addProperty("game", r.game)
            addProperty("type", hostType)
            addProperty("title", r.title)
            addProperty("host", hostName)
            addProperty("players", hostPlayerList().size.coerceAtLeast(1))
            addProperty("max", hostMaxPlayers)
            val ice = JsonArray()
            for (srv in hostIceCsv.split(',').map { it.trim() }.filter { it.isNotEmpty() }) ice.add(srv)
            add("ice", ice)
            addProperty("created", hostCreated)
            val cert = JsonObject().apply {
                addProperty("key", hostCertKey)
                addProperty("created", hostCertCreated)
                addProperty("expires", hostCertExpires)
                addProperty("sig", hostCertSig)
            }
            add("cert", cert)
            if (roomProtectedValue) {
                addProperty("pw", true)
                addProperty("salt", hostSalt)
            }
            addProperty("sid", hostSid)
        }
        val tags = arrayListOf<List<String>>()
        tags.add(listOf("d", r.id))
        tags.add(listOf("p", NostrCrypto.ROOM_BOARD_PUBKEY))
        tags.add(listOf("t", hostType))
        tags.add(listOf("expiration", (now + ROOM_TTL_SEC).toString()))
        val roomEvt = NostrCrypto.signEvent(NostrCrypto.KIND_ROOM, tags, content.toString(), secretKeyProvider())
        publishAsync(roomEvt)
        return roomEvt
    }

    private fun hostPlayerList(): List<MpPlayer> {
        val hostPub = pubkeyProvider()
        val list = ArrayList<MpPlayer>()
        val myTeam = hostTeamValue.ifEmpty { teamsValue.firstOrNull() ?: "team1" }
        list.add(MpPlayer(hostName.ifEmpty { nameProvider() }, hostPub, myTeam, micOnValue, true, true, lud16Provider()))
        val defaultTeam = teamsValue.firstOrNull() ?: "team1"
        for (slot in hostGuests.values) {
            if (!slot.authed || slot.suspended) continue
            list.add(MpPlayer(slot.name, slot.guestPubkey, slot.team.ifEmpty { defaultTeam },
                slot.mic, false, slot.betAccepted, slot.lud16))
        }
        return list
    }

    private fun hostAuthedSlots(): List<HostSlot> = hostGuests.values.filter { it.authed && !it.suspended }

    private fun updateHostPause() {
        val names = hostGuests.values.filter { it.suspended }
            .map { it.name.ifEmpty { it.guestPubkey.take(8) } }
        pausedValue = names.isNotEmpty()
        pausedByValue = names.joinToString(", ")
        val payload = JsonObject().apply {
            addProperty("t", "paused")
            addProperty("paused", pausedValue)
            addProperty("name", pausedByValue)
        }
        for (slot in hostAuthedSlots()) sendHostRoom(slot, payload)
    }

    private fun suspendHostGuest(g: Int, slot: HostSlot) {
        if (slot.suspended) return
        slot.suspended = true
        slot.channelOpen = false
        hostByPeer.remove(slot.peerId)
        if (slot.peerId != 0L) {
            try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
        }
        slot.peerId = 0L
        val name = slot.name.ifEmpty { slot.guestPubkey.take(8) }
        pushHostChat("", "$name disconnected \u2014 waiting for them to rejoin", true, true)
        updateHostPause()
        broadcastHostState()
        ensureHostOffers(g)
        hostEvents.add(JsonObject().apply {
            addProperty("event", "suspended")
            addProperty("pubkey", slot.guestPubkey)
            addProperty("name", name)
        }.toString())
        log("mp host: guest ${slot.guestPubkey} disconnected (paused)")
    }

    /** EngineHost: host gives up on disconnected mid-match guests. */
    fun hostDropMissing() {
        if (!hostMode) return
        val g = generation
        executor.execute {
            if (g != generation) return@execute
            val gone = hostGuests.values.filter { it.suspended }.map { it.guestPubkey }
            for (pub in gone) {
                val slot = hostGuests.remove(pub) ?: continue
                hostByPeer.remove(slot.peerId)
                if (slot.peerId != 0L) {
                    try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
                }
                hostEvents.add(JsonObject().apply {
                    addProperty("event", "dropped")
                    addProperty("pubkey", pub)
                }.toString())
            }
            if (gone.isNotEmpty()) {
                updateHostPause()
                broadcastHostState()
                ensureHostOffers(g)
                buildHostRoomEvent(g)
                log("mp host: dropped ${gone.size} missing guest(s)")
            }
        }
    }

    private fun hostStateJson(you: Int): JsonObject {
        val players = hostPlayerList()
        synchronized(stateLock) { playersValue = players }
        meIndexValue = 0
        val o = JsonObject()
        o.addProperty("t", "state")
        o.addProperty("level", roomLevelValue)
        o.addProperty("title", roomTitleValue)
        o.addProperty("max", hostMaxPlayers)
        o.addProperty("phase", phaseValue)
        val ta = JsonArray(); for (t in teamsValue) ta.add(t); o.add("teams", ta)
        o.addProperty("you", you)
        val pa = JsonArray()
        for (p in players) {
            pa.add(JsonObject().apply {
                addProperty("name", p.name); addProperty("pubkey", p.pubkey)
                addProperty("team", p.team); addProperty("mic", p.mic)
                addProperty("host", p.host); addProperty("betAccepted", p.betAccepted)
                addProperty("lud16", p.lud16)
            })
        }
        o.add("players", pa)
        val ba = JsonArray()
        synchronized(stateLock) { for (b in botsValue) ba.add(JsonObject().apply {
            addProperty("name", b.name); addProperty("team", b.team); addProperty("ai", b.ai)
        }) }
        o.add("bots", ba)
        o.addProperty("bet", betAmountValue)
        o.addProperty("betError", betErrorValue)
        o.addProperty("paused", pausedValue)
        o.addProperty("pausedBy", pausedByValue)
        return o
    }

    private fun sendHostRoom(slot: HostSlot, obj: JsonObject) {
        if (slot.peerId == 0L) return
        try { WebRtcNative.nativeSend(slot.peerId, MpProtocol.encodeRoomJson(obj.toString())) } catch (_: Exception) { }
    }

    private fun broadcastHostState() {
        if (!hostMode) return
        val players = hostPlayerList()
        synchronized(stateLock) { playersValue = players }
        val guests = hostAuthedSlots()
        for ((idx, slot) in guests.withIndex()) {
            val you = idx + 1
            sendHostRoom(slot, hostStateJson(you))
        }
    }

    private fun pushHostChat(from: String, text: String, system: Boolean, broadcast: Boolean) {
        val line = MpChatLine(from, text, System.currentTimeMillis(), system)
        synchronized(stateLock) { chatValue = (chatValue + line).takeLast(200) }
        if (broadcast) {
            val payload = JsonObject().apply {
                addProperty("t", "chat"); addProperty("from", from)
                addProperty("text", text); addProperty("system", system)
            }
            for (slot in hostAuthedSlots()) sendHostRoom(slot, payload)
        }
    }

    private fun publishHostDeletion() {
        val r = room ?: return
        try {
            val tags = arrayListOf<List<String>>()
            tags.add(listOf("a", "${NostrCrypto.KIND_ROOM}:${r.hostPubkey}:${r.id}"))
            tags.add(listOf("k", NostrCrypto.KIND_ROOM.toString()))
            tags.add(listOf("p", NostrCrypto.ROOM_BOARD_PUBKEY))
            val evt = NostrCrypto.signEvent(KIND_DELETE, tags, "room closed", secretKeyProvider())
            publishAsync(evt)
            val offerIds = ArrayList<String>()
            for (slot in hostByPeer.values) if (slot.offerEventId.isNotEmpty()) offerIds.add(slot.offerEventId)
            if (offerIds.isNotEmpty()) {
                val delTags = arrayListOf<List<String>>()
                delTags.add(listOf("k", KIND_OFFER.toString()))
                for (id in offerIds) delTags.add(listOf("e", id))
                publishAsync(NostrCrypto.signEvent(KIND_DELETE, delTags, "stale offer", secretKeyProvider()))
            }
        } catch (_: Exception) { }
    }

    private fun ensureHostOffers(g: Int) {
        if (g != generation || !hostMode) return
        // Suspended mid-match guests keep their slot; count only connected
        // peers so a fresh offer is published for them (and new joiners).
        val connected = hostGuests.values.count { it.authed && !it.suspended }
        val free = hostMaxPlayers - 1 - connected
        val target = if (free <= 0) 0 else minOf(hostMaxPlayers - 1, free + 1)
        while (hostOffers.size > target) {
            val first = hostOffers.keys.firstOrNull() ?: break
            dropHostOffer(g, first, deleteEvent = true)
        }
        var guard = 0
        while (hostOffers.size < target && guard++ < 8) publishHostOffer(g)
    }

    private fun publishHostOffer(g: Int) {
        if (g != generation || !hostMode) return
        val offerId = NostrCrypto.hexEncode(NostrCrypto.randomBytes(6))
        val peer = WebRtcNative.nativeCreatePeer(hostIceCsv)
        if (peer == 0L) { log("mp host: nativeCreatePeer failed"); return }
        val slot = HostSlot(peer, offerId)
        hostOffers[offerId] = slot
        hostByPeer[peer] = slot
        hostPublishOfferCount++
        if (!WebRtcNative.nativeCreateDataChannel(peer, "game")) {
            log("mp host: createDataChannel failed")
            dropHostOffer(g, offerId, deleteEvent = false)
        }
    }

    private fun dropHostOffer(g: Int, offerId: String, deleteEvent: Boolean) {
        val slot = hostOffers.remove(offerId) ?: return
        if (slot.guestPubkey.isEmpty()) {
            hostByPeer.remove(slot.peerId)
            try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
        }
        if (deleteEvent && slot.offerEventId.isNotEmpty()) {
            val tags = listOf(listOf("k", KIND_OFFER.toString()), listOf("e", slot.offerEventId))
            publishAsync(NostrCrypto.signEvent(KIND_DELETE, tags, "stale offer", secretKeyProvider()))
        }
    }

    private fun onHostRtcEvent(g: Int, id: Long, evt: JsonObject) {
        if (g != generation) return
        val slot = hostByPeer[id] ?: return
        val type = evt.get("type")?.takeIf { it.isJsonPrimitive }?.asString ?: return

        when (type) {
            "localDescription" -> {
                val dtype = evt.get("descriptionType")?.takeIf { it.isJsonPrimitive }?.asString ?: return
                val sdp = evt.get("sdp")?.takeIf { it.isJsonPrimitive }?.asString ?: return
                if (dtype != "offer" || slot.offerPublished) return
                val r = room ?: return
                val pk = hostCertPrivateKey
                val sig = if (pk != null) MpCrypto.signAnswerP256(pk, r.id, pubkeyProvider(), "", sdp) else ""
                val sealed = MpCrypto.sealSignal(key, JsonObject().apply {
                    addProperty("kind", "offer")
                    addProperty("offerId", slot.offerId)
                    addProperty("sdp", sdp)
                    addProperty("sig", sig)
                    addProperty("name", nameProvider())
                })
                val content = buildSignalMessage(r.id, "", sealed, hostSid)
                val tags = listOf(
                    listOf("a", MpCrypto.roomCoordinate(r.hostPubkey, r.id)),
                    listOf("e", r.eventId),
                    listOf("p", r.hostPubkey),
                )
                val evtOffer = NostrCrypto.signEvent(KIND_OFFER, tags, content.toString(), secretKeyProvider())
                slot.offerEventId = evtOffer.id
                slot.offerPublished = true
                publishAsync(evtOffer)
                log("mp host offer ${slot.offerId} published")
            }
            "localCandidate" -> {
                val cand = evt.get("candidate")?.takeIf { it.isJsonPrimitive }?.asString ?: return
                if (cand.isEmpty()) return
                val mid = evt.get("mid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                val obj = JsonObject().apply {
                    addProperty("candidate", cand)
                    if (mid.isNotEmpty()) addProperty("sdpMid", mid) else addProperty("sdpMid", null as String?)
                    addProperty("sdpMLineIndex", 0)
                }
                slot.localCandidates.add(obj)
                if (slot.guestPubkey.isNotEmpty()) flushHostIce(g, slot)
            }
            "dataChannel" -> { }
            "open" -> {
                slot.channelOpen = true
                if (slot.guestPubkey.isNotEmpty()) processHostPending(g, slot)
            }
            "message" -> {
                val b64 = evt.get("data")?.takeIf { it.isJsonPrimitive }?.asString ?: return
                val bytes = MpCrypto.unb64(b64) ?: return
                if (slot.guestPubkey.isEmpty()) {
                    if (slot.pendingMessages.size < 64) slot.pendingMessages.add(bytes)
                } else handleHostGuestFrame(g, slot, bytes)
            }
            "closed", "channelError" -> onHostChannelClosed(g, slot, evt)
            "state" -> {
                val st = evt.get("state")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                if (st == "failed" || st == "closed") onHostChannelClosed(g, slot, evt)
            }
            "error" -> log("rtc host: " + (evt.get("message")?.takeIf { it.isJsonPrimitive }?.asString ?: ""))
        }
    }

    private fun onHostChannelClosed(g: Int, slot: HostSlot, evt: JsonObject) {
        val evType = evt.get("type")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        if (evType == "channelError") return
        val label = evt.get("label")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        if (label == "peer" && slot.guestPubkey.isEmpty()) {
            // Peer closed from dropHostOffer; ignore.
        }
        if (slot.guestPubkey.isNotEmpty()) {
            if (hostGuests[slot.guestPubkey] === slot) {
                if (hostMode && phaseValue == "playing" && slot.authed && !slot.suspended && !slot.reconnecting) {
                    suspendHostGuest(g, slot)
                } else {
                    dropHostGuest(g, slot.guestPubkey, true)
                }
            }
        } else if (hostOffers.containsKey(slot.offerId)) {
            dropHostOffer(g, slot.offerId, deleteEvent = true)
            ensureHostOffers(g)
        }
    }

    private fun flushHostIce(g: Int, slot: HostSlot) {
        if (g != generation || slot.guestPubkey.isEmpty() || slot.localCandidates.isEmpty()) return
        val r = room ?: return
        val cands = JsonArray()
        for (c in slot.localCandidates) cands.add(c)
        slot.localCandidates.clear()
        val body = MpCrypto.sealSignal(key, JsonObject().apply {
            addProperty("kind", "ice")
            addProperty("offerId", slot.offerId)
            add("candidates", cands)
        })
        publishHostSignal(g, slot.guestPubkey, body)
    }

    private fun publishHostSignal(g: Int, to: String, body: JsonObject) {
        if (g != generation) return
        val r = room ?: return
        try {
            val msg = buildSignalMessage(r.id, to, body, hostSid)
            val tags = listOf(listOf("d", r.id), listOf("p", to))
            publishAsync(NostrCrypto.signEvent(KIND_SIGNAL, tags, msg.toString(), secretKeyProvider()))
        } catch (e: Exception) { log("publishHostSignal: ${e.message}") }
    }

    private fun processHostPending(g: Int, slot: HostSlot) {
        if (slot.pendingMessages.isEmpty()) return
        val pending = slot.pendingMessages.toList()
        slot.pendingMessages.clear()
        for (bytes in pending) handleHostGuestFrame(g, slot, bytes)
    }

    private fun handleHostSignalEvent(g: Int, evt: NostrCrypto.Event, r: MpRoomInfo) {
        if (evt.kind != KIND_SIGNAL) return
        if (evt.pubkey == r.hostPubkey) return
        val msg = try { JsonParser.parseString(evt.content).asJsonObject } catch (_: Exception) { return }
        if (msg.get("v")?.takeIf { it.isJsonPrimitive }?.asInt != MP_PROTOCOL) return
        if (msg.get("room")?.takeIf { it.isJsonPrimitive }?.asString != r.id) return
        if (msg.get("to")?.takeIf { it.isJsonPrimitive }?.asString != pubkeyProvider()) return
        if (evt.tagValue("d") != r.id) return
        val kind = msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        when (kind) {
            "join" -> ensureHostOffers(g)
            "bye" -> dropHostGuest(g, evt.pubkey, true)
            "ice" -> {
                val body = MpCrypto.openSignal(key, msg) ?: return
                applyHostGuestIce(evt.pubkey, msg, body)
            }
            "answer" -> {
                val body = MpCrypto.openSignal(key, msg) ?: return
                handleHostAnswer(g, evt.pubkey, msg, body)
            }
        }
    }

    private fun handleHostDmSignal(g: Int, from: String, msg: JsonObject) {
        val kind = msg.get("kind")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        if (kind == "bye") { dropHostGuest(g, from, true); return }
        val body = MpCrypto.openSignal(key, msg) ?: return
        when (kind) {
            "answer" -> handleHostAnswer(g, from, msg, body)
            "ice" -> applyHostGuestIce(from, msg, body)
        }
    }

    private fun applyHostGuestIce(from: String, msg: JsonObject, body: JsonObject) {
        val offerId = msg.get("offerId")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        val slot = hostGuests[from] ?: hostOffers[offerId]
        if (slot == null) { log("mp host ice: no slot from=$from offerId=$offerId"); return }
        if (slot.guestPubkey.isNotEmpty() && slot.guestPubkey != from) return
        val cands = body.getAsJsonArray("candidates") ?: return

        for (el in cands) {
            if (!el.isJsonObject) continue
            val o = el.asJsonObject
            val cand = o.get("candidate")?.takeIf { it.isJsonPrimitive }?.asString ?: continue
            val mid = o.get("sdpMid")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            if (slot.remoteSet) {
                try { WebRtcNative.nativeAddRemoteCandidate(slot.peerId, cand, mid) } catch (_: Exception) { }
            } else slot.pendingRemoteCandidates.add(Pair(cand, mid))
        }
    }

    private fun handleHostAnswer(g: Int, from: String, msg: JsonObject, body: JsonObject) {
        if (g != generation || !hostMode) return
        val r = room ?: return
        val sdp = body.get("sdp")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val offerId = msg.get("offerId")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val offerSlot = hostOffers[offerId] ?: return
        val existing = hostGuests[from]
        if (existing != null && !existing.suspended) return
        val connected = hostGuests.values.count { it.authed && !it.suspended }
        if (existing == null && connected >= hostMaxPlayers - 1) return
        hostOffers.remove(offerId)
        val slot: HostSlot
        if (existing != null) {
            // Reconnect: reuse the suspended guest's slot (roster name/team
            // and game ship are preserved) with the new RTC peer.
            if (existing.peerId != 0L) hostByPeer.remove(existing.peerId)
            slot = existing
            slot.peerId = offerSlot.peerId
            slot.offerId = offerSlot.offerId
            slot.offerEventId = offerSlot.offerEventId
            slot.localCandidates.clear()
            slot.localCandidates.addAll(offerSlot.localCandidates)
            slot.pendingRemoteCandidates.clear()
            slot.pendingRemoteCandidates.addAll(offerSlot.pendingRemoteCandidates)
            slot.pendingMessages.clear()
            slot.pendingMessages.addAll(offerSlot.pendingMessages)
            slot.remoteSet = false
            slot.channelOpen = false
            slot.authed = false
            slot.reconnecting = true
            hostByPeer[slot.peerId] = slot
        } else {
            slot = offerSlot
            slot.guestPubkey = from
            slot.name = (body.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: "Pilot").take(16)
            slot.team = teamsValue.firstOrNull() ?: "team1"
            hostGuests[from] = slot
        }
        if (slot.offerEventId.isNotEmpty()) {
            val tags = listOf(listOf("k", KIND_OFFER.toString()), listOf("e", slot.offerEventId))
            publishAsync(NostrCrypto.signEvent(KIND_DELETE, tags, "stale offer", secretKeyProvider()))
        }
        if (!WebRtcNative.nativeSetRemoteDescription(slot.peerId, "answer", sdp)) {
            if (existing != null) {
                slot.reconnecting = false
                slot.suspended = true
                slot.peerId = 0L
            } else {
                hostGuests.remove(from)
                hostByPeer.remove(slot.peerId)
                try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
            }
            ensureHostOffers(g)
            return
        }
        slot.remoteSet = true
        for ((cand, mid) in slot.pendingRemoteCandidates) {
            try { WebRtcNative.nativeAddRemoteCandidate(slot.peerId, cand, mid) } catch (_: Exception) { }
        }
        slot.pendingRemoteCandidates.clear()
        flushHostIce(g, slot)
        processHostPending(g, slot)
        broadcastHostState()
        buildHostRoomEvent(g)
        ensureHostOffers(g)
        log("mp host answer from $from (${slot.name}) in ${r.id}${if (existing != null) " (reconnect)" else ""}")
    }

    private fun handleHostGuestFrame(g: Int, slot: HostSlot, bytes: ByteArray) {
        if (g != generation) return
        val frame = MpProtocol.decodeFrame(bytes) ?: return
        val r = room ?: return
        if (!slot.authed) {
            if (frame.type != MpProtocol.MSG_AUTH) return
            val msg = try { JsonParser.parseString(String(frame.payload, Charsets.UTF_8)).asJsonObject } catch (_: Exception) { return }
            if (msg.get("t")?.takeIf { it.isJsonPrimitive }?.asString != "auth-request") return
            if (msg.get("pubkey")?.takeIf { it.isJsonPrimitive }?.asString != slot.guestPubkey) return
            val nonce = msg.get("nonce")?.takeIf { it.isJsonPrimitive }?.asString ?: return
            if (nonce.isEmpty()) return
            val sig = MpCrypto.signAuth(secretKeyProvider(), r.id, r.hostPubkey, slot.guestPubkey, nonce)
            val ack = JsonObject().apply {
                addProperty("t", "auth-ok"); addProperty("host", r.hostPubkey)
                addProperty("nonce", nonce); addProperty("sig", sig)
            }
            try {
                WebRtcNative.nativeSend(slot.peerId, MpProtocol.encodeAuthJson(ack.toString()))
            } catch (_: Exception) { return }
            val wasReconnect = slot.reconnecting
            slot.authed = true
            slot.reconnecting = false
            slot.suspended = false
            slot.channelOpen = true
            if (wasReconnect) {
                pushHostChat("", "${slot.name} reconnected", true, true)
                updateHostPause()
                hostEvents.add(JsonObject().apply {
                    addProperty("event", "reattached")
                    addProperty("pubkey", slot.guestPubkey)
                }.toString())
                log("mp host: guest ${slot.guestPubkey} reconnected")
            } else {
                pushHostChat("", "${slot.name} joined the room", true, true)
            }
            broadcastHostState()
            val idx = hostAuthedSlots().indexOf(slot) + 1
            sendHostRoom(slot, hostStateJson(idx))
            ensureHostOffers(g)
            buildHostRoomEvent(g)
            if (!wasReconnect) log("mp host auth ok ${slot.guestPubkey}")
            return
        }
        when (frame.type) {
            MpProtocol.MSG_VOICE -> {
                val decoded = MpProtocol.decodeVoicePayload(frame.payload) ?: return
                val speaker = hostAuthedSlots().indexOf(slot) + 1
                if (speaker <= 0) return
                val out = MpProtocol.encodeVoice(speaker, decoded.second)
                for (other in hostAuthedSlots()) {
                    if (other === slot) continue
                    try { WebRtcNative.nativeSend(other.peerId, out) } catch (_: Exception) { }
                }
                voice.play(speaker, decoded.second)
            }
            MpProtocol.MSG_ROOM -> {
                val msg = try { JsonParser.parseString(String(frame.payload, Charsets.UTF_8)).asJsonObject } catch (_: Exception) { return }
                handleHostRoomMessage(g, slot, msg)
            }
            else -> {
                hostGuestFrames.add(HostGuestFrame(slot.guestPubkey, bytes))
                if (frame.type == MpProtocol.MSG_LEAVE) {
                    // Game Leave (112): intentional exit, no reconnect pause.
                    dropHostGuest(g, slot.guestPubkey, true)
                }
            }
        }
    }

    private fun handleHostRoomMessage(g: Int, slot: HostSlot, msg: JsonObject) {
        when (msg.get("t")?.takeIf { it.isJsonPrimitive }?.asString ?: "") {
            "chat" -> {
                val text = msg.get("text")?.takeIf { it.isJsonPrimitive }?.asString?.trim()?.take(200)
                    ?: return
                if (text.isNotEmpty()) pushHostChat(slot.name, text, false, true)
            }
            "team" -> {
                val team = msg.get("team")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                if (team.isEmpty() || teamsValue.contains(team)) {
                    slot.team = team
                    broadcastHostState()
                }
            }
            "mic" -> { slot.mic = msg.get("on")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false; broadcastHostState() }
            "bet" -> { slot.betAccepted = msg.get("accepted")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false; broadcastHostState() }
            "hello" -> {
                slot.lud16 = msg.get("lud16")?.takeIf { it.isJsonPrimitive }?.asString?.trim()?.take(120) ?: ""
                broadcastHostState()
            }
        }
    }

    private fun dropHostGuest(g: Int, pubkey: String, notify: Boolean) {
        if (g != generation) return
        val slot = hostGuests.remove(pubkey) ?: return
        hostByPeer.remove(slot.peerId)
        if (slot.peerId != 0L) {
            try { WebRtcNative.nativeClosePeer(slot.peerId) } catch (_: Exception) { }
        }
        if (slot.authed && !slot.suspended) {
            if (notify) pushHostChat("", "${slot.name} left the room", true, true)
        }
        if (hostMode) {
            hostEvents.add(JsonObject().apply {
                addProperty("event", "dropped")
                addProperty("pubkey", pubkey)
            }.toString())
        }
        updateHostPause()
        broadcastHostState()
        ensureHostOffers(g)
        buildHostRoomEvent(g)
    }

    fun hostStartMatch(): Boolean {
        if (!hostMode || phaseValue != "waiting") return false
        var accepted = true
        for (slot in hostAuthedSlots()) if (betAmountValue > 0 && !slot.betAccepted) accepted = false
        if (!accepted) {
            betErrorValue = "every pilot must accept the bet before the match starts"
            broadcastHostState()
            return false
        }
        betErrorValue = ""
        phaseValue = "playing"
        val payload = JsonObject().apply {
            addProperty("t", "start")
            addProperty("level", room?.game ?: roomLevelValue)
        }
        for (slot in hostAuthedSlots()) sendHostRoom(slot, payload)
        broadcastHostState()
        setStatus("match starting\u2026")
        return true
    }

    fun hostCycleBet() {
        if (!hostMode) return
        val cur = BET_AMOUNTS.indexOf(betAmountValue)
        betAmountValue = BET_AMOUNTS[(cur + 1) % BET_AMOUNTS.size]
        betErrorValue = ""
        for (slot in hostGuests.values) slot.betAccepted = false
        broadcastHostState()
    }

    fun hostSetTeam(index: Int, team: String) {
        if (!hostMode) return
        if (index == 0) {
            hostTeamValue = if (team.isEmpty()) "" else team
        } else {
            val slot = hostAuthedSlots().getOrNull(index - 1) ?: return
            if (team.isEmpty() || teamsValue.contains(team)) slot.team = team
        }
        broadcastHostState()
    }

    fun hostKick(index: Int) {
        if (!hostMode || index <= 0) return
        val slots = hostAuthedSlots()
        val slot = slots.getOrNull(index - 1) ?: return
        sendHostRoom(slot, JsonObject().apply { addProperty("t", "kick") })
        pushHostChat("", "${slot.name} was removed by the host", true, true)
        val pub = slot.guestPubkey
        val g = generation
        scheduler.schedule({
            executor.execute { if (g == generation) dropHostGuest(g, pub, false) }
        }, 150, TimeUnit.MILLISECONDS)
    }

    fun hostSetBots(json: String) {
        val arr = try { JsonParser.parseString(json).asJsonArray } catch (_: Exception) { return }
        val bots = ArrayList<MpBot>()
        for (el in arr) {
            if (!el.isJsonObject) continue
            val o = el.asJsonObject
            bots.add(MpBot(
                o.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: "Bot",
                o.get("team")?.takeIf { it.isJsonPrimitive }?.asString ?: "team1",
                o.get("ai")?.takeIf { it.isJsonPrimitive }?.asString ?: "AIGoRandomOffensive",
            ))
        }
        executor.execute {
            if (!hostMode) return@execute
            synchronized(stateLock) { botsValue = bots }
            broadcastHostState()
        }
    }

    fun hostSettle(won: Boolean, draw: Boolean) {
        val g = generation
        executor.execute {
            if (g != generation || !hostMode || betAmountValue <= 0) return@execute
            val amount = betAmountValue
            val voided = draw
            val players = hostPlayerList()
            val hostPub = pubkeyProvider()
            val hostTeam = players.firstOrNull()?.team?.ifEmpty { null } ?: (teamsValue.firstOrNull() ?: "team1")
            val defaultTeam = teamsValue.firstOrNull() ?: "team1"
            val settle = BetSettlement.compute(
                hostWon = won,
                draw = voided,
                hostPubkey = hostPub,
                hostTeam = hostTeam,
                hostLud16 = lud16Provider(),
                amountSats = amount,
                guests = hostAuthedSlots().map { slot ->
                    BetSettlement.Guest(
                        pubkey = slot.guestPubkey,
                        team = slot.team.ifEmpty { defaultTeam },
                        lud16 = slot.lud16,
                    )
                },
            )
            val winners = settle.winners
            val losers = settle.losers
            val perWinner = settle.perWinner
            val payload = JsonObject().apply {
                addProperty("t", "settle")
                addProperty("voided", voided)
                add("losers", JsonArray().apply { for (l in losers) add(l) })
                add("winners", JsonArray().apply {
                    for ((pk, lud) in winners) add(JsonObject().apply {
                        addProperty("pubkey", pk); addProperty("lud16", lud)
                    })
                })
                addProperty("perWinner", perWinner)
            }
            lastSettlementJson = payload.toString()
            for (slot in hostAuthedSlots()) sendHostRoom(slot, payload)
            if (voided) betErrorValue = "bet voided"
            else if (losers.contains(hostPub)) {
                betErrorValue = "paying $perWinner sats to ${winners.size} winner(s)\u2026"
                payBetWinners(winners, perWinner) { result ->
                    betErrorValue = result ?: "paid $perWinner sats per winner"
                }
            } else {
                betErrorValue = "bet settled"
            }
            betAmountValue = 0
            broadcastHostState()
        }
    }

    fun hostSendTo(pubkey: String, frame: ByteArray): Boolean {
        val slot = hostGuests[pubkey] ?: hostOffers.values.firstOrNull { it.guestPubkey == pubkey }
        if (slot == null || slot.peerId == 0L) return false
        return try { WebRtcNative.nativeSend(slot.peerId, frame) } catch (_: Exception) { false }
    }

    fun pollHostFrame(): HostGuestFrame? = hostGuestFrames.poll()

    fun pollHostEvent(): String? = hostEvents.poll()

    fun hostSendRoomFrame(pubkey: String, obj: JsonObject): Boolean {
        val slot = hostGuests[pubkey] ?: return false
        return try { WebRtcNative.nativeSend(slot.peerId, MpProtocol.encodeRoomJson(obj.toString())) } catch (_: Exception) { false }
    }

    private fun hostSetMicBlocking(on: Boolean) {
        if (on) {
            val ok = voice.enable()
            micOnValue = ok
            if (!ok) errorValue = "microphone unavailable"
            else {
                voice.onFrame = { pcm ->
                    if (hostMode && micOnValue) {
                        val frame = MpProtocol.encodeVoice(0, pcm)
                        for (slot in hostAuthedSlots()) {
                            try { WebRtcNative.nativeSend(slot.peerId, frame) } catch (_: Exception) { }
                        }
                    }
                }
            }
        } else {
            voice.disable()
            micOnValue = false
        }
        broadcastHostState()
    }

    // ------------------------------------------------------- room UI actions
    fun sendChat(text: String) {
        val clean = text.trim().take(200)
        if (clean.isEmpty()) return
        executor.execute {
            if (hostMode) { pushHostChat(nameProvider(), clean, false, true); return@execute }
            if (!authenticated) return@execute
            sendRoomFrame(JsonObject().apply { addProperty("t", "chat"); addProperty("text", clean) })
        }
    }

    fun setTeam(team: String) {
        executor.execute {
            if (!authenticated) return@execute
            sendRoomFrame(JsonObject().apply { addProperty("t", "team"); addProperty("team", team) })
        }
    }

    fun setMic(on: Boolean) {
        executor.execute {
            if (hostMode) { hostSetMicBlocking(on); return@execute }
            if (on) {
                val ok = voice.enable()
                micOnValue = ok
                if (authenticated) sendRoomFrame(JsonObject().apply { addProperty("t", "mic"); addProperty("on", ok) })
                if (!ok) { errorValue = "microphone unavailable"; }
                else {
                    voice.onFrame = { pcm ->
                        if (authenticated && micOnValue) {
                            val payload = MpProtocol.encodeVoice(0, pcm)
                            val frame = MpProtocol.encodeFrame(MpProtocol.MSG_VOICE, payload)
                            sendBinaryFrame(frame)
                        }
                    }
                }
            } else {
                voice.disable()
                micOnValue = false
                if (authenticated) sendRoomFrame(JsonObject().apply { addProperty("t", "mic"); addProperty("on", false) })
            }
        }
    }

    fun toggleBetAccept() {
        executor.execute {
            if (!authenticated) return@execute
            val next = !betAcceptedValue
            betAcceptedValue = next
            sendRoomFrame(JsonObject().apply { addProperty("t", "bet"); addProperty("accepted", next) })
        }
    }

    // ----------------------------------------------------- waiting room state
    private fun handleRoomMessage(msg: JsonObject) {
        when (msg.get("t")?.takeIf { it.isJsonPrimitive }?.asString ?: "") {
            "kick" -> {
                errorValue = "removed by the host"
                phaseValue = "error"
                connectedValue = false
                stopTransport(sendBye = false, keepState = true)
            }
            "paused" -> {
                pausedValue = msg.get("paused")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false
                pausedByValue = msg.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
            }
            "state" -> {
                val you = msg.get("you")?.takeIf { it.isJsonPrimitive }?.asInt
                if (you != null) meIndexValue = you.coerceAtLeast(0)
                val teams = ArrayList<String>()
                msg.getAsJsonArray("teams")?.forEach { if (it.isJsonPrimitive) teams.add(it.asString) }
                val players = ArrayList<MpPlayer>()
                msg.getAsJsonArray("players")?.forEach { el ->
                    if (!el.isJsonObject) return@forEach
                    val o = el.asJsonObject
                    players.add(MpPlayer(
                        name = o.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: "Pilot",
                        pubkey = o.get("pubkey")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                        team = o.get("team")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                        mic = o.get("mic")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
                        host = o.get("host")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
                        betAccepted = o.get("betAccepted")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
                        lud16 = o.get("lud16")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                    ))
                }
                val bots = ArrayList<MpBot>()
                msg.getAsJsonArray("bots")?.forEach { el ->
                    if (!el.isJsonObject) return@forEach
                    val o = el.asJsonObject
                    bots.add(MpBot(
                        name = o.get("name")?.takeIf { it.isJsonPrimitive }?.asString ?: "Bot",
                        team = o.get("team")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                        ai = o.get("ai")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                    ))
                }
                val bet = msg.get("bet")?.takeIf { it.isJsonPrimitive }?.asInt
                val betErr = msg.get("betError")?.takeIf { it.isJsonPrimitive }?.asString
                val title = msg.get("title")?.takeIf { it.isJsonPrimitive }?.asString
                val level = msg.get("level")?.takeIf { it.isJsonPrimitive }?.asString
                val max = msg.get("max")?.takeIf { it.isJsonPrimitive }?.asInt
                val phase = msg.get("phase")?.takeIf { it.isJsonPrimitive }?.asString
                synchronized(stateLock) {
                    teamsValue = teams
                    playersValue = players
                    if (bots.isNotEmpty() || msg.has("bots")) botsValue = bots
                    val idx = meIndexValue
                    betAcceptedValue = players.getOrNull(idx)?.betAccepted ?: betAcceptedValue
                }
                if (bet != null) betAmountValue = bet
                if (betErr != null) betErrorValue = betErr
                if (!title.isNullOrEmpty()) roomTitleValue = title
                if (!level.isNullOrEmpty()) roomLevelValue = level
                if (max != null && max > 0) roomMaxValue = max
                if (phase == "playing" && phaseValue != "playing") phaseValue = "playing"
                if (phase == "waiting" && phaseValue == "connecting") phaseValue = "waiting"
                if (msg.has("paused")) {
                    pausedValue = msg.get("paused")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false
                    pausedByValue = msg.get("pausedBy")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                }
            }
            "chat" -> {
                val text = msg.get("text")?.takeIf { it.isJsonPrimitive }?.asString ?: return
                val line = MpChatLine(
                    from = msg.get("from")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
                    text = text,
                    at = System.currentTimeMillis(),
                    system = msg.get("system")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
                )
                synchronized(stateLock) {
                    chatValue = (chatValue + line).takeLast(200)
                }
            }
            "start" -> {
                phaseValue = "playing"
                val lvl = msg.get("level")?.takeIf { it.isJsonPrimitive }?.asString
                if (!lvl.isNullOrEmpty()) roomLevelValue = lvl
                startCounterValue++
                setStatus("match starting\u2026")
            }
            "settle" -> {
                lastSettlementJson = msg.toString()
                val voided = msg.get("voided")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false
                if (voided) betErrorValue = "bet voided"
                else {
                    val losers = msg.getAsJsonArray("losers")
                    val iAmLoser = losers != null && losers.any { it.isJsonPrimitive && it.asString == pubkeyProvider() }
                    if (iAmLoser) {
                        val per = msg.get("perWinner")?.takeIf { it.isJsonPrimitive }?.asInt ?: 0
                        val winners = ArrayList<Pair<String, String>>()
                        msg.getAsJsonArray("winners")?.forEach { el ->
                            if (el.isJsonObject) {
                                val o = el.asJsonObject
                                val pk = o.get("pubkey")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                                val lud = o.get("lud16")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
                                if (pk.isNotEmpty()) winners.add(Pair(pk, lud))
                            }
                        }
                        betErrorValue = "paying $per sats to ${winners.size} winner(s)\u2026"
                        payBetWinners(winners, per) { result ->
                            betErrorValue = result ?: "paid $per sats per winner"
                        }
                    } else {
                        betErrorValue = "bet settled"
                    }
                }
            }
            "closed" -> {
                errorValue = "the host closed the room"
                phaseValue = "error"
                connectedValue = false
                stopTransport(sendBye = false, keepState = true)
            }
        }
    }

    private fun seenEvent(id: String): Boolean {
        if (id.isEmpty()) return true
        synchronized(seenEventIds) {
            if (seenEventIds.size > 2000) seenEventIds.clear()
            return seenEventIds.add(id)
        }
    }
}
