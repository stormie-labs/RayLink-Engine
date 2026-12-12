#pragma once

class CSE_Abstract;
class CSE_ALifeDynamicObject;
class CSE_ALifeOnlineOfflineGroup;
class NET_Packet;

namespace coop::spawn_commit
{
// Seal only after stock registry work completes, even if local spawn ran inline.
class SwitchScope
{
	u16 id_ = 0;
	u64 token_ = 0;

public:
	SwitchScope(CSE_ALifeDynamicObject* object, bool update_registries);
	explicit SwitchScope(CSE_ALifeOnlineOfflineGroup* squad);
	~SwitchScope();
};

// Stock initial switches precede the local client's connection-data request.
bool defer_local_spawn(const CSE_Abstract* entity);
bool stamp_local_spawn(NET_Packet& packet, const CSE_Abstract* entity, bool local, bool connecting = false);
void discard(const NET_Packet& packet);

// Removes the local trailer before the stock reader sees the packet. A requeue restores it.
class Receipt
{
	NET_Packet& packet_;
	u16 id_ = 0;
	u64 token_ = 0;
	bool stale_ = false;
	bool deferred_ = false;
	bool success_ = false;

public:
	explicit Receipt(NET_Packet& packet);
	~Receipt();
	bool stale() const { return stale_; }
	bool no_factory(const CSE_Abstract* entity) const;
	bool bad_read(bool read, CSE_Abstract*& entity) const;
	void defer();
	void succeed() { success_ = true; }
};

bool online_for_publication(const CSE_ALifeDynamicObject* object, bool stock_online_here);
void after_stock_online(CSE_ALifeDynamicObject* object);
bool needs_offline_publication(const CSE_ALifeDynamicObject* object);
void stock_offline(CSE_ALifeDynamicObject* object, bool publish);
// A flag-only roster match does not prove that a living mirror NPC has its local body.
bool mirror_body_missing(const CSE_ALifeDynamicObject* object);
bool mirror_spawn_pending(const CSE_ALifeDynamicObject* object);
// The authority still wants this NPC online. A new explicit confirmation may reopen an exhausted local attempt.
void repair_mirror(CSE_ALifeDynamicObject* object, bool confirmed = false);
void forget(u16 id);
// The squad's last switches rolled back in a row: its next switch waits (a bounded backoff; a published switch ends the run).
bool held_back(const CSE_ALifeOnlineOfflineGroup* squad);
void reset();
void frame();
}
