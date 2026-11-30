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

constexpr bool tracks(bool session, bool decides_here, bool applying_remote)
{
	return session && decides_here && !applying_remote;
}

constexpr bool published_online(bool stock_online_here, bool entity_pending, bool squad_pending)
{
	return stock_online_here && !entity_pending && !squad_pending;
}
}
