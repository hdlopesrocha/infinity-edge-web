package com.infinityedge.game

/** Pure host-side bet winner/loser resolution (Web `manager.ts` settlement rules). */
object BetSettlement {
    data class Guest(val pubkey: String, val team: String, val lud16: String)
    data class Result(
        val winners: List<Pair<String, String>>,
        val losers: List<String>,
        val perWinner: Int,
    )

    fun compute(
        hostWon: Boolean,
        draw: Boolean,
        hostPubkey: String,
        hostTeam: String,
        hostLud16: String,
        amountSats: Int,
        guests: List<Guest>,
    ): Result {
        if (draw || amountSats <= 0) return Result(emptyList(), emptyList(), 0)
        val winners = ArrayList<Pair<String, String>>()
        val losers = ArrayList<String>()
        if (hostWon) winners.add(Pair(hostPubkey, hostLud16)) else losers.add(hostPubkey)
        for (g in guests) {
            val sameTeam = g.team == hostTeam
            if (hostWon == sameTeam) winners.add(Pair(g.pubkey, g.lud16)) else losers.add(g.pubkey)
        }
        val perWinner = if (winners.isNotEmpty()) (amountSats + winners.size - 1) / winners.size else 0
        return Result(winners, losers, perWinner)
    }
}
