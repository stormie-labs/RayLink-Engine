// Anomaly Coop - the looping path of a moving zone across machines.
//
// A script may move a zone every frame by a step that depends on the frame time. Each machine then rolls its own path and
// steps it by its own frame rate, while that zone is also the damage: a player's own anomaly damage comes from his copy of the
// zone. Players would see the zone in different places, and a client's damage would be away from the zone of the host.
//
// So the process that leads the map rolls the path and hands it to the engine (coop.loop_path), and the engine runs it on
// every machine by one rule, with no frame time in it: the path runs on the clock of the machine in ticks of the rule. Its
// viewers get the path and the time it has run (ZoneState kind Paths) and put their copy of the zone on it; a player who comes
// later gets the same, with the time it has run by then.
//
// The numbers of a path are the script's: the script that moves a section of zones registers its rule on every machine
// (coop.loop_path_rule): the tick, the radians of one degree of its sine, the height step the zone follows, the bounds of the
// amplitudes and of the steps, and how far from its origin a copy may stand. The engine checks only that a rule makes a path
// that can run (kMax* below).
//
// Rule, per tick n since the path started (it repeats after period_ticks):
//   i = (i0 + i_step * n) mod 360, j = (j_step * n) mod 360               whole degrees
//   x = origin.x + sin(i * rad_per_degree) * x_mod, z = origin.z + sin(j * rad_per_degree) * z_mod
//   y = the ground under the point (the level graph's vertex under x, the spawn height, z) when it is less than max_step_y from
//       the height of the step before, else the spawn height. It is run twice round the path and the second round kept: the
//       same on every machine, whenever the path started there.
//
// Wire (Msg::ZoneState kind 2 Paths, reliable, from the process that leads the map to the players of that map):
//   u16 count, count x {u16 zone (host numbering), u32 section hash (fnv1a32 of the zone's section), vec3 origin, u16 i0,
//   u8 i_step, u8 j_step, f32 x_mod, f32 z_mod, u32 phase_ms (time the path had run when it left, modulo its period)}
// A viewer runs a path only under the rule of that section here, and puts its copy on it only when the copy has that section
// and stands within the rule's reach of the origin.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

#include "coop_hash.h"
#include "coop_ids.h"
#include "coop_wire.h"

namespace coop
{
namespace looppath
{
constexpr uint32_t kCircle = 360; // the angles are whole degrees
constexpr uint8_t kMaxStep = 255; // i_step and j_step are u8 on the wire
constexpr float kMaxCoord = 100000.f; // a level is a few km wide
constexpr float kAmplitudeSlack = 0.001f; // a float that went through Lua and the wire
constexpr uint16_t kMaxPathsPerMessage = 4000; // the u16 count of a Batcher with count16
constexpr uint64_t kPendingTtlMs = 300000; // a viewer keeps a path for a copy that is not here yet this long
constexpr size_t kMaxRules = 64; // sections with a rule

// The bounds of a rule: a path under it runs and stays near its origin.
constexpr uint32_t kMaxTickMs = 1000;
constexpr double kMaxRadPerDegree = 0.1;
constexpr float kMaxStepYBound = 100.f;
constexpr float kMaxAmplitudeBound = 100.f;
constexpr float kMaxReach = 1000.f;

// The rule of one section of zones, as its script registers it.
struct Rule
{
	uint32_t tick_ms = 0; // one step of the angles
	double rad_per_degree = 0.0; // the radians of one degree of the script's sine
	float max_step_y = 0.f; // the ground is followed while it moves less than this per tick
	float min_amplitude = 0.f; // |x_mod| and |z_mod|, metres
	float max_amplitude = 0.f;
	uint8_t max_i_step = 0; // i_step and j_step: 1 .. these
	uint8_t max_j_step = 0;
	float reach = 0.f; // a copy farther from the origin than this is not the zone the path was rolled for
};

inline bool finite_in(double v, double lo, double hi) { return std::isfinite(v) && v > lo && v <= hi; }

inline bool rule_ok(const Rule& r)
{
	return r.tick_ms >= 1 && r.tick_ms <= kMaxTickMs && finite_in(r.rad_per_degree, 0.0, kMaxRadPerDegree) &&
		finite_in(r.max_step_y, 0.0, kMaxStepYBound) && finite_in(r.min_amplitude, 0.0, kMaxAmplitudeBound) &&
		finite_in(r.max_amplitude, 0.0, kMaxAmplitudeBound) && r.min_amplitude <= r.max_amplitude && r.max_i_step >= 1 &&
		r.max_j_step >= 1 && finite_in(r.reach, 0.0, kMaxReach);
}

inline bool same_rule(const Rule& a, const Rule& b)
{
	return a.tick_ms == b.tick_ms && a.rad_per_degree == b.rad_per_degree && a.max_step_y == b.max_step_y &&
		a.min_amplitude == b.min_amplitude && a.max_amplitude == b.max_amplitude && a.max_i_step == b.max_i_step &&
		a.max_j_step == b.max_j_step && a.reach == b.reach;
}

// The registered rules, by section hash. A script registers at every game start: the same rule again is accepted, another rule
// for a section that has one is refused (two scripts would move one zone).
class Rules
{
public:
	enum class Add : uint8_t
	{
		Added,
		Same,
		Bad, // the rule cannot make a path that runs
		Taken, // the section has another rule
		Full,
	};

	Add add(uint32_t hash, const Rule& rule)
	{
		if (!rule_ok(rule))
			return Add::Bad;
		if (const Rule* had = find(hash))
			return same_rule(*had, rule) ? Add::Same : Add::Taken;
		if (m_count >= kMaxRules)
			return Add::Full;
		m_entries[m_count].hash = hash;
		m_entries[m_count].rule = rule;
		++m_count;
		return Add::Added;
	}

	const Rule* find(uint32_t hash) const
	{
		for (size_t i = 0; i < m_count; ++i)
			if (m_entries[i].hash == hash)
				return &m_entries[i].rule;
		return nullptr;
	}

	size_t size() const { return m_count; }
	void clear() { m_count = 0; }

private:
	struct Entry
	{
		uint32_t hash = 0;
		Rule rule;
	};
	Entry m_entries[kMaxRules];
	size_t m_count = 0;
};

inline const char* add_text(Rules::Add a)
{
	switch (a)
	{
	case Rules::Add::Added: return "registered";
	case Rules::Add::Same: return "registered already";
	case Rules::Add::Bad: return "a rule that makes no path";
	case Rules::Add::Taken: return "the section has another rule";
	case Rules::Add::Full: return "too many sections";
	}
	return "?";
}

struct Path
{
	uint16_t id = kNoId; // the zone: host numbering on the wire, local after the viewer maps it
	uint32_t section_hash = 0;
	float origin[3] = {0.f, 0.f, 0.f}; // the point it spawned at
	uint16_t i0 = 0; // start angle of i, degrees
	uint8_t i_step = 1;
	uint8_t j_step = 1;
	float x_mod = 0.f; // signed amplitude along x, metres
	float z_mod = 0.f; // along z
};

struct Point
{
	float x = 0.f, y = 0.f, z = 0.f;
};

// |v| without std::fabs (the engine marks it deprecated: C4995 in every file that includes this one).
inline float magnitude(float v) { return v < 0.f ? -v : v; }

inline bool coord_ok(float v) { return std::isfinite(v) && magnitude(v) < kMaxCoord; }

inline bool amplitude_ok(float a, const Rule& r)
{
	if (!std::isfinite(a))
		return false;
	const float m = magnitude(a);
	return m >= r.min_amplitude - kAmplitudeSlack && m <= r.max_amplitude + kAmplitudeSlack;
}

// Every path the rule lets its script roll, and nothing else.
inline bool valid(const Path& p, const Rule& r)
{
	return p.i0 < kCircle && p.i_step >= 1 && p.i_step <= r.max_i_step && p.j_step >= 1 && p.j_step <= r.max_j_step &&
		amplitude_ok(p.x_mod, r) && amplitude_ok(p.z_mod, r) && coord_ok(p.origin[0]) && coord_ok(p.origin[1]) &&
		coord_ok(p.origin[2]);
}

// Ticks until an angle that moves `step` degrees a tick is back where it started.
inline uint32_t cycle_of(uint32_t step) { return step ? kCircle / std::gcd(kCircle, step) : 1; }

// Ticks until the path is back where it started (both angles): at most 360.
inline uint32_t period_ticks(const Path& p)
{
	const uint32_t a = cycle_of(p.i_step);
	const uint32_t b = cycle_of(p.j_step);
	return a / std::gcd(a, b) * b;
}

inline uint32_t period_ms(const Path& p, const Rule& r) { return period_ticks(p) * r.tick_ms; }

// The tick of the path after it has run `run_ms`, within its period.
inline uint32_t tick_at(const Path& p, const Rule& r, uint64_t run_ms)
{
	return uint32_t((run_ms / r.tick_ms) % period_ticks(p));
}

// The time it has run, as it goes on the wire: within its period, the same tick.
inline uint32_t phase_ms(const Path& p, const Rule& r, uint64_t run_ms) { return uint32_t(run_ms % period_ms(p, r)); }

// How long a path has run at `now_ms` on this machine: it had run `base_run_ms` at `base_ms` (the process that rolled it: its
// start and 0; a viewer: when the word came and the phase in it). Never goes back.
inline uint64_t run_at(uint64_t base_ms, uint32_t base_run_ms, uint64_t now_ms)
{
	return uint64_t(base_run_ms) + (now_ms > base_ms ? now_ms - base_ms : 0);
}

inline void angles(const Path& p, uint32_t tick, uint32_t& i, uint32_t& j)
{
	i = uint32_t((uint64_t(p.i0) + uint64_t(p.i_step) * tick) % kCircle);
	j = uint32_t((uint64_t(p.j_step) * tick) % kCircle);
}

inline float sin_deg(const Rule& r, uint32_t deg) { return float(std::sin(double(deg) * r.rad_per_degree)); }

inline void xz_at(const Path& p, const Rule& r, uint32_t tick, float& x, float& z)
{
	uint32_t i = 0, j = 0;
	angles(p, tick, i, j);
	x = p.origin[0] + sin_deg(r, i) * p.x_mod;
	z = p.origin[2] + sin_deg(r, j) * p.z_mod;
}

// The height of each tick of one period. `ground(x, y, z, out_y) -> bool` answers the level graph under the point (the vertex
// under (x, spawn y, z), then its height); false when there is no vertex. It is asked once per tick of the period.
template <class Ground>
inline std::vector<float> heights(const Path& p, const Rule& r, Ground&& ground)
{
	const uint32_t n = period_ticks(p);
	const float spawn_y = p.origin[1];
	std::vector<float> under(n, 0.f);
	std::vector<uint8_t> has(n, 0);
	for (uint32_t k = 0; k < n; ++k)
	{
		float x = 0.f, z = 0.f, g = 0.f;
		xz_at(p, r, k, x, z);
		if (ground(x, spawn_y, z, g) && std::isfinite(g))
		{
			under[k] = g;
			has[k] = 1;
		}
	}
	std::vector<float> out(n, spawn_y);
	float prev = spawn_y;
	for (int round = 0; round < 2; ++round)
	{
		for (uint32_t k = 0; k < n; ++k)
		{
			float y = spawn_y;
			if (has[k] && magnitude(under[k] - prev) < r.max_step_y)
				y = under[k];
			prev = y;
			if (round == 1)
				out[k] = y;
		}
	}
	return out;
}

// Where the zone is after the path has run `run_ms`; `ys` from heights() (the spawn height when it is not there).
inline Point point_at(const Path& p, const Rule& r, const std::vector<float>& ys, uint64_t run_ms)
{
	const uint32_t tick = tick_at(p, r, run_ms);
	Point out;
	xz_at(p, r, tick, out.x, out.z);
	out.y = tick < ys.size() ? ys[tick] : p.origin[1];
	return out;
}

// A viewer's copy is the zone the path was rolled for: the same section, and within `reach` of its origin.
inline bool same_zone(uint32_t sent_hash, uint32_t copy_hash, const float origin[3], const float copy_pos[3], float reach)
{
	if (sent_hash != copy_hash)
		return false;
	const float dx = copy_pos[0] - origin[0], dy = copy_pos[1] - origin[1], dz = copy_pos[2] - origin[2];
	const float d2 = dx * dx + dy * dy + dz * dz;
	return std::isfinite(d2) && d2 <= reach * reach;
}

inline void write_path(Writer& w, const Path& p, uint32_t phase)
{
	w.u16(p.id);
	w.u32(p.section_hash);
	w.vec3(p.origin);
	w.u16(p.i0);
	w.u8(p.i_step);
	w.u8(p.j_step);
	w.f32(p.x_mod);
	w.f32(p.z_mod);
	w.u32(phase);
}

// False on an overrun. What it read is checked against the rule of its section (accepted).
inline bool read_path(Reader& r, Path& p, uint32_t& phase)
{
	p.id = r.u16();
	p.section_hash = r.u32();
	r.vec3(p.origin);
	p.i0 = r.u16();
	p.i_step = r.u8();
	p.j_step = r.u8();
	p.x_mod = r.f32();
	p.z_mod = r.f32();
	phase = r.u32();
	return r.ok();
}

// A path that came in runs here under `rule` only when the rule lets its script roll it and the phase is within its period.
inline bool accepted(const Path& p, const Rule& rule, uint32_t phase) { return valid(p, rule) && phase < period_ms(p, rule); }
} // namespace looppath
} // namespace coop
