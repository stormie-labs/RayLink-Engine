// Anomaly Coop - the points where the engine asks a script, and which function answers each.
//
// The engine names only the point and what it asks there. The script that answers binds its own function to the point
// (coop.bind_hook(point, "module.fn") at its on_game_start), so the engine never names a script (CODE_RULES MOD-1, MOD-5).
// A point nobody bound answers like a missing function (luafn::call_hook: Fail::Missing), and the engine keeps its own rule
// there. Points, who asks, the arguments and what the engine reads back:
//   trade_grant         the decider of a player's level, as the player's trade window with a trader opens there:
//                       (peer, trader id) -> terminal id, ttl ms, reach m: a grant to trade with that trader through a
//                       terminal object (xrCoop/coop_trade_permit.h), taken once; no number: no grant
//   trade_window        the player's machine, as a trade window opens: (trader id, 0) -> terminal id, ms left
//   silencer_condition  a weapon's silencer comes off: (weapon, accepted) -> the condition the loose silencer gets, 0..1
//                       (no answer: 1, as the stock detach makes it); accepted: the decider made the loose item
//   rider_carry         a client's move of his weapon: (weapon id) -> the text of its riders that goes with the request
//                       (xrCoop/coop_item_rider_rules.h)
//   rider_carried       the process that applies the move: (item, peer, text, his character id) -> true when written
//   move_rules          a move into a container: (container, item, pending count, pending weight, from) -> admit (nil: no
//                       rule), why
// A script binds at each game start, so the same binding again is accepted. Another function for a bound point is refused:
// two scripts would answer one question, and the later one would win without a word. The script thread only: the binding and
// every call run Lua. The engine's one table lives in xrGame/coop/coop_script.cpp.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe (tests/test_lua_hooks.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace coop
{
namespace lua_hooks
{
enum class Hook : uint8_t
{
	TradeGrant,
	TradeWindow,
	SilencerCondition,
	RiderCarry,
	RiderCarried,
	MoveRules,
};
constexpr size_t kHooks = 6;
static_assert(size_t(Hook::MoveRules) + 1 == kHooks, "every point is named");
constexpr size_t kMaxName = 63; // bytes of a module's or a function's name

inline const char* hook_name(Hook h)
{
	switch (h)
	{
	case Hook::TradeGrant: return "trade_grant";
	case Hook::TradeWindow: return "trade_window";
	case Hook::SilencerCondition: return "silencer_condition";
	case Hook::RiderCarry: return "rider_carry";
	case Hook::RiderCarried: return "rider_carried";
	case Hook::MoveRules: return "move_rules";
	}
	return "?";
}

inline bool hook_of(std::string_view name, Hook& out)
{
	for (size_t i = 0; i < kHooks; ++i)
		if (name == hook_name(Hook(i)))
		{
			out = Hook(i);
			return true;
		}
	return false;
}

// A Lua name: a letter or '_', then letters, digits and '_'; 1..kMaxName bytes.
inline bool identifier(std::string_view s)
{
	if (s.empty() || s.size() > kMaxName)
		return false;
	for (size_t i = 0; i < s.size(); ++i)
	{
		const char c = s[i];
		const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
		if (!letter && !(i > 0 && c >= '0' && c <= '9'))
			return false;
	}
	return true;
}

enum class Bound : uint8_t
{
	Bound, // bound now
	Same, // bound to this function already
	UnknownHook, // no such point
	BadPath, // not "module.fn" of two Lua names
	Taken, // another function answers this point
};

inline bool bound_ok(Bound b) { return b == Bound::Bound || b == Bound::Same; }

inline const char* bound_text(Bound b)
{
	switch (b)
	{
	case Bound::Bound: return "bound";
	case Bound::Same: return "bound already";
	case Bound::UnknownHook: return "no such point";
	case Bound::BadPath: return "not module.fn";
	case Bound::Taken: return "another function answers this point";
	}
	return "?";
}

struct Binding
{
	char module[kMaxName + 1] = {};
	char fn[kMaxName + 1] = {};
	bool set = false;
};

class Table
{
public:
	Bound bind(std::string_view hook, std::string_view path)
	{
		Hook h = Hook::TradeGrant;
		if (!hook_of(hook, h))
			return Bound::UnknownHook;
		const size_t dot = path.find('.');
		if (dot == std::string_view::npos)
			return Bound::BadPath;
		const std::string_view module = path.substr(0, dot);
		const std::string_view fn = path.substr(dot + 1);
		if (!identifier(module) || !identifier(fn))
			return Bound::BadPath;
		Binding& b = m_bindings[size_t(h)];
		if (b.set)
			return module == b.module && fn == b.fn ? Bound::Same : Bound::Taken;
		std::memcpy(b.module, module.data(), module.size());
		b.module[module.size()] = 0;
		std::memcpy(b.fn, fn.data(), fn.size());
		b.fn[fn.size()] = 0;
		b.set = true;
		return Bound::Bound;
	}

	// The function bound to `h`, nullptr when none is.
	const Binding* find(Hook h) const
	{
		const Binding& b = m_bindings[size_t(h)];
		return b.set ? &b : nullptr;
	}

	void clear()
	{
		for (Binding& b : m_bindings)
			b = Binding();
	}

private:
	Binding m_bindings[kHooks];
};
} // namespace lua_hooks
} // namespace coop
