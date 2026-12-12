#pragma once
#include "../../xrCDB/CollisionTravel.h"

// These callbacks run on the same game thread as the join board and the load screen.
// Keep the attempt across a world replacement. A server move can keep its epoch,
// and a group move can acquire a different one between the vote and Prepared.
extern bool g_bDisableAllInput;

namespace coop::join::travel
{
inline bool enabled()
{
	static const bool value = [] {
		char flag[2];
		return GetEnvironmentVariableA("RAYLINK_TRAVEL_TIMINGS", flag, 2) == 1 && flag[0] == '1';
	}();
	return value;
}

struct LoadSamples
{
	u64 collision = 0, geometry = 0, visuals = 0;
	CDB::ShaderTableTimes shaders;
};

struct Attempt
{
	u64 seq = 0, prepared_qpc = 0;
	u32 epoch = 0, goal = 0;
	bool group = false, host = false;
	bool watch_motion = false, observed_idle = false;
	u32 motion_world = 0, idle_actor = 0;
	bool active = false, accepted = false, going = false, waiting = false, up = false;
	bool held = false, finished = false, host_started = false, pending_move = false;

	u64 emit(const char* event, const char* reason, LoadSamples samples = {}) const
	{
		LARGE_INTEGER tick;
		QueryPerformanceCounter(&tick);
		static const u64 frequency = [] {
			LARGE_INTEGER hz;
			QueryPerformanceFrequency(&hz);
			return u64(hz.QuadPart);
		}();
		::Msg("[travel] pid=%u seq=%llu qpc=%llu freq=%llu mode=%s role=%s epoch=%u event=%s reason=%s "
		    "collision_ready_qpc=%llu geometry_files_qpc=%llu visuals_chunk_qpc=%llu "
		    "shader_table_begin_qpc=%llu shader_table_end_qpc=%llu",
		    u32(GetCurrentProcessId()), seq, u64(tick.QuadPart), frequency, group ? "coop" : "server",
		    host ? "host" : "client", epoch, event, reason, samples.collision, samples.geometry, samples.visuals,
		    samples.shaders.begin, samples.shaders.end);
		return u64(tick.QuadPart);
	}
};

inline Attempt current;

inline void stop(const char* reason, bool refused = false)
{
	if (!current.active || current.finished) return;
	current.emit(refused ? "refused" : "cancelled", reason);
	current.finished = true;
	// Cancel resets the screen immediately. It returns input on the next step.
	current.active = current.held;
}

inline void end_session()
{
	current.watch_motion = false;
	stop("session");
	current.active = false;
}

inline Attempt begin(u32 goal)
{
	static u64 next = 0;
	Attempt attempt;
	attempt.seq = ++next;
	attempt.epoch = mgr().session().world_epoch();
	attempt.goal = goal;
	attempt.group = mode().group_travels();
	attempt.host = mode().decides_world();
	attempt.active = true;
	return attempt;
}

inline bool start(u32 goal)
{
	if (!enabled() || !mgr().active() || !mode().actor_is_player()) return false;
	stop("replaced");
	current = begin(goal);
	return true;
}

// Repeated ready votes describe the same request. A new numbered LevelMove
// supersedes the old one even at the same exit.
inline void request(u32 goal, const char* reason, bool numbered = false)
{
	if (!numbered && current.active && !current.finished &&
	    (current.goal == goal || current.going || current.accepted)) return;
	if (!start(goal)) return;
	current.pending_move = numbered;
	current.emit("request", reason);
}

inline void local_refusal(const char* reason)
{
	if (!enabled() || !mgr().active() || !mode().actor_is_player()) return;
	// A refused side request must not close a different trip already on the board.
	const Attempt side = begin(0);
	side.emit("request", "trip");
	side.emit("refused", reason);
}

inline bool take_move()
{
	if (!current.active || current.finished || !current.pending_move) return false;
	current.pending_move = false;
	return true;
}

inline void withdraw(const char* reason)
{
	if (!current.pending_move && !current.accepted && !current.going) stop(reason);
}

// A failed exit can return to either Idle or Waiting during the fade.
// Once loading has begun, the old board can disappear normally.
inline void board_left_going()
{
	if (current.going && !current.waiting && !current.accepted && !current.pending_move)
		stop("board_reopened");
}

inline void left(u32 goal)
{
	if (current.goal == goal) withdraw("left");
}

inline void accept(const char* reason)
{
	if (!current.active || current.finished || current.accepted) return;
	current.accepted = true;
	current.emit("accepted", reason);
}

inline bool board_attempt(u32 goal)
{
	return (current.active && !current.finished && current.goal == goal) || start(goal);
}

inline void board_go(u32 goal)
{
	if (board_attempt(goal)) accept("board");
}

// Going tells the HUD to darken on its next poll. No pixel or Present is observed here.
inline void going(u32 goal)
{
	if ((current.active && current.waiting) || !board_attempt(goal) || current.going) return;
	current.going = true;
	current.emit("fade_signal", "going");
}

inline void wait(u32 epoch, const char* reason)
{
	if (!current.active || current.finished) return;
	if (current.epoch != epoch) current.prepared_qpc = 0;
	current.epoch = epoch;
	if (current.waiting) return;
	current.waiting = true;
	current.emit("wait_begin", reason);
}

inline void prepared(u32 epoch, bool groupMove)
{
	// A forced group move can arrive without a local vote or Going. A plain
	// join waiting for its map server has no travel attempt.
	if (current.waiting && current.epoch != epoch) stop("replaced");
	if (groupMove && (!current.active || current.finished) && !start(0)) return;
	if (!current.active || current.finished) return;
	current.epoch = epoch;
	// LoadScreen accepted Prepared. A session reset can already have started
	// the wait, and an earlier vote or move can already have been accepted.
	current.prepared_qpc = current.emit("prepared", groupMove ? "group" : "join");
	if (groupMove) accept("prepared");
	wait(epoch, "prepared");
}

inline void reset_world(u32 epoch)
{
	current.watch_motion = false;
	if (!current.accepted && !current.going) stop("world_reset");
	else wait(epoch, "session_reset");
}

inline void world_up(const char* reason, LoadSamples samples = {})
{
	if (!current.active || current.finished || current.up) return;
	current.up = true;
	current.emit("world_up", reason, samples);
}

// Only the load screen checks that this level belongs to a newer world.
// Sample its own model without waiting. Keep the log in observation order.
template<class Level>
inline void screen_world_up(const char* reason, u32 epoch, Level* level)
{
	if (!current.active || current.finished || current.up) return;
	if (!current.prepared_qpc || current.epoch != epoch || !level) return;
	const auto& model = *level->ObjectSpace.GetStaticModel();
	LoadSamples samples;
	samples.shaders = CDB::TravelShaderTable(model, current.prepared_qpc);
	samples.collision = CDB::TravelCollisionReady(model, current.prepared_qpc);
	samples.geometry = CDB::TravelGeometryFiles(model, current.prepared_qpc);
	samples.visuals = CDB::TravelVisualsChunk(model, current.prepared_qpc);
	world_up(reason, samples);
}

inline void enter(const char* reason)
{
	if (current.active && !current.finished) current.emit("enter", reason);
}

inline void finish(const char* event, const char* reason)
{
	if (!current.active || current.finished) return;
	current.emit(event, reason);
	current.watch_motion = true;
	current.motion_world = g_world_generation;
	current.finished = true;
	current.active = current.held || g_bDisableAllInput;
}

inline void host_started()
{
	if (current.active && current.host) current.host_started = true;
}

inline void host_arrived(u32 epoch)
{
	if (!current.active || current.finished || !current.host_started || !current.accepted) return;
	current.epoch = epoch;
	world_up("arrival");
	finish("host_arrived", "arrival");
}

// Only the global disable flag is measured. A script may keep it set after
// the loading screen releases its own hold. Neither edge proves actual input.
inline void input(bool before, bool after, const char* source, bool held, bool released)
{
	if (after || held) current.observed_idle = false;
	if (!current.active) return;
	current.held = held;
	if (released) current.emit("hold_released", after ? "script_locked" : "screen");
	if (before != after) current.emit(after ? "input_locked" : "input_unlocked", source);
	if (current.finished && !held && !after) current.active = false;
}
}
