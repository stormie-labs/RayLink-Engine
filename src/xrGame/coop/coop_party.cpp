#include "stdafx.h"
#include "pch_script.h"
#include "coop_party.h"
#include "coop_join.h"
#include "coop_levels.h"
#include "coop_manager.h"
#include "coop_net.h"
#include "coop_world.h"
#include "relation_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include <cstring>
#include "coop_lua.h"
#include "coop_script.h"
#include "xrCoop/coop_consent.h"

#include <algorithm>
#include <map>
#include <vector>

namespace coop::party
{
namespace
{
constexpr u8 kMaxMembers = 5;
constexpr u64 kInviteMs = 20000;
enum class Op : u8 { Invite, Answer, Leave, Kick, State, Invitation, Closed };
enum class Result : u8 { Unavailable, Declined, Accepted, Expired, Cancelled, Full, Hostile };

struct Group
{
	PeerId leader = kInvalidPeer;
	std::vector<PeerId> members;
};

struct Pending
{
	consent::Invitation invitation;
	u32 group;
	u16 level;
};

std::map<u32, Group> groups;
std::map<PeerId, u32> membership;
std::map<PeerId, Pending> invitations;
u32 serial = 0;
u64 next_faction_check = 0;
u32 my_group = 0;
Group my_members;
consent::Invitation incoming{};
int last_result = -1;

u32 group_of(PeerId peer)
{
	const auto found = membership.find(peer);
	return found == membership.end() ? 0 : found->second;
}

bool present(PeerId peer)
{
	const auto* info = mgr().session().peer(peer);
	const u16 character = join::proxy_of_peer(peer);
	return peer != kHostPeer && info && info->plays && info->state == PeerState::Joined &&
	    character != kNoId && join::host_player_in_world(character);
}

void send_state(PeerId peer)
{
	const u32 id = group_of(peer);
	Writer w;
	w.u8(u8(Op::State));
	w.u32(id);
	if (id)
	{
		const auto& group = groups.at(id);
		w.u32(group.leader);
		w.u8(u8(group.members.size()));
		for (PeerId member : group.members)
			w.u32(member);
	}
	net::host_send(peer, Msg::PartyOp, w);
}

void result(PeerId peer, u32 id, Result value)
{
	Writer w;
	w.u8(u8(Op::Closed));
	w.u32(id);
	w.u8(u8(value));
	net::host_send(peer, Msg::PartyOp, w);
}

void close(std::map<PeerId, Pending>::iterator at, Result value)
{
	const auto invitation = at->second.invitation;
	invitations.erase(at);
	result(invitation.sender, invitation.id, value);
	result(invitation.recipient, invitation.id, value);
}

void cancel_involving(PeerId peer)
{
	for (auto it = invitations.begin(); it != invitations.end();)
	{
		const auto at = it++;
		if (at->second.invitation.seat(peer) >= 0)
			close(at, Result::Cancelled);
	}
}

void remove(PeerId peer, bool disconnected = false)
{
	cancel_involving(peer);
	const u32 id = group_of(peer);
	if (!id)
		return;
	if (!disconnected)
	{
		const u16 character = join::proxy_of_peer(peer);
		if (character != 0xffff)
			script::queue_callback("coop_quest_character_detached", {script::cb_int(character), script::cb_bool(false)});
	}
	auto& group = groups.at(id);
	membership.erase(peer);
	group.members.erase(std::find(group.members.begin(), group.members.end(), peer));
	send_state(peer);
	if (group.members.size() == 1)
	{
		const PeerId last = group.members.front();
		cancel_involving(last);
		membership.erase(last);
		groups.erase(id);
		send_state(last);
		return;
	}
	if (group.leader == peer)
		group.leader = group.members.front();
	for (PeerId member : group.members)
		send_state(member);
}

bool hostile_peers(PeerId first, PeerId second)
{
	const auto* a = smart_cast<CSE_ALifeHumanStalker*>(world::server_entity(join::proxy_of_peer(first)));
	const auto* b = smart_cast<CSE_ALifeHumanStalker*>(world::server_entity(join::proxy_of_peer(second)));
	return a && b && factions_hostile(a->Community(), b->Community());
}

bool can_join(PeerId candidate, PeerId sender, u32 id)
{
	if (!id)
		return !hostile_peers(candidate, sender);
	const auto& members = groups.at(id).members;
	return std::none_of(members.begin(), members.end(), [candidate](PeerId member)
	{
		return hostile_peers(candidate, member);
	});
}

void invite(PeerId from, PeerId to)
{
	const u32 id = group_of(from);
	const u16 level = levels::level_of_player(from);
	if (from == to || !present(to) || group_of(to) || invitations.count(to) ||
	    level == levels::wire::kNoLevel || level != levels::level_of_player(to))
	{
		result(from, 0, Result::Unavailable);
		return;
	}
	if (id && groups.at(id).members.size() >= kMaxMembers)
	{
		result(from, 0, Result::Full);
		return;
	}
	if (!can_join(to, from, id))
	{
		result(from, 0, Result::Hostile);
		return;
	}
	if (++serial == 0)
		++serial;
	const u32 token = serial;
	invitations.emplace(to, Pending{{token, consent::Kind::Party, from, to, mgr().now_ms() + kInviteMs}, id, level});
	Writer w;
	w.u8(u8(Op::Invitation));
	w.u32(token);
	w.u32(from);
	net::host_send(to, Msg::PartyOp, w);
}

void answer(PeerId from, u32 token, bool accept)
{
	auto it = invitations.find(from);
	if (it == invitations.end() || it->second.invitation.id != token)
		return;
	Pending pending = it->second;
	const PeerId sender = pending.invitation.sender;
	if (mgr().now_ms() >= pending.invitation.deadline)
		return close(it, Result::Expired);
	if (!pending.invitation.answer(from, accept, mgr().now_ms()))
		return;
	if (!accept)
		return close(it, Result::Declined);
	if (!present(sender) || pending.level != levels::level_of_player(sender) ||
	    pending.level != levels::level_of_player(from) || group_of(from) || group_of(sender) != pending.group)
		return close(it, Result::Unavailable);
	if (pending.group && groups.at(pending.group).members.size() >= kMaxMembers)
		return close(it, Result::Full);

	if (!can_join(from, sender, pending.group))
		return close(it, Result::Hostile);

	const u32 id = pending.group ? pending.group : token;
	if (!pending.group)
	{
		groups.emplace(id, Group{sender, {sender}});
		membership.emplace(sender, id);
	}
	auto& group = groups.at(id);
	group.members.push_back(from);
	membership.emplace(from, id);
	close(it, Result::Accepted);
	cancel_involving(from);
	if (!pending.group)
		cancel_involving(sender);
	for (PeerId member : group.members)
		send_state(member);
}

void server_op(PeerId from, Reader& r)
{
	if (!g_coop_dedicated || !is_world_server() || !present(from))
		return;
	const auto op = Op(r.u8());
	if (!r.ok())
		return;
	if (op == Op::Leave && !r.remaining())
		return remove(from);
	if (op != Op::Invite && op != Op::Kick && op != Op::Answer)
		return;
	const u32 value = r.u32();
	const u8 accept = op == Op::Answer ? r.u8() : 0;
	if (!r.ok() || r.remaining() || accept > 1)
		return;
	if (op == Op::Invite)
		return invite(from, value);
	if (op == Op::Answer)
		return answer(from, value, accept != 0);

	const u32 id = group_of(from);
	if (id && value != from && group_of(value) == id && groups.at(id).leader == from)
		remove(value);
}

void client_op(PeerId from, Reader& r)
{
	if (from != kHostPeer || !is_live_mirror() || !levels::split())
		return;
	const auto op = Op(r.u8());
	const u32 id = r.u32();
	if (!r.ok())
		return;
	switch (op)
	{
	case Op::Invitation:
	{
		const PeerId sender = r.u32();
		if (r.ok() && !r.remaining())
		{
			incoming = {id, consent::Kind::Party, sender, mgr().self(), 0};
		}
		break;
	}
	case Op::Closed:
	{
		const u8 value = r.u8();
		if (!r.ok() || r.remaining() || value > u8(Result::Hostile))
			break;
		if (incoming.id == id)
			incoming = {};
		last_result = value;
		break;
	}
	case Op::State:
	{
		Group group;
		if (id)
		{
			group.leader = r.u32();
			const u8 count = r.u8();
			if (count < 2 || count > kMaxMembers)
				break;
			for (u8 i = 0; i < count; ++i)
				group.members.push_back(r.u32());
		}
		if (r.ok() && !r.remaining())
		{
			my_group = id;
			my_members = std::move(group);
		}
		break;
	}
	default: break;
	}
}

bool send(Op op, u32 id = 0, bool accept = false)
{
	if (!is_live_mirror() || !levels::split())
		return false;
	Writer w;
	w.u8(u8(op));
	if (op != Op::Leave)
		w.u32(id);
	if (op == Op::Answer)
		w.boolean(accept);
	net::client_send(Msg::PartyOp, w);
	return true;
}
}

bool factions_hostile(CHARACTER_COMMUNITY_INDEX first, CHARACTER_COMMUNITY_INDEX second)
{
	const auto base = [](CHARACTER_COMMUNITY_INDEX index)
	{
		if (index == NO_COMMUNITY_INDEX)
			return index;
		const shared_str id = CHARACTER_COMMUNITY::IndexToId(index, shared_str(), true);
		if (id.size() > 6 && std::strncmp(id.c_str(), "actor_", 6) == 0)
			return CHARACTER_COMMUNITY::IdToIndex(shared_str(id.c_str() + 6), index, true);
		return index;
	};
	first = base(first);
	second = base(second);
	if (first == NO_COMMUNITY_INDEX || second == NO_COMMUNITY_INDEX)
		return false;
	const int neutral = pSettings->r_s16(GAME_RELATIONS_SECT, "attitude_neutal_threshold");
	const auto enemy = [neutral](CHARACTER_GOODWILL value) { return value != NO_GOODWILL && value < neutral; };
	return enemy(RELATION_REGISTRY().GetCommunityRelation(first, second)) ||
	    enemy(RELATION_REGISTRY().GetCommunityRelation(second, first));
}

bool client_shows_peer(PeerId peer)
{
	return !levels::split() || std::find(my_members.members.begin(), my_members.members.end(), peer) != my_members.members.end();
}

void install_server(Session& session) { session.on(Msg::PartyOp, &server_op); }
void install_client(Endpoint& endpoint) { endpoint.on(Msg::PartyOp, &client_op); }

void reset()
{
	groups.clear();
	next_faction_check = 0;
	membership.clear();
	invitations.clear();
	my_group = 0;
	my_members = {};
	incoming = {};
	last_result = -1;
}

void frame()
{
	if (!g_coop_dedicated || !is_world_server())
		return;
	const u64 now = mgr().now_ms();
	if (now >= next_faction_check)
	{
		next_faction_check = now + 1000;
		std::vector<PeerId> conflicts;
		for (const auto& entry : groups)
		{
			std::vector<PeerId> compatible;
			for (PeerId member : entry.second.members)
			{
				if (std::any_of(compatible.begin(), compatible.end(), [member](PeerId other)
				    { return hostile_peers(member, other); }))
					conflicts.push_back(member);
				else
					compatible.push_back(member);
			}
		}
		for (PeerId member : conflicts)
			remove(member);
	}
	for (auto it = invitations.begin(); it != invitations.end();)
	{
		const auto at = it++;
		if (now >= at->second.invitation.deadline)
			close(at, Result::Expired);
	}
}

void on_peer_left(PeerId peer)
{
	if (g_coop_dedicated && is_world_server())
		remove(peer, true);
}

void on_ready(PeerId peer)
{
	if (g_coop_dedicated && is_world_server())
		send_state(peer);
}

void on_level_change(PeerId peer)
{
	if (g_coop_dedicated && is_world_server())
		cancel_involving(peer);
}

int lua_invite(lua_State* L)
{
	u32 peer = 0;
	lua_pushboolean(L, lua_api::arg_whole_u32(L, 1, kInvalidPeer - 1, peer) && send(Op::Invite, peer));
	return 1;
}

int lua_answer(lua_State* L)
{
	u32 token = 0;
	lua_pushboolean(L, lua_isboolean(L, 2) && lua_api::arg_whole_u32(L, 1, 0xffffffffu, token) &&
	    incoming.id && incoming.id == token && send(Op::Answer, token, lua_toboolean(L, 2) != 0));
	return 1;
}

int lua_leave(lua_State* L)
{
	lua_pushboolean(L, my_group && send(Op::Leave));
	return 1;
}

int lua_kick(lua_State* L)
{
	u32 peer = 0;
	lua_pushboolean(L, my_group && lua_api::arg_whole_u32(L, 1, kInvalidPeer - 1, peer) && send(Op::Kick, peer));
	return 1;
}

int lua_quest_characters(lua_State* L)
{
	u32 peer = 0;
	if (!g_coop_dedicated || !is_world_server() ||
	    !lua_api::arg_whole_u32(L, 1, kInvalidPeer - 1, peer) || !present(peer))
		return 0;

	lua_newtable(L);
	int index = 0;
	const auto add = [&](PeerId member)
	{
		const u16 character = join::proxy_of_peer(member);
		if (character != kNoId)
		{
			lua_pushnumber(L, character);
			lua_rawseti(L, -2, ++index);
		}
	};
	const u32 id = group_of(peer);
	if (id)
		for (PeerId member : groups.at(id).members)
			add(member);
	else
		add(peer);
	return 1;
}

int lua_state(lua_State* L)
{
	lua_newtable(L);
	if (my_group)
	{
		lua_pushnumber(L, my_group);
		lua_setfield(L, -2, "id");
		lua_pushnumber(L, my_members.leader);
		lua_setfield(L, -2, "leader");
	}
	lua_newtable(L);
	int index = 0;
	for (PeerId member : my_members.members)
	{
		lua_pushnumber(L, member);
		lua_rawseti(L, -2, ++index);
	}
	lua_setfield(L, -2, "members");
	if (incoming.id)
	{
		lua_pushnumber(L, incoming.id);
		lua_setfield(L, -2, "invite_id");
		lua_pushnumber(L, incoming.sender);
		lua_setfield(L, -2, "inviter");
	}
	if (last_result >= 0)
	{
		lua_pushinteger(L, last_result);
		lua_setfield(L, -2, "result");
		if (lua_toboolean(L, 1))
			last_result = -1;
	}
	return 1;
}
}
