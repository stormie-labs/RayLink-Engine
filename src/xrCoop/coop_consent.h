#pragma once

#include <cstdint>

namespace coop::consent
{
enum class Kind : uint8_t { Trade = 1, Party = 2 };
enum class State : uint8_t { Pending, Accepted, Declined, Cancelled, Expired };

// The transport supplies the sender. The recipient alone can answer an invitation.
struct Invitation
{
	uint32_t id;
	Kind kind;
	uint32_t sender;
	uint32_t recipient;
	uint64_t deadline;
	State state = State::Pending;

	int seat(uint32_t peer) const
	{
		return peer == sender ? 0 : peer == recipient ? 1 : -1;
	}

	bool answer(uint32_t peer, bool accept, uint64_t now)
	{
		if (peer != recipient || state != State::Pending || now >= deadline)
			return false;
		state = accept ? State::Accepted : State::Declined;
		return true;
	}
};
}
