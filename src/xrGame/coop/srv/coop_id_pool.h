// Сервер: только сервер мира и серверы карт (docs/MODES.md)
// Anomaly Coop — a map server's own pool of server ids, as its mode answers the stock id hooks (xrCoop/coop_mode.h Mode::new_id,
// Mode::may_create; xrServer::PerformIDgen and CoopMayCreate ask them). The pool is the slice of the map server's number and the
// blocks its world gives it (srv/coop_levels_xfer.cpp leader_free_id): the world refuses a Spawn under an id outside it (IdRange).
// take_new is the pure order of a new id (the unit tests run it); take and may_create are the engine's, in coop_id_pool.cpp.
#pragma once

#include <cstdint>

#include "../../../xrCoop/coop_mode.h"

namespace coop
{
namespace srv
{
namespace id_pool
{
// A new id: one asked by number (a switch online, a lease, a reserved id) is the stock generator's to give as asked, and the pool is
// not looked at (an empty pool asks its world for a block). For kNoId the next free id of the pool (`own_free`, kNoId when none);
// with none left the stock generator's any free id, outside the pool, which `took_stock` reports: a stock chain that already runs
// cannot take a refusal, so the id is given, never silently. One stock call per new id.
template <class OwnFree, class TookStock>
uint16_t take_new(uint16_t id, StockIds& stock, OwnFree&& own_free, TookStock&& took_stock)
{
	if (id != kNoId)
		return stock.take(id);
	const uint16_t own = own_free();
	if (own != kNoId)
		return stock.take(own);
	const uint16_t given = stock.take(kNoId);
	took_stock(given);
	return given;
}

// Mode::new_id of a map server: take_new over this process's pool, the stock id logged (the first lines, then every 100th).
uint16_t take(uint16_t id, StockIds& stock);
// Mode::may_create of a map server: true while its pool has a free id; with none, as coop_writer_gate says of the start of a create
// (xrCoop/coop_writer_gate.h no_id: refused under enforce, logged and goes on under log). The empty pool asks its world for a block.
bool may_create(const char* what);
} // namespace id_pool
} // namespace srv
} // namespace coop
