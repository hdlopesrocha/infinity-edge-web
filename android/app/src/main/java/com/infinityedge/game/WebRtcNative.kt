package com.infinityedge.game

/**
 * JNI bridge to the native libdatachannel/mbedTLS WebRTC peer connections.
 * Peers are keyed by a native handle; RTC-thread callbacks are queued in C++
 * and drained by [pollEvent] from a Kotlin background executor.
 */
object WebRtcNative {
    init { System.loadLibrary("infinityedge") }

    external fun nativeVersion(): String
    external fun nativeCreatePeer(iceCsv: String): Long
    external fun nativeClosePeer(id: Long)
    external fun nativeSetRemoteDescription(id: Long, type: String, sdp: String): Boolean
    external fun nativeAddRemoteCandidate(id: Long, candidate: String, mid: String): Boolean
    external fun nativeCreateDataChannel(id: Long, label: String): Boolean
    external fun nativeSend(id: Long, data: ByteArray): Boolean
    external fun nativePollEvent(): String?

    fun version(): String = nativeVersion()
}
