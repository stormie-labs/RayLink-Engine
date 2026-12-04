// Anomaly Coop — a map server's take of a grant (srv/coop_levels_alife.cpp client_apply_state). A grant it cannot apply goes back
// to the world at once (srv/coop_levels_xfer.cpp client_events) and is asked for again by the next switch vote; why it went back,
// and how often that is said in the log, is decided here.
// Pure C++17, header-only, no engine dependencies: tests/test_grant_rules.cpp tests it, tests/test_s6_npc_paths.py runs bind_squad.
#pragma once

#include "../coop_lua_errors.h"

#include <cstdint>

namespace coop::levels::grant
{
enum class Refusal : uint8_t
{
	None,
	NotHere,           // no ALife object of the id on this machine
	OnlineHere,        // the object is online here already
	BadState,          // the state does not read, or names no game vertex
	MemberAbsent,      // a member of the squad has not reached this machine
	MemberOnline,      // a member is online here
	MemberHeld,        // a member has a parent object
	MemberNotCreature, // a member is no creature
	BadMember,         // a member's state does not read
	OtherLevel,        // the object walked off this level on the world server
};

constexpr const char* refusal_text(Refusal r)
{
	switch (r)
	{
	case Refusal::NotHere: return "no such object here";
	case Refusal::OnlineHere: return "it is online here already";
	case Refusal::BadState: return "its state does not read";
	case Refusal::MemberAbsent: return "has not reached this machine";
	case Refusal::MemberOnline: return "is online here";
	case Refusal::MemberHeld: return "has a parent";
	case Refusal::MemberNotCreature: return "is no creature";
	case Refusal::BadMember: return "a member's state does not read";
	case Refusal::OtherLevel: return "it walked off this level on the world server";
	case Refusal::None: break;
	}
	return "none";
}

// One member of a squad from the wire, as bind_squad finds it: the stock binding of a loaded squad needs every member here as a
// free offline creature.
constexpr Refusal member_refusal(bool here, bool online, bool held, bool creature)
{
	if (!here)
	{
		return Refusal::MemberAbsent;
	}
	if (online)
	{
		return Refusal::MemberOnline;
	}
	if (held)
	{
		return Refusal::MemberHeld;
	}
	return creature ? Refusal::None : Refusal::MemberNotCreature;
}

// The objects whose first hand-back is said in full; past them only every lua_errors::kLineEvery-th hand-back is.
constexpr uint32_t kNamedMax = 64;

// Is the `count`-th hand-back (1 = the first) said? The first of each named object, else by the budget of a repeating line.
constexpr bool handback_line(bool first_of_object, uint64_t count)
{
	return first_of_object || lua_errors::line_allowed(count, 0);
}
} // namespace coop::levels::grant
