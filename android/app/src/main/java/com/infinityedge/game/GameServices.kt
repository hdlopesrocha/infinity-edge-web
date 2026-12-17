package com.infinityedge.game

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.provider.OpenableColumns
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.widget.EditText
import com.google.gson.JsonArray
import com.google.gson.JsonElement
import com.google.gson.JsonObject
import com.google.gson.JsonParser
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import java.net.URLEncoder
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/**
 * Native Android service layer behind the JNI bridge: Nostr identity (stored
 * with Android Keystore), NIP-04 DMs, public score profiles, NIP-47 Lightning
 * wallet, LNURL shop, relay room listing, WebSocket game transport (dedicated
 * C++ server), and native text input/clipboard helpers.
 *
 * All networking runs on background executors; the C++ UI polls [statusJson]
 * at repaint time and receives results through small static accessors.
 */
object GameServices {
    private const val DEFAULT_RELAYS = "wss://nos.lol,wss://relay.snort.social"
    private const val RC = "\u0001"

    private var appContext: Context? = null
    private var activity: Activity? = null
    private var secure: SecureStore? = null
    private val stateLock = Any()
    private val mainHandler = Handler(Looper.getMainLooper())
    private val executor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "ie-services").also { it.isDaemon = true }
    }

    private val http = OkHttpClient.Builder()
        .readTimeout(15, TimeUnit.SECONDS)
        .connectTimeout(12, TimeUnit.SECONDS)
        .build()
    private val netClient = OkHttpClient.Builder()
        .readTimeout(0, TimeUnit.MILLISECONDS)
        .pingInterval(20, TimeUnit.SECONDS)
        .connectTimeout(12, TimeUnit.SECONDS)
        .build()

    private var pool: RelayPool? = null
    @Volatile private var relayStatus: String = "offline"
    @Volatile private var relayList: List<String> = DEFAULT_RELAYS.split(',')

    // Identity
    @Volatile private var secretKey: ByteArray = ByteArray(0)
    @Volatile private var pubkeyHex: String = ""
    @Volatile private var npub: String = ""
    @Volatile private var nsec: String = ""
    @Volatile private var identityStatus: String = ""

    // Wallet / NWC
    private data class NwcConn(val walletPubkey: String, val relay: String, val secret: ByteArray, val lud16: String)
    @Volatile private var nwc: NwcConn? = null
    @Volatile private var walletPool: RelayPool? = null
    @Volatile private var walletSats: Long = -1
    @Volatile private var walletConnected: Boolean = false
    @Volatile private var walletStatus: String = ""
    @Volatile private var walletLud16: String = ""
    @Volatile private var walletInvoice: String = ""
    private val nwcPending = ConcurrentHashMap<String, CompletableFuture<JsonElement>>()

    // Shop
    private val ownedItems = LinkedHashSet<String>()
    @Volatile private var shopStatus: String = ""
    private val shopSeller: String get() = BuildConfig.SHOP_LUD16.trim()

    // Social
    private data class HighScore(val type: String, val label: String, val name: String, val owner: String, val value: String)
    private data class InboxMessage(val id: String, val from: String, val text: String, val created: Long)
    @Volatile private var socialStatus: String = ""
    @Volatile private var highScores: List<HighScore> = emptyList()
    @Volatile private var inbox: List<InboxMessage> = emptyList()
    private val dmSeen = HashSet<String>()

    // Lobby
    private val roomsByKey = LinkedHashMap<String, MpRoomInfo>()
    @Volatile private var roomMaxAgeHours: Int = 6
    @Volatile private var lobbyStatus: String = "offline"
    private val fetchIds = AtomicInteger(0)

    // Game server WebSocket transport
    @Volatile private var netSocket: WebSocket? = null
    @Volatile private var netOpen: Boolean = false
    @Volatile private var netError: String = ""
    @Volatile private var netStatus: String = "idle"
    private val netQueue = ConcurrentLinkedQueue<ByteArray>()
    private var mpClient: MpClient? = null
    private var voiceChat: VoiceChat? = null

    // Android text prompt
    @Volatile private var promptResult: String? = null
    @Volatile private var promptPending: Boolean = false

    // ------------------------------------------------------------------ init
    @JvmStatic
    fun init(ctx: Context) {
        if (appContext != null) return
        appContext = ctx.applicationContext
        secure = SecureStore(ctx.applicationContext)
        loadIdentity()
        loadOwned()
        loadNwc()
        val prefs = try { ctx.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE) } catch (_: Exception) { null }
        val relays = try {
            prefs?.getString("relays", DEFAULT_RELAYS) ?: DEFAULT_RELAYS
        } catch (_: Exception) { DEFAULT_RELAYS }
        roomMaxAgeHours = prefs?.getInt("mpMaxAgeHours", 6)?.takeIf { it in listOf(1, 3, 6, 12, 24) } ?: 6
        relayList = relays.split(',').map { it.trim() }.filter { it.isNotEmpty() }
            .ifEmpty { DEFAULT_RELAYS.split(',') }
        val p = RelayPool(relayList)
        pool = p
        val vc = VoiceChat(ctx.applicationContext)
        voiceChat = vc
        mpClient = MpClient(
            poolProvider = { pool },
            secretKeyProvider = { secretKey },
            pubkeyProvider = { pubkeyHex },
            nameProvider = { currentName() },
            lud16Provider = { walletLud16.ifEmpty { nwc?.lud16 ?: "" } },
            enqueueNetFrame = { frame -> netQueue.add(frame) },
            voice = vc,
            log = { msg -> android.util.Log.i("InfinityEdge", msg) },
            payBetWinners = { winners, perWinner, done ->
                executor.execute {
                    val res = payBetWinnersBlocking(winners, perWinner)
                    done(res)
                }
            },
        )
        p.start()
        p.subscribeRooms()
        p.subscribeDms()
        val saved = nwc
        if (saved != null) {
            executor.execute { refreshWalletBlocking() }
        }
        executor.execute {
            val ok = p.waitOpen(8000)
            relayStatus = if (ok) p.statusText else (p.statusText)
            synchronized(stateLock) {
                lobbyStatus = "${roomsByKey.size} listed · $relayStatus"
            }
        }
    }

    @JvmStatic
    fun attachActivity(act: Activity) {
        activity = act
        if (appContext == null) init(act)
    }

    private fun loadIdentity() {
        val store = secure ?: return
        val savedHex = store.get("nostr_sk")
        var sk: ByteArray? = savedHex?.takeIf { Regex("^[0-9a-fA-F]{64}$").matches(it) }?.let { NostrCrypto.hexDecode(it) }
            ?.takeIf { NostrCrypto.validSecretKey(it) }
        if (sk == null) {
            do { sk = NostrCrypto.randomBytes(32) } while (!NostrCrypto.validSecretKey(sk))
            store.put("nostr_sk", NostrCrypto.hexEncode(sk))
        }
        applyIdentity(sk)
    }

    private fun applyIdentity(sk: ByteArray) {
        secretKey = sk
        val pk = NostrCrypto.schnorrPubkey(sk)
        pubkeyHex = NostrCrypto.hexEncode(pk)
        npub = NostrCrypto.npubEncode(pk)
        nsec = NostrCrypto.nsecEncode(sk)
    }

    private fun loadOwned() {
        try {
            val raw = appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)?.getString("ownedItems", null)
            if (raw != null) {
                val arr = JsonParser.parseString(raw).asJsonArray
                synchronized(stateLock) {
                    ownedItems.clear()
                    for (el in arr) if (el.isJsonPrimitive) ownedItems.add(el.asString)
                }
            }
        } catch (_: Exception) { }
    }

    private fun saveOwned() {
        val arr = JsonArray()
        synchronized(stateLock) { for (id in ownedItems) arr.add(id) }
        appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)?.edit()?.putString("ownedItems", arr.toString())?.apply()
    }

    private fun loadNwc() {
        val saved = secure?.get("nwc_uri") ?: return
        val conn = parseNwcUri(saved)
        if (conn != null) {
            nwc = conn
            walletConnected = true
            walletStatus = "wallet linked"
            walletLud16 = conn.lud16
        } else {
            secure?.remove("nwc_uri")
        }
    }

    // ----------------------------------------------------------- relay helpers
    private fun RelayPool.subscribeRooms() {
        // Fetch the widest selectable age window; the lobby filters locally.
        val since = System.currentTimeMillis() / 1000 - 24 * 3600 - 600
        val filter = JsonObject().apply {
            val kinds = JsonArray(); kinds.add(NostrCrypto.KIND_ROOM); kinds.add(NostrCrypto.KIND_DELETE)
            add("kinds", kinds)
            add("#p", JsonArray().apply { add(NostrCrypto.ROOM_BOARD_PUBKEY) })
            addProperty("since", since)
            addProperty("limit", 200)
        }
        subscribe("mp-rooms", listOf(filter), { evt, relay ->
            handleRoomEvent(evt, relay)
        }, { relay -> updateLobbyStatus(relay) })
    }

    private fun RelayPool.subscribeDms() {
        val filter = JsonObject().apply {
            add("kinds", JsonArray().apply { add(NostrCrypto.KIND_DM) })
            add("#p", JsonArray().apply { add(pubkeyHex) })
            addProperty("limit", 100)
        }
        subscribe("mp-dm-live", listOf(filter), { evt, _ ->
            handleDmLive(evt)
        })
    }

    private fun updateLobbyStatus(relay: String? = null) {
        relayStatus = pool?.statusText ?: "offline"
        synchronized(stateLock) {
            lobbyStatus = "${roomsByKey.size} listed · $relayStatus"
        }
    }

    private fun handleRoomEvent(evt: NostrCrypto.Event, relay: String) {
        if (evt.kind == NostrCrypto.KIND_DELETE) {
            for (tag in evt.tags) {
                if (tag.size >= 2 && tag[0] == "a") {
                    val parts = tag[1].split(':')
                    if (parts.size == 3 && parts[0] == NostrCrypto.KIND_ROOM.toString() && parts[1] == evt.pubkey) {
                        synchronized(stateLock) { roomsByKey.remove("${parts[1]}:${parts[2]}") }
                    }
                }
            }
            updateLobbyStatus(relay)
            return
        }
        if (evt.kind != NostrCrypto.KIND_ROOM) return
        if (!evt.tagValues("p").contains(NostrCrypto.ROOM_BOARD_PUBKEY)) return
        val id = evt.tagValue("d") ?: return
        val exp = evt.tagValue("expiration")
        if (exp != null && exp.toLongOrNull()?.let { it > 0 && it * 1000 < System.currentTimeMillis() } == true) return
        val content = try { JsonParser.parseString(evt.content).asJsonObject } catch (_: Exception) { return }
        if (content.get("v")?.asInt != 1) return
        val game = content.get("game")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val title = content.get("title")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val host = content.get("host")?.takeIf { it.isJsonPrimitive }?.asString ?: return
        val ice = ArrayList<String>()
        content.getAsJsonArray("ice")?.forEach { if (it.isJsonPrimitive) ice.add(it.asString) }
        val certObj = content.get("cert")?.takeIf { it.isJsonObject }?.asJsonObject
        val certKey = certObj?.get("key")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        val salt = content.get("salt")?.takeIf { it.isJsonPrimitive }?.asString ?: ""
        val pwFlag = content.get("pw")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false
        val room = MpRoomInfo(
            id = id,
            hostPubkey = evt.pubkey,
            host = host,
            game = game,
            type = content.get("type")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
            title = title,
            players = (content.get("players")?.takeIf { it.isJsonPrimitive }?.asInt ?: 1).coerceAtLeast(1),
            maxPlayers = (content.get("max")?.takeIf { it.isJsonPrimitive }?.asInt ?: 8).coerceAtLeast(2),
            created = content.get("created")?.takeIf { it.isJsonPrimitive }?.asLong ?: evt.created_at,
            updated = evt.created_at,
            ice = ice,
            certKey = certKey,
            certCreated = certObj?.get("created")?.takeIf { it.isJsonPrimitive }?.asLong ?: 0,
            certExpires = certObj?.get("expires")?.takeIf { it.isJsonPrimitive }?.asLong ?: 0,
            certSig = certObj?.get("sig")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
            srv = content.get("srv")?.takeIf { it.isJsonPrimitive }?.asBoolean ?: false,
            protectedRoom = pwFlag && salt.isNotEmpty(),
            salt = salt,
            sid = content.get("sid")?.takeIf { it.isJsonPrimitive }?.asString ?: "",
            eventId = evt.id,
            raw = evt,
        )
        val key = "${evt.pubkey}:$id"
        synchronized(stateLock) {
            val known = roomsByKey[key]
            if (known == null || known.updated <= room.updated) roomsByKey[key] = room
        }
        updateLobbyStatus(relay)
    }

    private fun handleDmLive(evt: NostrCrypto.Event) {
        if (evt.kind != NostrCrypto.KIND_DM) return
        if (!evt.tagValues("p").contains(pubkeyHex)) return
        if (!NostrCrypto.verifyEvent(evt)) return
        val plain = NostrCrypto.nip04Decrypt(secretKey, evt.pubkey, evt.content) ?: return
        if (mpClient?.onDm(evt.id, evt.pubkey, plain) == true) return
        addInbox(InboxMessage(evt.id, evt.pubkey, plain, evt.created_at))
    }

    private fun addInbox(msg: InboxMessage) {
        synchronized(stateLock) {
            if (!dmSeen.add(msg.id)) return
            if (dmSeen.size > 2000) dmSeen.clear()
            inbox = (listOf(msg) + inbox).sortedWith(compareByDescending<InboxMessage> { it.created }.thenBy { it.id }).take(50)
        }
    }

    private fun fetchEvents(filters: List<JsonObject>, waitMs: Long, verify: Boolean = true): List<NostrCrypto.Event> {
        val p = pool ?: return emptyList()
        if (!p.waitOpen(3000)) return emptyList()
        val id = "ie-fetch-${fetchIds.incrementAndGet()}"
        val out = ArrayList<NostrCrypto.Event>()
        val latch = java.util.concurrent.CountDownLatch(1)
        p.subscribe(id, filters, { evt, _ ->
            if (!verify || NostrCrypto.verifyEvent(evt)) synchronized(out) { out.add(evt) }
        }, { latch.countDown() })
        try {
            // Wait for the first EOSE, then a small grace for slower relays.
            if (latch.await(waitMs, TimeUnit.MILLISECONDS)) Thread.sleep(250)
        } catch (_: InterruptedException) { Thread.currentThread().interrupt() }
        p.unsubscribe(id)
        synchronized(out) { return out.toList() }
    }

    // -------------------------------------------------------------- identity
    @JvmStatic
    fun statusJson(): String {
        val o = JsonObject()
        val rooms: List<MpRoomInfo>
        val owned: List<String>
        val scores = highScores
        val msgs = inbox
        val cutoff = System.currentTimeMillis() / 1000 - roomMaxAgeHours * 3600L
        synchronized(stateLock) {
            rooms = roomsByKey.values.filter { it.created >= cutoff || it.hostPubkey == pubkeyHex }
                .sortedWith(compareBy<MpRoomInfo> { if (it.hostPubkey == pubkeyHex) 0 else 1 }.thenByDescending { it.created })
            owned = ownedItems.toList()
        }
        o.addProperty("identityNpub", npub)
        o.addProperty("identityPubkey", pubkeyHex)
        o.addProperty("identityStatus", identityStatus)
        o.addProperty("relays", relayList.joinToString(","))
        o.addProperty("walletConnected", walletConnected)
        o.addProperty("sats", walletSats)
        o.addProperty("walletStatus", walletStatus)
        o.addProperty("walletLud16", walletLud16)
        o.addProperty("invoice", walletInvoice)
        val prefs = appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)
        val musicName = prefs?.getString("music_name", "") ?: ""
        val musicPath = prefs?.getString("music_path", "") ?: ""
        o.addProperty("musicName", musicName)
        o.addProperty("hasCustomMusic", musicPath.isNotEmpty() && java.io.File(musicPath).exists())
        o.addProperty("shopStatus", shopStatus)
        o.addProperty("shopSeller", shopSeller)
        val oa = JsonArray(); for (id in owned) oa.add(id); o.add("ownedItems", oa)
        o.addProperty("socialStatus", socialStatus)
        val sa = JsonArray()
        for (s in scores) {
            sa.add(JsonObject().apply {
                addProperty("type", s.type); addProperty("label", s.label); addProperty("name", s.name)
                addProperty("owner", s.owner); addProperty("value", s.value)
            })
        }
        o.add("highScores", sa)
        val ia = JsonArray()
        for (m in msgs) {
            ia.add(JsonObject().apply {
                addProperty("id", m.id); addProperty("from", m.from); addProperty("short", NostrCrypto.shortNpub(m.from))
                addProperty("text", m.text); addProperty("created", m.created)
            })
        }
        o.add("inbox", ia)
        o.addProperty("lobbyStatus", lobbyStatus)
        o.addProperty("mpMaxAgeHours", roomMaxAgeHours)
        o.addProperty("relayStatus", relayStatus)
        val ra = JsonArray()
        for (r in rooms) {
            ra.add(JsonObject().apply {
                addProperty("key", "${r.hostPubkey}:${r.id}")
                addProperty("id", r.id); addProperty("hostPubkey", r.hostPubkey); addProperty("host", r.host)
                addProperty("game", r.game); addProperty("type", r.type); addProperty("title", r.title)
                addProperty("players", r.players); addProperty("max", r.maxPlayers)
                addProperty("created", r.created); addProperty("srv", r.srv); addProperty("protected", r.protectedRoom)
            })
        }
        o.add("rooms", ra)
        o.addProperty("netOpen", netOpen)
        o.addProperty("netError", netError)
        o.addProperty("netStatus", netStatus)
        val mp = mpClient
        if (mp != null) mp.appendStatus(o)
        return o.toString()
    }

    @JvmStatic
    fun identityNsec(): String = nsec

    @JvmStatic
    fun importIdentity(input: String): Boolean {
        val s = input.trim()
        var sk: ByteArray? = null
        if (Regex("^[0-9a-fA-F]{64}$").matches(s)) {
            val cand = NostrCrypto.hexDecode(s)
            if (NostrCrypto.validSecretKey(cand)) sk = cand
        } else if (s.lowercase().startsWith("nsec1")) {
            val cand = NostrCrypto.nsecDecode(s)
            if (cand != null && NostrCrypto.validSecretKey(cand)) sk = cand
        }
        if (sk == null) {
            identityStatus = "invalid nsec or hex key"
            return false
        }
        applyIdentity(sk)
        secure?.put("nostr_sk", NostrCrypto.hexEncode(sk))
        identityStatus = "identity imported"
        val p = pool
        if (p != null) {
            // Restore the room subscription (PUBKEY-dependent filters are DMs).
            p.unsubscribe("mp-dm-live")
            p.subscribeDms()
        }
        return true
    }

    @JvmStatic
    fun copyNpub(): Boolean = copyText(npub)

    @JvmStatic
    fun copyNsec(): Boolean = copyText(nsec)

    private fun copyText(text: String): Boolean {
        val ctx = appContext ?: return false
        mainHandler.post {
            try {
                val cm = ctx.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                cm.setPrimaryClip(ClipData.newPlainText("Infinity Edge", text))
            } catch (_: Exception) { }
        }
        return true
    }

    @JvmStatic
    fun setIdentityStatus(text: String) { identityStatus = text }

    // ---------------------------------------------------------------- wallet
    private fun parseNwcUri(uri: String): NwcConn? {
        val m = Regex("^nostr\\+walletconnect://([0-9a-fA-F]{64})\\?(.+)$").find(uri.trim()) ?: return null
        val walletPubkey = m.groupValues[1].lowercase()
        val params = HashMap<String, String>()
        for (part in m.groupValues[2].split('&')) {
            val eq = part.indexOf('=')
            if (eq <= 0) continue
            val key = java.net.URLDecoder.decode(part.substring(0, eq), "UTF-8")
            val value = java.net.URLDecoder.decode(part.substring(eq + 1), "UTF-8")
            params[key] = value
        }
        val relay = params["relay"] ?: return null
        val secretHex = params["secret"] ?: return null
        if (relay.isEmpty() || !Regex("^[0-9a-fA-F]{64}$").matches(secretHex)) return null
        val secret = NostrCrypto.hexDecode(secretHex)
        if (!NostrCrypto.validSecretKey(secret)) return null
        val lud16 = params["lud16"] ?: params["lightning"] ?: ""
        return NwcConn(walletPubkey, relay, secret, lud16)
    }

    @JvmStatic
    fun walletConnect(uri: String): Boolean {
        val conn = parseNwcUri(uri) ?: run {
            walletStatus = "that does not look like a nostr+walletconnect:// URI"
            return false
        }
        walletDisconnectInternal(false)
        nwc = conn
        walletConnected = true
        walletStatus = "wallet linked — reading balance…"
        walletLud16 = conn.lud16
        walletSats = -1
        secure?.put("nwc_uri", uri.trim())
        executor.execute { refreshWalletBlocking() }
        return true
    }

    @JvmStatic
    fun walletDisconnect() {
        walletDisconnectInternal(true)
        walletStatus = "wallet unlinked"
    }

    private fun walletDisconnectInternal(clearStored: Boolean) {
        walletPool?.close()
        walletPool = null
        for (f in nwcPending.values) f.completeExceptionally(RuntimeException("wallet disconnected"))
        nwcPending.clear()
        nwc = null
        walletConnected = false
        walletSats = -1
        if (clearStored) secure?.remove("nwc_uri")
    }

    @JvmStatic
    fun walletRefresh() {
        executor.execute { refreshWalletBlocking() }
    }

    private fun ensureWalletRelay(conn: NwcConn): RelayPool? {
        val existing = walletPool
        if (existing != null && existing.urls.contains(conn.relay)) return existing
        existing?.close()
        val p = RelayPool(listOf(conn.relay))
        walletPool = p
        val nwcPub = NostrCrypto.hexEncode(NostrCrypto.schnorrPubkey(conn.secret))
        val filter = JsonObject().apply {
            add("kinds", JsonArray().apply { add(NostrCrypto.KIND_NWC_RESPONSE) })
            add("#p", JsonArray().apply { add(nwcPub) })
        }
        p.subscribe("nwc", listOf(filter), { evt, _ -> onNwcResponse(conn, evt) })
        p.start()
        if (!p.waitOpen(8000)) {
            p.close()
            walletPool = null
            return null
        }
        return p
    }

    private fun onNwcResponse(conn: NwcConn, evt: NostrCrypto.Event) {
        if (evt.kind != NostrCrypto.KIND_NWC_RESPONSE) return
        if (evt.pubkey.lowercase() != conn.walletPubkey) return
        if (!NostrCrypto.verifyEvent(evt)) return
        val reqId = evt.tagValue("e") ?: return
        val pending = nwcPending.remove(reqId) ?: return
        val plain = NostrCrypto.nip04Decrypt(conn.secret, conn.walletPubkey, evt.content)
        if (plain == null) {
            pending.completeExceptionally(RuntimeException("wallet response could not be decrypted"))
            return
        }
        try {
            val body = JsonParser.parseString(plain).asJsonObject
            val err = body.get("error")
            if (err != null && !err.isJsonNull) {
                val msg = err.takeIf { it.isJsonObject }?.asJsonObject?.get("message")?.takeIf { it.isJsonPrimitive }?.asString
                    ?: err.takeIf { it.isJsonObject }?.asJsonObject?.get("code")?.takeIf { it.isJsonPrimitive }?.asString
                    ?: "wallet error"
                pending.completeExceptionally(RuntimeException(msg))
            } else {
                pending.complete(body.get("result") ?: JsonObject())
            }
        } catch (e: Exception) {
            pending.completeExceptionally(RuntimeException("malformed wallet response"))
        }
    }

    private fun nwcRequest(conn: NwcConn, method: String, params: JsonObject, timeoutSec: Long = 20): JsonElement {
        val p = ensureWalletRelay(conn) ?: throw RuntimeException("wallet relay unreachable")
        val content = NostrCrypto.nip04Encrypt(conn.secret, conn.walletPubkey, JsonObject().apply {
            addProperty("method", method)
            add("params", params)
        }.toString())
        val evt = NostrCrypto.signEvent(NostrCrypto.KIND_NWC_REQUEST, listOf(listOf("p", conn.walletPubkey)), content, conn.secret)
        val fut = CompletableFuture<JsonElement>()
        nwcPending[evt.id] = fut
        if (!p.publish(evt)) {
            nwcPending.remove(evt.id)
            throw RuntimeException("wallet relay unreachable")
        }
        try {
            return fut.get(timeoutSec, TimeUnit.SECONDS)
        } catch (e: java.util.concurrent.TimeoutException) {
            nwcPending.remove(evt.id)
            throw RuntimeException("wallet did not answer")
        } catch (e: java.util.concurrent.ExecutionException) {
            throw RuntimeException(e.cause?.message ?: "wallet error")
        }
    }

    private fun refreshWalletBlocking() {
        val conn = nwc
        if (conn == null) {
            walletSats = -1
            return
        }
        try {
            val res = nwcRequest(conn, "get_balance", JsonObject())
            val balance = res.takeIf { it.isJsonObject }?.asJsonObject?.get("balance")?.takeIf { it.isJsonPrimitive }?.asLong
            walletSats = if (balance != null) balance / 1000 else -1
            if (balance == null) walletStatus = "wallet did not answer" else walletStatus = ""
            walletConnected = true
        } catch (e: Exception) {
            walletSats = -1
            walletStatus = e.message?.take(120) ?: "wallet did not answer"
        }
    }

    private fun payInvoiceBlocking(conn: NwcConn, invoice: String): Boolean {
        val res = nwcRequest(conn, "pay_invoice", JsonObject().apply { addProperty("invoice", invoice) })
        val preimage = res.takeIf { it.isJsonObject }?.asJsonObject?.get("preimage")?.takeIf { it.isJsonPrimitive }?.asString
        walletStatus = ""
        return preimage != null
    }

    private fun payBetWinnersBlocking(winners: List<Pair<String, String>>, perWinner: Int): String? {
        val conn = nwc
        if (conn == null || !walletConnected) return "connect a Lightning wallet to pay the bet"
        if (perWinner <= 0) return null
        var paid = 0
        for ((_, lud16) in winners) {
            if (lud16.isEmpty()) continue
            val invoice = try { lnurlPayInvoice(lud16, perWinner, "Infinity Edge bet") } catch (_: Exception) { null }
            if (invoice == null) continue
            try {
                if (payInvoiceBlocking(conn, invoice)) paid++
            } catch (_: Exception) { }
        }
        return if (paid > 0) "paid $paid winner(s) $perWinner sats" else "could not pay the bet"
    }

    // ------------------------------------------------------------------ shop
    private fun shopItem(id: String): Pair<String, Int>? = when (id) {
        "sniper" -> Pair("Sniper", 300)
        "oracle" -> Pair("Oracle", 750)
        "deadeye" -> Pair("Deadeye", 1500)
        else -> null
    }

    @JvmStatic
    fun shopPurchase(id: String) {
        val item = shopItem(id)
        if (item == null) { shopStatus = "unknown item"; return }
        synchronized(stateLock) { if (ownedItems.contains(id)) { shopStatus = "$id already owned"; return } }
        executor.execute { purchaseBlocking(id, item) }
    }

    private fun purchaseBlocking(id: String, item: Pair<String, Int>) {
        val conn = nwc
        if (conn == null || !walletConnected) {
            shopStatus = "link a Lightning wallet first"
            return
        }
        val seller = shopSeller
        if (seller.isEmpty()) {
            shopStatus = "the shop has no seller address configured"
            return
        }
        if (walletSats >= 0 && walletSats < item.second) {
            shopStatus = "need ${item.second} sats"
            return
        }
        shopStatus = "requesting invoice…"
        val invoice = try { lnurlPayInvoice(seller, item.second, "Infinity Edge: ${item.first}") } catch (_: Exception) { null }
        if (invoice == null) {
            shopStatus = "the seller did not return an invoice"
            return
        }
        shopStatus = "paying invoice…"
        try {
            if (!payInvoiceBlocking(conn, invoice)) {
                shopStatus = "payment failed"
                return
            }
        } catch (e: Exception) {
            shopStatus = e.message?.take(120) ?: "payment failed"
            walletStatus = shopStatus
            return
        }
        synchronized(stateLock) { ownedItems.add(id) }
        saveOwned()
        shopStatus = "$id unlocked"
        refreshWalletBlocking()
    }

    @JvmStatic
    fun shopClearOwnership() {
        synchronized(stateLock) { ownedItems.clear() }
        saveOwned()
        shopStatus = "owned presets cleared"
    }

    private fun lnurlPayInvoice(lud16: String, amountSats: Int, comment: String): String? {
        val parts = lud16.split('@')
        if (parts.size != 2 || parts[0].isEmpty() || parts[1].isEmpty()) return null
        val msats = maxOf(1000, amountSats * 1000)
        val metaUrl = "https://${parts[1]}/.well-known/lnurlp/${URLEncoder.encode(parts[0], "UTF-8")}"
        val metaBody = httpGet(metaUrl) ?: return null
        val meta = try { JsonParser.parseString(metaBody).asJsonObject } catch (_: Exception) { return null }
        val callback = meta.get("callback")?.takeIf { it.isJsonPrimitive }?.asString ?: return null
        val commentAllowed = meta.get("commentAllowed")?.takeIf { it.isJsonPrimitive }?.asInt ?: 0
        val sep = if (callback.contains('?')) "&" else "?"
        var url = "$callback${sep}amount=$msats"
        if (comment.isNotEmpty() && comment.length <= commentAllowed) {
            url += "&comment=" + URLEncoder.encode(comment, "UTF-8")
        }
        val body = httpGet(url) ?: return null
        return try {
            val res = JsonParser.parseString(body).asJsonObject
            res.get("pr")?.takeIf { it.isJsonPrimitive }?.asString
        } catch (_: Exception) { null }
    }

    private fun httpGet(url: String): String? {
        return try {
            val req = Request.Builder().url(url).header("User-Agent", "InfinityEdge-Android/1.1").build()
            http.newCall(req).execute().use { resp ->
                if (!resp.isSuccessful) null else resp.body?.string()
            }
        } catch (_: Exception) { null }
    }

    // ---------------------------------------------------------------- social
    @JvmStatic
    fun socialRefresh() {
        socialStatus = "loading…"
        executor.execute { socialRefreshBlocking() }
    }

    private fun socialRefreshBlocking() {
        rememberRelays()
        val scoreEvents = fetchEvents(listOf(JsonObject().apply {
            add("kinds", JsonArray().apply { add(NostrCrypto.KIND_SCORES) })
            add("#d", JsonArray().apply { add(NostrCrypto.SCORES_D) })
            addProperty("limit", 500)
        }), 4000)
        val newest = HashMap<String, NostrCrypto.Event>()
        for (evt in scoreEvents) {
            if (evt.kind != NostrCrypto.KIND_SCORES) continue
            val prev = newest[evt.pubkey]
            if (prev == null || evt.created_at > prev.created_at) newest[evt.pubkey] = evt
        }
        data class Best(val owner: String, val run: NostrCrypto.ProfileScore)
        val best = HashMap<String, Best>()
        for ((pub, evt) in newest) {
            val runs = NostrCrypto.parseScoreProfile(evt.content) ?: continue
            for (run in runs) {
                val cur = best[run.type]
                if (cur == null || NostrCrypto.isBetterRun(run, cur.run)) best[run.type] = Best(pub, run)
            }
        }
        val labels = mapOf("TT" to "TIME TRIAL", "CTF" to "CAPTURE THE FLAG", "KOTS" to "KING OF THE SYSTEM", "SURV" to "SURVIVAL")
        val out = ArrayList<HighScore>()
        for (type in listOf("TT", "CTF", "KOTS", "SURV")) {
            val b = best[type] ?: continue
            val r = b.run
            val value = when (type) {
                "TT" -> String.format(java.util.Locale.US, "%.2f s", r.timeMs / 1000.0)
                "CTF" -> "${r.points} capture${if (r.points == 1) "" else "s"}"
                "KOTS" -> {
                    val total = maxOf(0, r.score / 1000)
                    "${total / 60}:${String.format(java.util.Locale.US, "%02d", total % 60)} on the hill"
                }
                else -> "${r.score} kill${if (r.score == 1) "" else "s"}"
            }
            out.add(HighScore(type, labels[type] ?: type, r.name, b.owner, value))
        }
        highScores = out

        val dmEvents = fetchEvents(listOf(JsonObject().apply {
            add("kinds", JsonArray().apply { add(NostrCrypto.KIND_DM) })
            add("#p", JsonArray().apply { add(pubkeyHex) })
            addProperty("limit", 500)
        }), 3500)
        val nowInbox = ArrayList<InboxMessage>()
        for (evt in dmEvents) {
            if (evt.kind != NostrCrypto.KIND_DM) continue
            if (!evt.tagValues("p").contains(pubkeyHex)) continue
            val plain = NostrCrypto.nip04Decrypt(secretKey, evt.pubkey, evt.content) ?: continue
            nowInbox.add(InboxMessage(evt.id, evt.pubkey, plain, evt.created_at))
        }
        synchronized(stateLock) {
            val merged = LinkedHashMap<String, InboxMessage>()
            for (m in inbox) merged[m.id] = m
            for (m in nowInbox) merged[m.id] = m
            inbox = merged.values.sortedWith(compareByDescending<InboxMessage> { it.created }.thenBy { it.id }).take(50)
            for (m in inbox) dmSeen.add(m.id)
        }
        socialStatus = ""
    }

    @JvmStatic
    fun socialSend(toInput: String, bodyInput: String) {
        val to = NostrCrypto.pubkeyHexFromInput(toInput)
        if (to == null) { socialStatus = "enter a valid npub or hex key"; return }
        val body = bodyInput.trim()
        if (body.isEmpty()) { socialStatus = "type a message first"; return }
        socialStatus = "sending…"
        executor.execute {
            rememberRelays()
            try {
                val content = NostrCrypto.nip04Encrypt(secretKey, to, body.take(200))
                val evt = NostrCrypto.signEvent(NostrCrypto.KIND_DM, listOf(listOf("p", to)), content, secretKey)
                val p = pool
                val ok = p != null && p.publish(evt)
                if (ok) {
                    socialStatus = "sent"
                    if (to == pubkeyHex) addInbox(InboxMessage(evt.id, pubkeyHex, body.take(200), evt.created_at))
                } else {
                    socialStatus = "send failed: no relay"
                }
            } catch (e: Exception) {
                socialStatus = "send failed: ${e.message?.take(100)}"
            }
        }
    }

    @JvmStatic
    fun publishScore(type: String, save: String, name: String, points: Int, timeMs: Int, score: Int) {
        executor.execute {
            try {
                rememberRelays()
                val mine = fetchEvents(listOf(JsonObject().apply {
                    add("kinds", JsonArray().apply { add(NostrCrypto.KIND_SCORES) })
                    add("authors", JsonArray().apply { add(pubkeyHex) })
                    add("#d", JsonArray().apply { add(NostrCrypto.SCORES_D) })
                    addProperty("limit", 20)
                }), 2500)
                val newest = mine.maxByOrNull { it.created_at }
                val existing = newest?.let { NostrCrypto.parseScoreProfile(it.content) } ?: emptyList()
                val run = NostrCrypto.ProfileScore(type, save, name, points, timeMs.toLong(), score, true, System.currentTimeMillis() / 1000)
                val merged = NostrCrypto.mergeScores(existing, listOf(run))
                val evt = NostrCrypto.signEvent(
                    NostrCrypto.KIND_SCORES,
                    listOf(listOf("d", NostrCrypto.SCORES_D)),
                    NostrCrypto.scoreProfileJson(merged),
                    secretKey,
                )
                pool?.publish(evt)
            } catch (e: Exception) {
                android.util.Log.w("InfinityEdge", "publishScore: ${e.message}")
            }
        }
    }

    private fun rememberRelays() {
        // Keep the relay status fresh for the lobby/social header.
        relayStatus = pool?.statusText ?: relayStatus
        synchronized(stateLock) { lobbyStatus = "${roomsByKey.size} listed · $relayStatus" }
    }

    @JvmStatic
    fun lobbyDeleteRoom(hostPubkey: String, id: String) {
        if (hostPubkey != pubkeyHex) return
        executor.execute {
            val evt = NostrCrypto.signEvent(
                NostrCrypto.KIND_DELETE,
                listOf(
                    listOf("a", "${NostrCrypto.KIND_ROOM}:$hostPubkey:$id"),
                    listOf("k", NostrCrypto.KIND_ROOM.toString()),
                    listOf("p", NostrCrypto.ROOM_BOARD_PUBKEY),
                ),
                "room closed",
                secretKey,
            )
            pool?.publish(evt)
            synchronized(stateLock) { roomsByKey.remove("$hostPubkey:$id") }
            updateLobbyStatus()
        }
    }

    @JvmStatic
    fun relaysText(): String = relayList.joinToString(",")

    @JvmStatic
    fun setRelays(csv: String): Boolean {
        val clean = csv.split(',').map { it.trim() }.filter { it.startsWith("ws://") || it.startsWith("wss://") }.distinct()
        if (clean.isEmpty()) return false
        relayList = clean
        appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)?.edit()
            ?.putString("relays", clean.joinToString(","))?.apply()
        pool?.close()
        val p = RelayPool(clean)
        pool = p
        p.start()
        synchronized(stateLock) { roomsByKey.clear() }
        p.subscribeRooms()
        p.subscribeDms()
        relayStatus = "connecting"
        lobbyStatus = "0 listed · connecting"
        executor.execute {
            val ok = p.waitOpen(8000)
            relayStatus = p.statusText
            synchronized(stateLock) { lobbyStatus = "${roomsByKey.size} listed · $relayStatus" }
            if (ok) socialRefreshBlocking()
        }
        return true
    }

    @JvmStatic
    fun walletMakeInvoice(amountSats: Int) {
        if (amountSats <= 0) { walletStatus = "enter a positive amount"; return }
        executor.execute {
            val conn = nwc
            if (conn == null || !walletConnected) {
                walletStatus = "link a Lightning wallet first"
                return@execute
            }
            try {
                val res = nwcRequest(conn, "make_invoice", JsonObject().apply {
                    addProperty("amount", amountSats * 1000)
                    addProperty("description", "Infinity Edge")
                })
                val inv = res.takeIf { it.isJsonObject }?.asJsonObject?.get("invoice")
                    ?.takeIf { it.isJsonPrimitive }?.asString
                if (!inv.isNullOrEmpty()) {
                    walletInvoice = inv
                    copyText(inv)
                    walletStatus = "invoice copied ($amountSats sats)"
                } else {
                    walletStatus = "wallet did not return an invoice"
                }
            } catch (e: Exception) {
                walletStatus = e.message?.take(120) ?: "invoice failed"
            }
        }
    }

    @JvmStatic
    fun resetWalletInvoice() { walletInvoice = "" }

    // ---------------------------------------------------------- custom music
    const val REQ_PICK_MUSIC = 4101

    @JvmStatic
    fun pickMusicFile() {
        val act = activity
        if (act == null) { return }
        mainHandler.post {
            try {
                val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "audio/*"
                }
                act.startActivityForResult(intent, REQ_PICK_MUSIC)
            } catch (e: Exception) {
                android.util.Log.w("InfinityEdge", "music picker failed: ${e.message}")
            }
        }
    }

    @JvmStatic
    fun resetMusicFile() {
        val ctx = appContext ?: return
        val prefs = ctx.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)
        val oldPath = prefs.getString("music_path", "")
        prefs.edit().remove("music_path").remove("music_name").apply()
        if (!oldPath.isNullOrEmpty()) runCatching { java.io.File(oldPath).delete() }
        mainHandler.post { AudioEngine.reloadMusic() }
    }

    /** Called from MainActivity.onActivityResult for the custom soundtrack picker. */
    @JvmStatic
    fun onActivityResult(requestCode: Int, resultCode: Int, uri: Uri?) {
        if (requestCode != REQ_PICK_MUSIC || resultCode != Activity.RESULT_OK || uri == null) return
        val ctx = appContext ?: return
        executor.execute {
            try {
                var displayName = "Custom soundtrack"
                try {
                    ctx.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                        if (c.moveToFirst()) {
                            val idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                            if (idx >= 0) displayName = c.getString(idx) ?: displayName
                        }
                    }
                } catch (_: Exception) { }
                val dot = displayName.lastIndexOf('.')
                val ext = if (dot >= 0) displayName.substring(dot).take(8).filter { it.isLetterOrDigit() || it == '.' } else ".mp3"
                val dest = java.io.File(ctx.filesDir, "ie_custom_music${ext.ifEmpty { ".mp3" }}")
                for (f in ctx.filesDir.listFiles() ?: emptyArray()) {
                    if (f.name.startsWith("ie_custom_music") && f.absolutePath != dest.absolutePath) f.delete()
                }
                ctx.contentResolver.openInputStream(uri)?.use { input ->
                    dest.outputStream().use { output -> input.copyTo(output) }
                } ?: throw RuntimeException("cannot open selected file")
                if (dest.length() <= 0L) throw RuntimeException("empty audio file")
                ctx.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE).edit()
                    .putString("music_path", dest.absolutePath)
                    .putString("music_name", displayName.take(120))
                    .apply()
                android.util.Log.i("InfinityEdge", "custom music saved: $displayName (${dest.length()} bytes)")
                mainHandler.post { AudioEngine.reloadMusic() }
            } catch (e: Exception) {
                android.util.Log.w("InfinityEdge", "custom music failed: ${e.message}")
            }
        }
    }

    @JvmStatic
    fun mpSetMaxAge(hours: Int) {
        val allowed = listOf(1, 3, 6, 12, 24)
        if (hours !in allowed) return
        roomMaxAgeHours = hours
        appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)?.edit()
            ?.putInt("mpMaxAgeHours", hours)?.apply()
        updateLobbyStatus()
    }

    @JvmStatic
    fun lobbyRefresh() {
        val p = pool ?: return
        executor.execute {
            p.waitOpen(4000)
            p.subscribeRooms()
            updateLobbyStatus()
        }
    }

    // ------------------------------------------------------- game net socket
    @JvmStatic
    fun netConnect(url: String) {
        mpLeave()
        netDisconnect()
        netError = ""
        netStatus = "connecting"
        netQueue.clear()
        val request = try { Request.Builder().url(url).build() } catch (e: Exception) {
            netError = "bad server URL"
            netStatus = "error"
            return
        }
        netSocket = netClient.newWebSocket(request, object : WebSocketListener() {
            override fun onOpen(webSocket: WebSocket, response: Response) {
                netOpen = true
                netStatus = "open"
                netError = ""
            }
            override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                netQueue.add(bytes.toByteArray())
            }
            override fun onMessage(webSocket: WebSocket, text: String) { }
            override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                webSocket.close(1000, null)
            }
            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                if (netSocket === webSocket) {
                    netOpen = false
                    netStatus = "closed"
                    netError = reason.ifBlank { "connection closed" }
                }
            }
            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                if (netSocket === webSocket) {
                    netOpen = false
                    netStatus = "error"
                    netError = t.message?.take(120) ?: "connection failed"
                }
            }
        })
    }

    @JvmStatic
    fun netDisconnect() {
        val s = netSocket
        netSocket = null
        netOpen = false
        if (s != null) { try { s.close(1000, "bye") } catch (_: Exception) { } }
        if (mpClient?.isActive() == true) mpClient?.leave()
        netStatus = "idle"
        netQueue.clear()
        netError = ""
    }

    @JvmStatic
    fun netSend(bytes: ByteArray): Boolean {
        val mp = mpClient
        if (mp != null && mp.isActive()) return mp.sendFrame(bytes)
        val s = netSocket ?: return false
        if (!netOpen) return false
        return s.send(ByteString.of(*bytes))
    }

    @JvmStatic
    fun netPollFrame(): ByteArray? = netQueue.poll()

    // ---------------------------------------------------- native WebRTC rooms
    private fun currentName(): String {
        val n = appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)
            ?.getString("username", "")?.trim().orEmpty()
        return if (n.isEmpty()) "Infinity Fan" else n.take(12)
    }

    /** Set by native settings when the username changes (mirrors Web store.options.username). */
    @JvmStatic
    fun setUsername(name: String) {
        appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)?.edit()
            ?.putString("username", name.trim().take(12))?.apply()
    }

    @JvmStatic
    fun mpJoin(key: String, password: String): Boolean {
        val room = synchronized(stateLock) { roomsByKey[key] } ?: return false
        val mp = mpClient ?: return false
        netQueue.clear()
        netOpen = false
        netError = ""
        netStatus = "room connecting"
        mp.join(room, password)
        return true
    }

    @JvmStatic
    fun mpLeave() {
        mpClient?.leave()
        netQueue.clear()
        netOpen = false
        netStatus = "idle"
        netError = ""
    }

    @JvmStatic
    fun mpSendChat(text: String) { mpClient?.sendChat(text) }

    @JvmStatic
    fun mpSetTeam(team: String) { mpClient?.setTeam(team) }

    @JvmStatic
    fun mpSetMic(on: Boolean) {
        if (on) {
            val ctx = appContext
            if (ctx != null && ctx.checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) !=
                android.content.pm.PackageManager.PERMISSION_GRANTED) {
                activity?.let { act ->
                    mainHandler.post {
                        try { act.requestPermissions(arrayOf(android.Manifest.permission.RECORD_AUDIO), 4202) }
                        catch (_: Exception) { }
                    }
                }
                return
            }
        }
        mpClient?.setMic(on)
    }

    @JvmStatic
    fun onMicPermissionResult(granted: Boolean) {
        if (granted) mpClient?.setMic(true)
    }

    @JvmStatic
    fun mpToggleBet() { mpClient?.toggleBetAccept() }

    @JvmStatic
    fun mpLeaveMatch() { mpClient?.leave() }

    @JvmStatic
    fun mpHostCreate(level: String, title: String, type: String, maxPlayers: Int,
                     password: String, teamsCsv: String, botsJson: String): Boolean {
        val mp = mpClient ?: return false
        netQueue.clear()
        netOpen = false
        netError = ""
        netStatus = "room connecting"
        val ice = appContext?.getSharedPreferences("ie_prefs", Context.MODE_PRIVATE)
            ?.getString("iceServers", "")?.trim().orEmpty()
        mp.hostCreate(level, title, type, maxPlayers, password, teamsCsv, ice, botsJson)
        return true
    }

    @JvmStatic
    fun mpHostSetBots(json: String) { mpClient?.hostSetBots(json) }

    @JvmStatic
    fun mpHostStart(): Boolean = mpClient?.hostStartMatch() ?: false

    @JvmStatic
    fun mpHostCycleBet() { mpClient?.hostCycleBet() }

    @JvmStatic
    fun mpHostSetTeam(index: Int, team: String) { mpClient?.hostSetTeam(index, team) }

    @JvmStatic
    fun mpHostKick(index: Int) { mpClient?.hostKick(index) }

    @JvmStatic
    fun mpHostSend(pubkey: String, bytes: ByteArray): Boolean {
        val mp = mpClient ?: return false
        return mp.hostSendTo(pubkey, bytes)
    }

    @JvmStatic
    fun mpHostPollFrame(): String? {
        val f = mpClient?.pollHostFrame() ?: return null
        val o = JsonObject()
        o.addProperty("from", f.from)
        o.addProperty("data", MpCrypto.b64(f.data))
        return o.toString()
    }

    @JvmStatic
    fun mpHostPollEvent(): String? = mpClient?.pollHostEvent()

    @JvmStatic
    fun mpHostDropMissing() { mpClient?.hostDropMissing() }

    @JvmStatic
    fun mpReconnectGuest(): Boolean = mpClient?.reconnectGuest() ?: false

    @JvmStatic
    fun mpHostSettle(won: Boolean, draw: Boolean) { mpClient?.hostSettle(won, draw) }

    @JvmStatic
    fun mpHostSendRoom(pubkey: String, json: String): Boolean {
        val mp = mpClient ?: return false
        val o = try { JsonParser.parseString(json).asJsonObject } catch (_: Exception) { return false }
        return mp.hostSendRoomFrame(pubkey, o)
    }

    // ---------------------------------------------------------- text prompts
    @JvmStatic
    fun promptText(title: String, initial: String, maxLength: Int) {
        val act = activity
        if (act == null) {
            promptResult = initial
            return
        }
        mainHandler.post {
            try {
                val edit = EditText(act).apply {
                    setText(initial)
                    setSelection(text.length)
                    hint = title
                    inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                    if (maxLength > 0) filters = arrayOf(android.text.InputFilter.LengthFilter(maxLength))
                }
                promptResult = null
                AlertDialog.Builder(act)
                    .setTitle(title)
                    .setView(edit)
                    .setPositiveButton("OK") { _, _ -> promptResult = edit.text?.toString() ?: "" }
                    .setNegativeButton("Cancel") { _, _ -> promptResult = RC }
                    .setOnCancelListener { promptResult = RC }
                    .show()
            } catch (_: Exception) {
                promptResult = RC
            }
        }
    }

    @JvmStatic
    fun takePromptResult(): String? {
        val v = promptResult
        if (v != null) promptResult = null
        return v
    }
}
