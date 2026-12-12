// The world server passes a walkie frame between the maps: a map server says what one of its players said into a walkie
// (VoiceRadioUp), the world server checks that the player plays on that bridge's level with that character, and gives the frame to
// the map servers of the other levels (VoiceRadioDown); each of them finds its own walkies on that frequency
// (coop_voice_relay.cpp relay_on_radio_down). The world server keeps nothing of it: no directory of radios, only the check.
#include "stdafx.h"
#include "coop/srv/coop_voice_radio_srv.h"
#include "coop/coop_join.h"
#include "coop/coop_levels.h"
#include "coop/coop_manager.h"
#include "coop/coop_net.h"
#include "coop/srv/coop_mapserver.h"
#include "xrCoop/coop_lua_errors.h"
#include "xrCoop/coop_voice_rules.h"
#include "xrCoop/srv/coop_mapserver_rules.h"

namespace coop
{
namespace voice_srv
{
namespace
{
u64 g_passed = 0, g_refused = 0; // plain counters: a server file has no static initializer that runs code (check_layers L9C)

// Why the world server does not pass a walkie frame on; nullptr: it does.
const char* refusal(PeerId from, bool read, const voice::Walkie& w)
{
	if (!mapserver::is_bridge(from))
	{
		return "not a map server";
	}
	if (!read)
	{
		return "malformed";
	}
	const PeerInfo* p = mgr().session().peer(w.peer);
	if (!p || !p->plays || p->state != PeerState::Joined)
	{
		return "no player";
	}
	if (levels::level_of_player(w.peer) != mapserver::level_of_bridge(from))
	{
		return "not on its level";
	}
	if (join::proxy_of_peer(w.peer) != w.speaker)
	{
		return "not his character";
	}
	return nullptr;
}
void on_walkie_up(PeerId from, Reader& r)
{
	voice::Walkie w;
	const bool read = w.read(r);
	if (const char* why = refusal(from, read, w))
	{
		++g_refused;
		if (lua_errors::line_allowed(g_refused, 3))
		{
			::Msg("[coop-trust] ! voice_walkie_up: %u says player #%u speaks into a walkie (%s; refused, %llu in all)", u32(from),
				  u32(w.peer), why, g_refused);
		}
		return;
	}
	static Writer out; // the packet in hand: cleared, its buffer kept (a function's own: no static initializer, L9C)
	out.clear();
	w.write(out);
	for (const PeerId bridge : mapserver::host_bridges())
	{
		if (bridge != from)
		{
			net::to_peer(bridge, Msg::VoiceRadioDown, out, Lane::Unreliable);
		}
	}
	++g_passed;
}
} // namespace

void install_world(Session& s)
{
	g_passed = g_refused = 0;
	s.on(Msg::VoiceRadioUp, &on_walkie_up);
}
} // namespace voice_srv
} // namespace coop
