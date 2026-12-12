// Anomaly Coop — a client's character arriving on a new level: where it stands, how healthy it is, and the journal of the
// transition window (a client that walks through a level changer with the group must not lose health or break a leg).
//
// Where. The host puts each moving client's character beside the level changer's point (coop_join.cpp host_place_movers,
// 1.5 m around it) and a late one beside the host (bring_proxy_to_level) at the height of that point: the host still stands
// on the old level and has no ground of the new one. Single player puts the actor on the designer's point itself. On a
// slope, at a wall or at a cliff the point beside it is in the air (a fall: a mod's body health
// script gives a fall to a leg) or under the ground (the actor's feet in the hill: he drops through the level). The host marks such a character
// (`placed = 1` and the group's point of arrival `placed_at` in the [coop] block of its custom data, mark_placed); the client,
// once its new level graph is loaded (alife_storage_manager.cpp, after the objects are registered), puts its actor on the
// ground with place(): its own point when the AI map has ground under it within [-kMaxDrop, +kMaxRise], else the first of a
// ring around the point of arrival that has, else that point (anchor_of). The host clears the mark when the player is in the
// world (WorldLoaded).
//
// Health. The role swap gave the client's actor the health of its NPC proxy on the host (an unharmable stalker, 1.0) and
// only after the client went live coop_equip.cpp client_restore_vitals set the player's own health: a drop of up to 0.95
// in one frame, which every script that watches the health (a mod's body health script: a hit on a random body part
// that may break a leg) takes for damage. The actor now spawns with the health of the player's last report (spawn_health).
//
// Journal. One line per player per transition (rate-limited by the caller): the vitals before leaving and kWindowMs after
// arriving, and where the health went in between: hits (what, how much, by whom, which bone; dropped ones counted), co-op
// applies (the swap, the restore, a revive) and the condition's own update (the rest: bleeding, radiation, hunger, regen).
// Pure C++17, header-only, no engine dependencies: used by xrGame and by the unit-test exe.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "coop_checkpoint_rules.h" // checkpoint::ini_get / ini_set / ini_erase

namespace coop
{
namespace arrival
{
constexpr float kLift = 0.2f; // above the AI map's plane: a drop of 0.2 m (2 m/s), far below a fall that hurts
constexpr float kMaxRise = 1.5f; // ground this much above the point still counts (the point is inside the slope)
constexpr float kMaxDrop = 3.f; // ... and this much below it (the point is above the slope); further: another floor or a cliff
constexpr float kRing = 1.5f; // the host's ring around the level changer's point (coop_join.cpp host_place_movers)
constexpr float kMinSpawnHealth = 0.05f; // as client_restore_vitals: a player is never brought into a world dying
constexpr uint64_t kWindowMs = 10000; // the journal's window after arriving
constexpr int kVitalsCount = 6; // health, satiety, radiation, psy, power, bleeding (coop_equip.cpp Vitals)
constexpr size_t kMaxNotes = 8;

struct Point
{
	float x = 0.f, y = 0.f, z = 0.f;
};

// The ground under (x, z) at or below probe_y: the AI vertex there (CLevelGraph::vertex_id) and its plane's height. false:
// the AI map has nothing there.
using Ground = std::function<bool(float x, float probe_y, float z, float& ground_y, uint32_t& vertex)>;

enum class How
{
	Snapped, // his own point, on the ground under it
	Moved, // another place around the level changer's point, on its ground
	NoGround, // no ground anywhere near: the point stays as the host wrote it
};

struct Placed
{
	Point at;
	How how = How::NoGround;
	float ground_y = 0.f;
	float drop = 0.f; // his own point's height over the ground under it (+ a fall, - under the ground), when it had ground
	bool had_ground = false;
	uint32_t vertex = 0xffffffffu;
};

inline const char* how_name(How h)
{
	switch (h)
	{
	case How::Snapped: return "snapped";
	case How::Moved: return "moved";
	case How::NoGround: return "no ground";
	}
	return "?";
}

// Ground at height `ground_y` counts as the ground under a point at height `y`: at most kMaxRise above it (the point is inside
// the slope) and kMaxDrop below it (the point is above the slope); further it is another floor or the foot of a cliff.
inline bool in_band(float y, float ground_y)
{
	return std::isfinite(ground_y) && ground_y <= y + kMaxRise && ground_y >= y - kMaxDrop;
}

// One candidate: the ground under it within the band, and the candidate put on it.
inline bool on_ground(const Point& c, const Ground& ground, Point& out, float& ground_y, uint32_t& vertex)
{
	float gy = 0.f;
	uint32_t v = 0xffffffffu;
	if (!ground || !ground(c.x, c.y + kMaxRise, c.z, gy, v) || !in_band(c.y, gy))
		return false;
	out = c;
	out.y = gy + kLift;
	ground_y = gy;
	vertex = v;
	return true;
}

// own: where the host put him; anchor: the point of arrival (anchor_of). See the header.
inline Placed place(const Point& own, const Point& anchor, const Ground& ground)
{
	Placed p;
	p.at = own;
	float gy = 0.f;
	uint32_t v = 0xffffffffu;
	Point put;
	{
		// how far his own point was from the ground, for the log (the column's ground, whatever the band)
		float any = 0.f;
		uint32_t vv = 0;
		if (ground && ground(own.x, own.y + kMaxRise, own.z, any, vv) && std::isfinite(any))
		{
			p.had_ground = true;
			p.drop = own.y - any;
		}
	}
	if (on_ground(own, ground, put, gy, v))
	{
		p.at = put;
		p.how = How::Snapped;
		p.ground_y = gy;
		p.vertex = v;
		return p;
	}
	static const float kAround[][2] = {
	    {kRing, 0.f}, {0.f, kRing}, {-kRing, 0.f}, {0.f, -kRing}, {kRing, kRing}, {-kRing, -kRing}, {kRing, -kRing}, {0.f, 0.f}};
	for (const auto& d : kAround)
	{
		Point c = anchor;
		c.x += d[0];
		c.z += d[1];
		if (on_ground(c, ground, put, gy, v))
		{
			p.at = put;
			p.how = How::Moved;
			p.ground_y = gy;
			p.vertex = v;
			return p;
		}
	}
	return p;
}

// --- a respawn point on the ground

enum class Settle : uint8_t
{
	Ground, // on the ground under the point (the plane of that vertex)
	Vertex, // no ground within the band, or it is the floor below the point's own: at the vertex the point was stored with
	AsIs, // no ground and no vertex: the point as it is
};

// Ground found more than this under a point is not the floor it was stored on when the point's own vertex lies more than this
// over that ground and nearer the point's height (a stair, a landing, an upper storey whose own floor has no vertex in the
// point's cell, with the floor below in it). Below this, a start kLift over the found ground clears what lies between: the
// actor's character stands on a wheel of 0.3 m radius (actor.ltx ph_box sizes), which climbs out of 0.5 m of a step.
constexpr float kOtherFloor = 0.5f;

// The ground at `ground_y` under a point at `y` is the floor below the one of its own vertex at `own_y`.
inline bool floor_below(float y, float ground_y, float own_y)
{
	return std::isfinite(own_y) && ground_y < y - kOtherFloor && own_y - ground_y > kOtherFloor &&
		std::fabs(own_y - y) < y - ground_y;
}

struct Settled
{
	Point at;
	Settle how = Settle::AsIs;
	uint32_t vertex = 0xffffffffu;
};

inline const char* settle_name(Settle s)
{
	switch (s)
	{
	case Settle::Ground: return "on the ground under it";
	case Settle::Vertex: return "at its own vertex";
	case Settle::AsIs: return "as it is";
	}
	return "?";
}

// Where a player comes back to life: the point a respawn chose (a checkpoint, the anchor, the arrival point, where the body
// lies) is put where an AI vertex is walkable, as a placed arrival is. A stored position is not always on the ground: a
// checkpoint keeps where the actor stood (a stair, a ledge without a vertex), a body sinks into a floor, a server entity's
// position may be stale; on a level with floors above each other such a point can be under the floor it belongs to. On the
// ground under it within the band its height is that vertex's plane (the respawn adds its own lift); else, at `own`: the
// vertex the point was stored with (its centre on its plane) when there is one; else the point stays as it is. The ground
// under it gives way to `own` when it is the floor below the point's own (floor_below): the probe takes the nearest vertex
// of the point's cell at or below it, and on a stair or a landing whose cell has no vertex of its own that is the floor
// under it.
// A point already on its ground keeps where it is across and takes the plane's height: a vertex plane runs through a stair's
// steps (a tread is at most half a rise over it, under kLift).
inline Settled settle(const Point& p, const Ground& ground, const Point* own, uint32_t own_vertex)
{
	Settled s;
	s.at = p;
	float gy = 0.f;
	uint32_t v = 0xffffffffu;
	Point lifted;
	if (on_ground(p, ground, lifted, gy, v) && !(own && v != own_vertex && floor_below(p.y, gy, own->y)))
	{
		s.at.y = gy;
		s.how = Settle::Ground;
		s.vertex = v;
		return s;
	}
	if (own)
	{
		s.at = *own;
		s.how = Settle::Vertex;
		s.vertex = own_vertex;
	}
	return s;
}

// A vertex's centre on its plane (CLevelGraph::vertex_position): where a rule that takes a vertex stands a player. false: no
// such vertex on this AI map.
using Centre = std::function<bool(uint32_t vertex, Point& at)>;

// The vertex of a point's own floor among the cells around it, for a point that comes without the vertex it was stored with
// (a respawn ordered by a process that has no AI map of its level). A query of the point's own cell cannot find it in the case
// floor_below names: that cell holds only the floor below (a stair, a landing, an upper storey whose floor has no vertex
// there), its neighbours hold his floor. Each of the 8 cells one `cell` away is probed kOtherFloor over the point (the probe's
// rule: the nearest vertex at or below, else the nearest above); of the vertices found, the one whose centre lies nearest the
// point's height is his, the first found on a tie (the cells beside before the cells across a corner). false: no probe, no
// centres, no cell size or no vertex around; `own` and `vertex` are written only when one is found.
inline bool floor_around(const Point& p, float cell, const Ground& ground, const Centre& centre, Point& own, uint32_t& vertex)
{
	if (!ground || !centre || !std::isfinite(cell) || cell <= 0.f)
		return false;
	static const float kAround[][2] = {
	    {1.f, 0.f}, {0.f, 1.f}, {-1.f, 0.f}, {0.f, -1.f}, {1.f, 1.f}, {-1.f, -1.f}, {1.f, -1.f}, {-1.f, 1.f}};
	bool found = false;
	float nearest = 0.f;
	for (const auto& d : kAround)
	{
		float gy = 0.f;
		uint32_t v = 0xffffffffu;
		Point c;
		if (!ground(p.x + d[0] * cell, p.y + kOtherFloor, p.z + d[1] * cell, gy, v) || !centre(v, c))
			continue;
		const float off = std::fabs(c.y - p.y);
		if (!std::isfinite(off) || (found && off >= nearest))
			continue;
		found = true;
		nearest = off;
		own = c;
		vertex = v;
	}
	return found;
}

// --- the guard of an arrival
//
// From his WorldLoaded a player's character is online on the level and the creatures that waited there through his load see
// it at once, while his own game may not run yet: the catch-up of his join (all that went online meanwhile) can stall it for
// seconds. The process that leads his level drops every hit on his character until his game has run kGuardGraceMs without a
// stall (his state reports at most kGuardGapMs apart), until he acts (walks kGuardMoveM away from where his first report put
// him, or hits something), and never longer than kGuardMaxMs after his WorldLoaded.
constexpr uint64_t kGuardGraceMs = 3000;
constexpr uint64_t kGuardGapMs = 1000;
constexpr uint64_t kGuardMaxMs = 20000;
constexpr float kGuardMoveM = 2.f;

enum class GuardEnd : uint8_t
{
	None, // still guarded (or never began)
	Steady, // his game ran kGuardGraceMs
	Moved, // he walked off
	Acted, // he hit something
	Limit, // kGuardMaxMs since his WorldLoaded
};

inline const char* guard_end_name(GuardEnd e)
{
	switch (e)
	{
	case GuardEnd::None: return "still guarded";
	case GuardEnd::Steady: return "his game ran steadily";
	case GuardEnd::Moved: return "he walked off";
	case GuardEnd::Acted: return "he hit something";
	case GuardEnd::Limit: return "the longest guard";
	}
	return "?";
}

class Guard
{
public:
	// His WorldLoaded at `now`.
	void begin(uint64_t now)
	{
		*this = Guard();
		entered_ = now ? now : 1;
	}
	bool active() const { return entered_ != 0 && end_ == GuardEnd::None; }
	// A state report of his own machine at `at` (its time on this machine's clock), his position then.
	void report(uint64_t at, const float pos[3])
	{
		if (!active() || at < entered_ || (last_ && at <= last_))
			return; // the level he left, or a report older than the last one
		if (!have_first_)
		{
			for (int i = 0; i < 3; ++i)
				first_[i] = pos[i];
			have_first_ = true;
		}
		else
		{
			// on the ground plane: a fall where he arrived is not a walk
			const float dx = pos[0] - first_[0], dz = pos[2] - first_[2];
			if (dx * dx + dz * dz >= kGuardMoveM * kGuardMoveM)
			{
				end_ = GuardEnd::Moved;
				return;
			}
		}
		if (!steady_since_ || at > last_ + kGuardGapMs)
			steady_since_ = at;
		last_ = at;
	}
	// He hit something: he plays.
	void acted()
	{
		if (active())
			end_ = GuardEnd::Acted;
	}
	// True while a hit on his character is dropped. A guard whose time is over ends here (end() says why).
	bool protects(uint64_t now)
	{
		if (!active())
			return false;
		if (now >= entered_ + kGuardMaxMs)
			end_ = GuardEnd::Limit;
		else if (steady_since_ && last_ >= steady_since_ + kGuardGraceMs)
			end_ = GuardEnd::Steady;
		return end_ == GuardEnd::None;
	}
	void dropped_hit() { ++dropped_; }
	GuardEnd end() const { return end_; }
	uint64_t entered() const { return entered_; }
	unsigned dropped() const { return dropped_; }

private:
	uint64_t entered_ = 0;
	uint64_t steady_since_ = 0; // the first report of the current unbroken run of reports
	uint64_t last_ = 0; // the last report
	float first_[3] = {0.f, 0.f, 0.f}; // where his first report put him
	bool have_first_ = false;
	GuardEnd end_ = GuardEnd::None;
	unsigned dropped_ = 0;
};

// --- health

// The "vitals = h,s,r,p,w,b" line the host keeps in a proxy's custom data (coop_equip.cpp store_vitals).
inline bool parse_vitals(const char* ini, float (&v)[kVitalsCount])
{
	const char* at = ini ? std::strstr(ini, "vitals =") : nullptr;
	if (!at)
		return false;
	float t[kVitalsCount] = {};
	if (std::sscanf(at, "vitals = %f,%f,%f,%f,%f,%f", &t[0], &t[1], &t[2], &t[3], &t[4], &t[5]) != kVitalsCount)
		return false;
	for (int i = 0; i < kVitalsCount; ++i)
		v[i] = t[i];
	return true;
}

// The health the client's actor spawns with in the role swap: his own last report, else (a new character) the proxy's.
inline float spawn_health(const char* proxy_ini, float proxy_health)
{
	float v[kVitalsCount] = {};
	if (!parse_vitals(proxy_ini, v) || !std::isfinite(v[0]))
		return proxy_health;
	return std::fmin(std::fmax(v[0], kMinSpawnHealth), 1.f);
}

// --- wounds

constexpr float kWoundMax = 10.f; // CWound::AddHit clamps a wound's size there (Wound.cpp WOUND_MAX)

// coop_equip.cpp client_restore_vitals: the wounds of the actor's client data are the host's (the save is his) and always go;
// the player's own bleeding (his last report: CEntityCondition::BleedingSpeed = the wounds' sizes * bleed_speed_k) comes back
// as one wound of the size returned here, 0 = none. bleed_speed_k is measured on the actor (a unit wound), not assumed.
inline float restore_wounds(float own_bleeding, float bleed_speed_k)
{
	if (!std::isfinite(own_bleeding) || own_bleeding <= 0.f || !std::isfinite(bleed_speed_k) || bleed_speed_k <= 0.f)
		return 0.f;
	return std::fmin(own_bleeding / bleed_speed_k, kWoundMax);
}

// --- the host's mark: "this character was put on the new level blind"

inline bool placed_by_host(const std::string& ini)
{
	std::string v;
	return checkpoint::ini_get(ini, "coop", "placed", v) && v == "1";
}
// The mark carries the group's point of arrival (`placed_at`): the point the host's actor goes to. The vertex the host gives
// the character cannot stand for it: a trip of a script (a ChangeLevel) takes its vertex with level.vertex_id on the level it
// leaves, a number of another AI map.
inline void mark_placed(std::string& ini, const Point& at)
{
	checkpoint::ini_set(ini, "coop", "placed", "1");
	char b[96];
	std::snprintf(b, sizeof(b), "%.3f,%.3f,%.3f", at.x, at.y, at.z);
	checkpoint::ini_set(ini, "coop", "placed_at", b);
}
inline bool placed_at(const std::string& ini, Point& at)
{
	std::string v;
	Point p;
	if (!checkpoint::ini_get(ini, "coop", "placed_at", v) || std::sscanf(v.c_str(), "%f,%f,%f", &p.x, &p.y, &p.z) != 3 ||
	    !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
		return false;
	at = p;
	return true;
}
inline void clear_placed(std::string& ini)
{
	checkpoint::ini_erase(ini, "coop", "placed");
	checkpoint::ini_erase(ini, "coop", "placed_at");
}

// What place() searches around: the point of arrival the mark carries, else the centre of the vertex he was given (a mark
// without the point), else his own point.
inline Point anchor_of(const std::string& ini, const Point& own, const Point* vertex_at)
{
	Point at;
	if (placed_at(ini, at))
		return at;
	return vertex_at ? *vertex_at : own;
}

// --- which way he looks when he arrives
//
// The stock level change turns the actor to the exit's angles (CALifeUpdateManager::change_level: o_Angle = angles, then
// o_torso.yaw = angles.y, o_torso.pitch = angles.x, roll 0). A player's character the host or the world server moves to the new
// level gets the same: his actor takes its view and body from the character's o_torso and o_model in the role swap
// (coop_join_swap.cpp), and a teleport moves only the place.
struct Facing
{
	Point angles; // o_Angle
	float model = 0.f; // o_model
	float torso_yaw = 0.f, torso_pitch = 0.f, torso_roll = 0.f; // o_torso
};

inline Facing facing(const Point& angles)
{
	Facing f;
	f.angles = angles;
	f.model = angles.y;
	f.torso_yaw = angles.y;
	f.torso_pitch = angles.x;
	return f;
}

// --- the journal of one transition

struct Vitals4
{
	float health = -1.f, bleeding = 0.f, radiation = 0.f, satiety = 0.f;
};

class Journal
{
public:
	void begin(const char* kind, const char* to, const Vitals4& before, uint64_t now)
	{
		*this = Journal();
		active_ = true;
		kind_ = kind ? kind : "?";
		to_ = to ? to : "?";
		before_ = before;
		started_ = now;
	}
	bool active() const { return active_; }
	bool arrived_yet() const { return arrived_ != 0; }
	void set_to(const char* to)
	{
		if (to && *to)
			to_ = to;
	}

	// A health the co-op code set (the swap, the restore, a revive): its jump is not damage.
	void apply(const char* what, float from, float to)
	{
		if (!active_)
			return;
		pending_apply_ += to - from;
		char b[96];
		std::snprintf(b, sizeof(b), "%s %.3f->%.3f", what ? what : "?", from, to);
		note(b);
	}
	// A hit on the actor (blocked: dropped by co-op, e.g. behind the held loading screen).
	void hit(const char* type, float power, const char* who, int bone, bool blocked)
	{
		if (!active_)
			return;
		if (blocked)
		{
			++dropped_;
			return;
		}
		++hits_;
		pending_hit_ = true;
		char b[128];
		std::snprintf(b, sizeof(b), "%s %.3f by %s bone %d", type ? type : "?", power, who ? who : "?", bone);
		note(b);
	}
	void place(const char* text) { place_ = text ? text : ""; }

	// Every frame while the actor exists: the health change since the last frame goes to a hit (one came since), to the
	// co-op applies, or to the condition's own update.
	void frame(float health, uint64_t /*now*/)
	{
		if (!active_ || !std::isfinite(health))
			return;
		if (last_ < 0.f)
		{
			last_ = health; // the first frame of the new actor: what it spawned with
			pending_apply_ = 0.f;
			pending_hit_ = false;
			return;
		}
		float d = health - last_ - pending_apply_;
		coop_ += pending_apply_;
		if (pending_hit_)
			hits_delta_ += d;
		else
			own_ += d;
		last_ = health;
		pending_apply_ = 0.f;
		pending_hit_ = false;
	}
	void arrived(uint64_t now)
	{
		if (active_ && !arrived_)
			arrived_ = now ? now : 1;
	}
	bool due(uint64_t now) const { return active_ && arrived_ && now >= arrived_ + kWindowMs; }
	// Gives up a journal whose world never came (a stuck load): the line says so.
	bool stale(uint64_t now, uint64_t limit_ms) const { return active_ && !arrived_ && now >= started_ + limit_ms; }

	std::string finish(const Vitals4& after)
	{
		char b[512];
		std::snprintf(b, sizeof(b),
		    "%s to '%s': before hp %.3f bleed %.3f rad %.3f sat %.3f -> after hp %.3f bleed %.3f rad %.3f sat %.3f; "
		    "hp change: hits %.3f, own %.3f, coop %.3f; %u hit(s), %u dropped",
		    kind_.c_str(), to_.c_str(), before_.health, before_.bleeding, before_.radiation, before_.satiety, after.health,
		    after.bleeding, after.radiation, after.satiety, hits_delta_, own_, coop_, hits_, dropped_);
		std::string line = b;
		if (!place_.empty())
			line += "; place " + place_;
		if (!notes_.empty())
		{
			line += "; events:";
			for (size_t i = 0; i < notes_.size(); ++i)
				line += (i ? ", " : " ") + notes_[i];
			if (notes_dropped_)
				line += ", +" + std::to_string(notes_dropped_) + " more";
		}
		*this = Journal();
		return line;
	}

private:
	void note(const char* text)
	{
		if (notes_.size() < kMaxNotes)
			notes_.push_back(text);
		else
			++notes_dropped_;
	}

	bool active_ = false;
	std::string kind_, to_, place_;
	Vitals4 before_;
	uint64_t started_ = 0, arrived_ = 0;
	float last_ = -1.f, pending_apply_ = 0.f, hits_delta_ = 0.f, own_ = 0.f, coop_ = 0.f;
	bool pending_hit_ = false;
	unsigned hits_ = 0, dropped_ = 0, notes_dropped_ = 0;
	std::vector<std::string> notes_;
};
} // namespace arrival
} // namespace coop
