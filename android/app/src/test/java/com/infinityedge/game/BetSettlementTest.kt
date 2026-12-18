package com.infinityedge.game

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class BetSettlementTest {
    private val host = "host"
    private val winner = "winner"
    private val loser = "loser"

    @Test fun drawVoidsSettlement() {
        val r = BetSettlement.compute(true, true, host, "team1", "h@x", 50,
            listOf(BetSettlement.Guest(winner, "team2", "w@x")))
        assertTrue(r.winners.isEmpty())
        assertTrue(r.losers.isEmpty())
        assertEquals(0, r.perWinner)
    }

    @Test fun hostLossPaysOpposingGuests() {
        val r = BetSettlement.compute(false, false, host, "team1", "h@x", 50,
            listOf(
                BetSettlement.Guest(winner, "team2", "w@x"),
                BetSettlement.Guest(loser, "team1", "l@x"),
            ))
        assertEquals(listOf(host, loser), r.losers)
        assertEquals(listOf(Pair(winner, "w@x")), r.winners)
        assertEquals(50, r.perWinner)
    }

    @Test fun hostWinNeverRequestsHostPayout() {
        val r = BetSettlement.compute(true, false, host, "team1", "h@x", 50,
            listOf(BetSettlement.Guest(loser, "team2", "l@x")))
        assertTrue(r.losers.contains(loser))
        assertTrue(r.winners.any { it.first == host })
        assertTrue(!r.losers.contains(host))
    }

    @Test fun splitRoundsUpPerWinner() {
        val r = BetSettlement.compute(false, false, host, "team1", "h@x", 100,
            listOf(
                BetSettlement.Guest("g1", "team2", "1@x"),
                BetSettlement.Guest("g2", "team2", "2@x"),
            ))
        assertEquals(2, r.winners.size)
        assertEquals(50, r.perWinner)
        val odd = BetSettlement.compute(false, false, host, "team1", "h@x", 101,
            listOf(
                BetSettlement.Guest("g1", "team2", "1@x"),
                BetSettlement.Guest("g2", "team2", "2@x"),
            ))
        assertEquals(51, odd.perWinner)
    }
}
