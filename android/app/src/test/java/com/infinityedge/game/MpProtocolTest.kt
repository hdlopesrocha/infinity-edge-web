package com.infinityedge.game

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class MpProtocolTest {
    @Test fun frameRoundTripRawAndGzip() {
        val payload = ByteArray(600) { (it % 251).toByte() }
        val raw = MpProtocol.encodeFrame(122, payload, compress = false)
        val dec = MpProtocol.decodeFrame(raw)!!
        assertEquals(122, dec.type)
        assertArrayEquals(payload, dec.payload)
        val compressed = MpProtocol.encodeFrame(101, payload, compress = true)
        assertTrue(compressed.size < payload.size)
        val dec2 = MpProtocol.decodeFrame(compressed)!!
        assertEquals(101, dec2.type)
        assertArrayEquals(payload, dec2.payload)
        assertNull(MpProtocol.decodeFrame(byteArrayOf(1, 2, 3)))
    }

    @Test fun voiceFrameRoundTripAndMalformedRejected() {
        val pcm = shortArrayOf(0, 1, -1, 32767, -32768, 1234)
        val framed = MpProtocol.encodeVoice(7, pcm)
        val dec = MpProtocol.decodeFrame(framed)!!
        assertEquals(MpProtocol.MSG_VOICE, dec.type)
        val (speaker, out) = MpProtocol.decodeVoicePayload(dec.payload)!!
        assertEquals(7, speaker)
        assertArrayEquals(pcm, out)
        assertNull(MpProtocol.decodeVoicePayload(byteArrayOf(1, 2)))
        assertNull(MpProtocol.decodeVoicePayload(byteArrayOf(1, 2, 3, 4)))
    }

    @Test fun resampleAndRms() {
        val input = ShortArray(320) { 1000 }
        val up = MpProtocol.resamplePcm16(input, 16000, 48000)
        assertEquals(960, up.size)
        assertEquals(1000.toShort(), up[10])
        assertEquals(0.5f, MpProtocol.rmsLevel(ShortArray(10) { 16384 }), 0.01f)
    }
}
