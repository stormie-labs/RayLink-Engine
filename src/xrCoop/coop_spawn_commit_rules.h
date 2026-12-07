#pragma once

#include <cstdint>

namespace coop::spawn_commit
{
enum class Result { Wait, Succeeded, Failed, Committed };
enum class Action { Wait, PublishOnline, Rollback, RollbackAndPublishOffline, Ignore };

struct Attempt
{
	uint64_t token;
	Result result = Result::Wait;

	bool accepts(uint64_t outcome) const
	{
		return token == outcome && result == Result::Wait;
	}

	bool report(uint64_t outcome, bool success)
	{
		if (!accepts(outcome))
		{
			return false;
		}
		result = success ? Result::Succeeded : Result::Failed;
		return true;
	}
};

// Drain all outstanding member spawns before destroying the squad and its bodies.
constexpr Result combine(Result a, Result b)
{
	if (a == Result::Wait || b == Result::Wait)
	{
		return Result::Wait;
	}
	return a == Result::Failed || b == Result::Failed ? Result::Failed : Result::Succeeded;
}

constexpr Action decide(Result result, bool advertised)
{
	switch (result)
	{
	case Result::Wait: return Action::Wait;
	case Result::Succeeded: return advertised ? Action::Ignore : Action::PublishOnline;
	case Result::Failed: return advertised ? Action::RollbackAndPublishOffline : Action::Rollback;
	case Result::Committed: return Action::Ignore;
	}
	return Action::Ignore;
}

constexpr bool tracks(bool session, bool decides_here, bool applying_remote, bool mirror_body = false)
{
	return session && (mirror_body || (decides_here && !applying_remote));
}

constexpr bool published_online(bool stock_online_here, bool entity_pending, bool squad_pending)
{
	return stock_online_here && !entity_pending && !squad_pending;
}

// Why an attempt ended without a body. The failure line names it, so a log tells the causes apart.
enum class Why : uint8_t
{
	None,
	NotSent,      // the switch was sealed and no tagged packet went to the local client
	NoConnection, // the switch waited for the local client's connection spawn, which did not come in time
	Refused,      // the local level answered with no body (no factory, a bad packet, net_Spawn failed)
	Dropped,      // the local spawn queue dropped the packet before net_Spawn (its object or holder went offline)
	Timeout,      // the local level did not answer in time
	Lost,         // a body was made, but no game object of it is here when the attempt is decided
};

constexpr const char* why_text(Why why)
{
	switch (why)
	{
	case Why::NotSent: return "no local packet";
	case Why::NoConnection: return "no local connection in time";
	case Why::Refused: return "local spawn failed";
	case Why::Dropped: return "dropped before spawn";
	case Why::Timeout: return "no local answer in time";
	case Why::Lost: return "body gone";
	case Why::None: break;
	}
	return "unknown";
}

// A bound squad is published whole or not at all, but the bodies that came are not thrown away for one that did not: a member
// without a body is spawned again (the stock remove_online/add_online pair of the squad's switch) up to kMemberRetries times
// while the others keep theirs and the squad stays unpublished.
constexpr uint32_t kMemberRetries = 2;

// May a member with no body be spawned again? One offline inside an online squad comes only with the squad's own switch.
constexpr bool member_retries(bool online, uint32_t retries)
{
	return online && retries < kMemberRetries;
}

enum class SquadStep : uint8_t { Wait, Retry, Commit };

// A squad whose switch is sealed: `waiting` some member has no answer yet; `failed` members have no body, `spent` of them may not be
// spawned again (unbound, offline, past their retries); `came` members have theirs. Retry while one came and every failed one may
// be retried; otherwise the squad is decided as one unit (decide: published, or offline whole and brought by the normal switch).
constexpr SquadStep squad_step(bool waiting, uint32_t failed, uint32_t spent, uint32_t came)
{
	if (waiting)
	{
		return SquadStep::Wait;
	}
	return failed && came && !spent ? SquadStep::Retry : SquadStep::Commit;
}
}
