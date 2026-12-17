package com.infinityedge.game

import com.google.gson.JsonArray
import com.google.gson.JsonObject
import com.google.gson.JsonParser
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/**
 * Minimal multi-relay Nostr client (NIP-01) over OkHttp WebSockets.
 * Subscriptions are replayed on every reconnect; publishes resolve on the
 * first OK or after a short optimistic timeout (matching the Web client).
 */
class RelayPool(val urls: List<String>) {
    data class Status(val url: String, val state: String, val message: String)

    private class Subscription(
        val id: String,
        val filters: List<JsonObject>,
        val onEvent: (NostrCrypto.Event, String) -> Unit,
        val onEose: ((String) -> Unit)?,
    ) {
        val seen = HashSet<String>()
    }

    private class PendingPublish(val latch: CountDownLatch)

    private inner class Conn(val url: String) {
        @Volatile var socket: WebSocket? = null
        @Volatile var state: String = "connecting"
        @Volatile var message: String = ""
        @Volatile var closedByUser = false
        val retries = AtomicInteger(0)

        fun connect() {
            if (closedByUser) return
            val current = socket
            if (current != null && state == "open") return
            state = "connecting"
            message = ""
            val request = Request.Builder().url(url).build()
            socket = client.newWebSocket(request, object : WebSocketListener() {
                override fun onOpen(webSocket: WebSocket, response: Response) {
                    retries.set(0)
                    state = "open"
                    message = ""
                    for (sub in subs.values) sendSub(webSocket, sub)
                    synchronized(outbox) {
                        for (p in outbox) webSocket.send(p)
                        outbox.clear()
                    }
                }

                override fun onMessage(webSocket: WebSocket, text: String) {
                    onText(text, url)
                }

                override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                    // Nostr relays only speak text.
                }

                override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                    webSocket.close(1000, null)
                }

                override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                    socket = null
                    if (state != "closed") {
                        state = "closed"
                        message = reason.ifBlank { "closed" }
                    }
                    scheduleReconnect()
                }

                override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                    socket = null
                    state = "closed"
                    message = t.message?.take(120) ?: "connection error"
                    scheduleReconnect()
                }
            })
        }

        private fun scheduleReconnect() {
            if (closedByUser || !started) return
            val n = retries.incrementAndGet().coerceAtMost(5)
            val delay = (2000L * (1 shl (n - 1))).coerceAtMost(30000L)
            scheduler.schedule({ if (started && !closedByUser) connect() }, delay, TimeUnit.MILLISECONDS)
        }

        fun send(text: String): Boolean {
            val s = socket
            if (s != null && state == "open") {
                return s.send(text)
            }
            if (!closedByUser) {
                if (outbox.size < 200) outbox.add(text)
                connect()
            }
            return false
        }
    }

    private val client = OkHttpClient.Builder()
        .readTimeout(0, TimeUnit.MILLISECONDS)
        .pingInterval(25, TimeUnit.SECONDS)
        .build()
    private val scheduler: ScheduledExecutorService = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "ie-relay").also { it.isDaemon = true }
    }
    private val conns = urls.distinct().map { Conn(it) }
    private val subs = ConcurrentHashMap<String, Subscription>()
    private val pending = ConcurrentHashMap<String, PendingPublish>()
    private val outbox = ArrayList<String>()
    @Volatile private var started = false
    @Volatile var statusText: String = "offline"
        private set

    fun start() {
        if (started) return
        started = true
        statusText = "connecting"
        for (c in conns) c.connect()
    }

    fun close() {
        started = false
        for (c in conns) {
            c.closedByUser = true
            c.socket?.close(1000, "bye")
            c.socket = null
            c.state = "closed"
        }
        scheduler.shutdownNow()
        for (p in pending.values) p.latch.countDown()
        pending.clear()
        statusText = "closed"
    }

    fun openCount(): Int = conns.count { it.state == "open" }
    fun anyOpen(): Boolean = conns.any { it.state == "open" }

    fun status(): List<Status> = conns.map { Status(it.url, it.state, it.message) }

    fun waitOpen(timeoutMs: Long): Boolean {
        start()
        val deadline = System.currentTimeMillis() + timeoutMs
        while (System.currentTimeMillis() < deadline) {
            if (anyOpen()) {
                statusText = "${openCount()}/${conns.size} relays"
                return true
            }
            try { Thread.sleep(100) } catch (_: InterruptedException) { Thread.currentThread().interrupt(); break }
        }
        statusText = if (conns.any { it.message.isNotEmpty() }) conns.first { it.message.isNotEmpty() }.message else "no relay reachable"
        return anyOpen()
    }

    fun subscribe(
        id: String,
        filters: List<JsonObject>,
        onEvent: (NostrCrypto.Event, String) -> Unit,
        onEose: ((String) -> Unit)? = null,
    ) {
        subs[id]?.let { removeSubscription(it) }
        val sub = Subscription(id, filters, onEvent, onEose)
        subs[id] = sub
        for (c in conns) {
            val s = c.socket
            if (s != null && c.state == "open") sendSub(s, sub)
        }
    }

    fun unsubscribe(id: String) {
        subs.remove(id)?.let { removeSubscription(it) }
    }

    private fun removeSubscription(sub: Subscription) {
        val msg = JsonArray().apply {
            add("CLOSE")
            add(sub.id)
        }.toString()
        for (c in conns) {
            val s = c.socket
            if (s != null && c.state == "open") s.send(msg)
        }
    }

    private fun sendSub(ws: WebSocket, sub: Subscription) {
        val arr = JsonArray()
        arr.add("REQ")
        arr.add(sub.id)
        for (f in sub.filters) arr.add(f)
        ws.send(arr.toString())
    }

    fun publish(evt: NostrCrypto.Event): Boolean {
        start()
        val text = JsonArray().apply {
            add("EVENT")
            add(evt.toJson())
        }.toString()
        val pendingPublish = PendingPublish(CountDownLatch(1))
        pending[evt.id] = pendingPublish
        var sent = 0
        for (c in conns) {
            val s = c.socket
            if (s != null && c.state == "open") {
                if (s.send(text)) sent++
            } else if (!c.closedByUser) {
                // Queue on reconnect (bounded).
                synchronized(outbox) { if (outbox.size < 200) outbox.add(text) }
                c.connect()
            }
        }
        if (sent == 0) {
            // Give a connecting relay a short chance to open, like waitOpen.
            waitOpen(1500)
            for (c in conns) {
                val s = c.socket
                if (s != null && c.state == "open") {
                    if (s.send(text)) sent++
                }
            }
        }
        if (sent > 0) {
            try { pendingPublish.latch.await(3500, TimeUnit.MILLISECONDS) } catch (_: InterruptedException) { }
        }
        pending.remove(evt.id)
        return sent > 0
    }

    private fun onText(text: String, relay: String) {
        val el = try { JsonParser.parseString(text) } catch (_: Exception) { return }
        if (!el.isJsonArray) return
        val arr = el.asJsonArray
        if (arr.size() < 2 || !arr.get(0).isJsonPrimitive) return
        when (arr.get(0).asString) {
            "EVENT" -> {
                if (arr.size() < 3) return
                val subId = arr.get(1).asString
                val sub = subs[subId] ?: return
                if (!arr.get(2).isJsonObject) return
                val evt = NostrCrypto.Event.fromJson(arr.get(2).asJsonObject) ?: return
                val fresh = synchronized(sub) {
                    if (sub.seen.size > 2000) sub.seen.clear()
                    sub.seen.add(evt.id)
                }
                if (!fresh) return
                try { sub.onEvent(evt, relay) } catch (_: Exception) { }
            }
            "EOSE" -> {
                if (arr.size() < 2) return
                val sub = subs[arr.get(1).asString] ?: return
                sub.onEose?.let { try { it(relay) } catch (_: Exception) { } }
            }
            "OK" -> {
                if (arr.size() < 3) return
                val id = arr.get(1).asString
                pending[id]?.latch?.countDown()
            }
            "NOTICE", "CLOSED" -> {
                if (arr.size() >= 2 && arr.get(1).isJsonPrimitive) {
                    val conn = conns.firstOrNull { it.url == relay }
                    if (conn != null) conn.message = arr.get(1).asString.take(120)
                }
            }
        }
    }
}
