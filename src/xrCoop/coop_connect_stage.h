// Anomaly Coop — a client at the host's door and a client that lost its host: how long the door waits for the Welcome, and the
// words that say which stage a connection reached when it failed (no answer from the host's address, no Welcome from its game, a
// link lost in game). Pure C++17, header-only, no engine dependencies: used by coop_session.cpp and by the unit-test exe.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "coop_link_hold.h"

namespace coop
{
namespace connect_stage
{
// A host whose transport acknowledged this client within this long is up: its transport's helper thread answers for it while its
// game is busy (a level load, a save, the world save for another joiner: coop_link_hold.h). A live client's game pauses when its
// host has been quiet this long (xrGame coop_manager.cpp kHostSilenceFreezeMs).
constexpr uint32_t kHostHeardMs = 2000;
// How long in all a client waits at the door for the Welcome of a host whose transport keeps answering: one stretch of blocking
// work a host's link hold covers. A host that answers nothing is given up at the connect timeout.
constexpr uint32_t kBusyHostWaitMs = link_hold::kLoadHoldMs;

enum class Door : uint8_t
{
	Wait, // the Welcome may still come
	NoResponse, // the host's address never answered: no transport (a wrong address or port, no VPN, a firewall)
	NoWelcome, // the host's transport answered, its game did not let this player in
};

// A client `elapsed_ms` after it started to connect. `timeout_ms`: its connect timeout; `busy_wait_ms`: how long in all it waits for
// a host whose transport answers (one below the connect timeout changes nothing); `transport_up`: its connection to the host is up
// and the Hello sent; `heard_ms`: since the host's transport last acknowledged anything (UINT32_MAX: never).
constexpr Door at_door(uint64_t elapsed_ms, uint32_t timeout_ms, uint32_t busy_wait_ms, bool transport_up, uint32_t heard_ms)
{
	if (elapsed_ms < timeout_ms)
		return Door::Wait;
	if (!transport_up)
		return Door::NoResponse;
	if (heard_ms < kHostHeardMs && elapsed_ms < busy_wait_ms)
		return Door::Wait;
	return Door::NoWelcome;
}

// Whole seconds, as a player reads them.
constexpr uint32_t whole_seconds(uint64_t ms) { return ms / 1000 > UINT32_MAX ? UINT32_MAX : uint32_t(ms / 1000); }

// What a client knows when its joined link to the host is lost.
struct Loss
{
	bool closed = false; // the host's side closed the connection without a Bye
	uint64_t silent_ms = 0; // how long the host had acknowledged nothing (a link that timed out: its timeout, at least)
	const char* last = nullptr; // the last message heard from the host (nullptr: none)
	uint64_t last_ago_ms = 0; // how long ago it came
	uint64_t own_quiet_ms = 0; // this game did not answer its host for this long after that message (0: it always answered)
};

// The words of a link lost in game: how it ended, the last thing heard from the host, and whether this game itself had gone quiet
// after it (then the host may have let this player go for that silence).
inline std::string lost_text(const Loss& l)
{
	char buf[256];
	std::string out = "connection to host lost";
	if (l.closed)
		out += ": the host's side closed it";
	else
	{
		std::snprintf(buf, sizeof(buf), ": no answer from the host for %u s", unsigned(whole_seconds(l.silent_ms)));
		out += buf;
	}
	if (l.last && *l.last)
	{
		std::snprintf(buf, sizeof(buf), "; last heard: %s %u s ago", l.last, unsigned(whole_seconds(l.last_ago_ms)));
		out += buf;
	}
	if (l.own_quiet_ms)
	{
		std::snprintf(buf, sizeof(buf), "; after it this game itself was silent for %u s", unsigned(whole_seconds(l.own_quiet_ms)));
		out += buf;
	}
	return out;
}

// The words of a door that did not open: the stage, the host and how long this client waited; for a host whose transport answered,
// how long ago it last did.
inline std::string door_text(Door d, const std::string& host, uint64_t waited_ms, uint32_t heard_ms)
{
	char buf[128];
	std::string out = d == Door::NoResponse ? "timeout: no response from host " : "timeout: no Welcome from host ";
	std::snprintf(buf, sizeof(buf), " within %llu ms", static_cast<unsigned long long>(waited_ms));
	out += host + buf;
	if (d == Door::NoWelcome && heard_ms != UINT32_MAX)
	{
		std::snprintf(buf, sizeof(buf), "; its transport last answered %u ms ago", unsigned(heard_ms));
		out += buf;
	}
	return out;
}
} // namespace connect_stage
} // namespace coop
