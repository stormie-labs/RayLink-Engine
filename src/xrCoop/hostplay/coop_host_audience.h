// Кооп: только там, где хост играет сам (docs/MODES.md)
// Anomaly Coop — who the co-op host's deliver() reaches (xrGame/coop/hostplay/coop_hostplay_mode.cpp CoopHostMode::deliver), asked
// before a costly message is made (Mode::delivers_to_anyone: the NPC snapshots). One rule for both: the answer cannot drift from
// the sends.
//
// Pure C++17, no engine dependencies (tests/test_mode_audience.cpp). Main thread.
#pragma once

#include "../coop_local_link.h"
#include "../coop_session.h"

namespace coop
{
namespace hostplay
{
// deliver()'s rule for a peer of the session: Joined and not `except`. One who still loads the world is Joined: his copy waits in
// his join queue (net::to_peer) and goes at his WorldLoaded.
inline bool host_receives(const PeerInfo& p, PeerId except) { return p.id != except && p.state == PeerState::Joined; }

// Would deliver(type, ..., except) hand the message to anybody now: a peer by host_receives, or the host player when he is not
// `except` and his link's gate takes `type` (LocalLink::admits, what Session::send to him meets).
inline bool host_audience(const Session& s, Msg type, PeerId except)
{
	bool any = false;
	s.for_each_joined([&](const PeerInfo& p) { any = any || host_receives(p, except); });
	if (any)
		return true;
	const LocalLink* link = except != kHostPeer ? s.local() : nullptr;
	return link != nullptr && link->admits(type);
}
} // namespace hostplay
} // namespace coop
