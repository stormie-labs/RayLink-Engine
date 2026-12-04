// Сервер: только сервер мира и серверы карт (docs/MODES.md)
// Anomaly Coop — a map server's own pool of server ids (coop_id_pool.h): its mode's answers to xrServer::PerformIDgen (Mode::new_id)
// and xrServer::CoopMayCreate (Mode::may_create). The pool is leader_free_id's (srv/coop_levels_xfer.cpp): it hands out the next free
// id without taking it, and an empty pool asks the world for a block at once. With no id left a create is refused at its start
// under coop_writer_gate = enforce (may_create); what still needs an id then gets the stock generator's, logged (took_stock_id).
#include "stdafx.h"
#include "coop_id_pool.h"
#include "../coop_levels.h" // leader_free_id
#include "../coop_router.h" // coop_writer_gate (writer_gate) and the id steps (xrCoop/coop_writer_gate.h)
#include "xrCoop/coop_lua_errors.h" // lua_errors::line_allowed: the log budget

#include <atomic>

namespace coop
{
namespace srv
{
namespace id_pool
{
namespace
{
constexpr u64 kLogBurst = 10;

// The first kLogBurst lines of a kind, then every 100th: a pool that stays empty must not flood the log.
bool w9_line(std::atomic<u32>& count, u32& n)
{
	n = ++count;
	return lua_errors::line_allowed(n, kLogBurst);
}

// The pool was empty and the stock generator gave `id`, outside the pool: logged loudly, with the setting.
void took_stock_id(u16 id)
{
	const calls::WriterGate setting = router::writer_gate();
	// under enforce every start that asked CoopMayCreate was refused there, so this is a create that did not ask: a stock chain that
	// already runs (IdStep::Chain: the stock id in every setting) or a create of coop's own C++ that has no CoopMayCreate yet (the
	// line cannot tell which); under log it may be any create
	const bool starts_refused = calls::no_id(setting, calls::IdStep::Start) == calls::NoId::Refuse;
	static std::atomic<u32> s_lines{0};
	u32 n = 0;
	if (w9_line(s_lines, n))
		::Msg("! [coop] W9: no id of this map server's pool was free for %s: the stock generator gave %u, outside the pool (the world "
		    "refuses its Spawn, IdRange, and the repair releases it; #%u, coop_writer_gate %s)",
		    starts_refused ? "a create that did not ask CoopMayCreate (a stock chain that already runs, such as an object's supplies, or "
		                     "a create of coop's own C++)"
		                   : "a create",
		    u32(id), n, calls::writer_gate_name(setting));
}
} // namespace

u16 take(u16 id, StockIds& stock)
{
	return take_new(id, stock, [] { return levels::leader_free_id(); }, took_stock_id);
}

bool may_create(const char* what)
{
	if (levels::leader_free_id() != kNoId)
		return true;
	const calls::WriterGate setting = router::writer_gate();
	const bool refused = calls::no_id(setting, calls::IdStep::Start) == calls::NoId::Refuse;
	static std::atomic<u32> s_lines{0};
	u32 n = 0;
	if (w9_line(s_lines, n))
		::Msg("! [coop] W9: no id of this map server's pool is free for %s (#%u, coop_writer_gate %s): %s; a block of ids is asked for",
		    what ? what : "a create", n, calls::writer_gate_name(setting),
		    refused ? "refused, nothing is created" : "it goes on with a stock id, which the world refuses (IdRange) and the repair releases");
	return !refused;
}
} // namespace id_pool
} // namespace srv
} // namespace coop
