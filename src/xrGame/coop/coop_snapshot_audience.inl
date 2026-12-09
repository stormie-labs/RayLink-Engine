// Included in the snapshot producer's private namespace. The main thread samples
// existing session counters around a whole round, without touching packet delivery.
struct SnapshotAudience
{
	u64 rounds = 0, no_packets = 0, no_candidate = 0, joining = 0;
	u64 sends = 0, false_empty = 0, candidate_without_send = 0, count_mismatch = 0, resets = 0;
};

SnapshotAudience g_audience;

struct SnapshotProbe
{
	bool enabled = debug::on();
	u64 packets_before = 0, sends_before = 0, ready = 0;
	bool joining = false;

	SnapshotProbe()
	{
		if (!enabled)
			return;
		packets_before = g_snapshots_sent;
		auto& session = mgr().session();
		sends_before = session.stats(u16(Msg::EntitySnapshot)).sent_count;
		// This broadcast excludes nobody. Neither the co-op local link nor the
		// world's bridge subscription takes EntitySnapshot. A map's virtual
		// peers are in its own session. Include unseated and loading peers
		// whenever the current mode would route to them, regardless of plays.
		session.for_each_joined([&](const PeerInfo& peer) {
			if (peer.state != PeerState::Joined || !mode().reaches(peer.id, Msg::EntitySnapshot))
				return;
			// net::to_peer drops unreliable traffic during join. The peer is
			// still a potential recipient, including on a return to this map.
			if (sync::host_peer_joining(peer.id))
				joining = true;
			else
				++ready;
		});
	}

	void finish() const
	{
		if (!enabled)
			return;
		const u64 after = mgr().session().stats(u16(Msg::EntitySnapshot)).sent_count;
		if (after < sends_before || g_snapshots_sent < packets_before)
		{
			++g_audience.resets;
			return;
		}
		const u64 packets = g_snapshots_sent - packets_before;
		const u64 sends = after - sends_before;
		const bool empty = !ready && !joining;
		++g_audience.rounds;
		g_audience.no_packets += !packets;
		g_audience.no_candidate += empty && packets;
		g_audience.joining += joining;
		g_audience.sends += sends;
		g_audience.false_empty += empty && sends;
		g_audience.candidate_without_send += !empty && packets && !sends;
		g_audience.count_mismatch += sends != packets * ready;
	}
};

void print_snapshot_audience()
{
	if (!debug::on())
		return;
	// Session counts attempts (on a map, handoff to the tunnel), not client receipt.
	::Msg("[coop] NPC audience: %llu rounds, %llu without packets, %llu with packets but no candidate, "
	      "%llu with joining peers, %llu session send attempts, %llu false empty, %llu candidate but no send, "
	      "%llu send count mismatches after excluding joining peers, %llu resets",
	    g_audience.rounds, g_audience.no_packets, g_audience.no_candidate, g_audience.joining,
	    g_audience.sends, g_audience.false_empty, g_audience.candidate_without_send, g_audience.count_mismatch, g_audience.resets);
}
