// Anomaly Coop: the game log of the last runs is kept (pure rules; the file work is xrCore log.cpp coop_keep_previous_log).
// Reports ("2 of my 3 artefacts vanished", "handler error") came after the next launch had overwritten
// logs\xray_<nick>.log. Before the new log truncates it, the old one moves to
//   logs\old\<its name without .log>_<yyyy-mm-dd_hh-mm-ss of its last write, local time>.log
// (a second launch within the same second gets _2 .. _9), and logs\old keeps the newest kKeep archives of that log. Nothing
// else in logs\old is ever touched by that pruning. A map server that dies again and again would rotate the log of its first
// death away, so the world server copies that log to logs\old\<its name without .log>_<time>_first_crash.log
// (srv/coop_mapserver.cpp keep_first_crash_log): no archive name, never pruned with them; the newest kKeepFirstCrashes of those
// stay. The copy runs once the dead process is gone, off the world server's frame, and the next start of that map server's number
// waits for it (that start moves the log away). Tests: tests/test_log_keep.cpp.
#pragma once

// Only headers the precompiled header of xrCore has already: a new one after its #pragma deprecated (sprintf_s & co) warns.
#include <algorithm>
#include <string>
#include <vector>

#include "coop_text.h"

namespace coop
{
namespace log_keep
{
constexpr size_t kKeep = 10; // archives of one log in logs\old
constexpr const char* kFolder = "old"; // under the folder of the log
constexpr unsigned kMaxSameSecond = 9; // archive_name n = 1..9
constexpr const char* kFirstCrashTag = "_first_crash"; // first_crash_name: before ".log"
constexpr size_t kKeepFirstCrashes = 5; // first-crash logs of one log in logs\old

struct Stamp
{
	int year, month, day, hour, minute, second;
};

// The folder of `path` with its trailing separator ("" when there is none).
inline std::string folder_of(const std::string& path)
{
	const size_t cut = path.find_last_of("\\/");
	return cut == std::string::npos ? std::string() : path.substr(0, cut + 1);
}

// "C:\\...\\logs\\xray_bob.log" -> "xray_bob"; "" when the name does not end in .log or is nothing but it.
inline std::string stem_of(const std::string& path)
{
	const std::string name = path.substr(folder_of(path).size());
	static const std::string ext = ".log";
	if (name.size() <= ext.size() || !ascii::istarts_with(std::string_view(name).substr(name.size() - ext.size()), ext))
		return std::string();
	return name.substr(0, name.size() - ext.size());
}

// `v` with at least `width` digits, zeros in front ("7", 2 -> "07"); a negative number reads as 0.
inline std::string padded(int v, size_t width)
{
	std::string s;
	unsigned u = v > 0 ? unsigned(v) : 0u;
	do
	{
		s.insert(s.begin(), char('0' + u % 10));
		u /= 10;
	} while (u != 0);
	while (s.size() < width)
		s.insert(s.begin(), '0');
	return s;
}

// "2026-11-07_21-05-09"
inline std::string stamp_text(const Stamp& t)
{
	return padded(t.year, 4) + "-" + padded(t.month, 2) + "-" + padded(t.day, 2) + "_" + padded(t.hour, 2) + "-" +
	    padded(t.minute, 2) + "-" + padded(t.second, 2);
}

// "<stem>_<stamp>.log"; n > 1: "<stem>_<stamp>_<n>.log" (the n-th launch within that second). A `tag` goes before ".log".
inline std::string archive_name(const std::string& stem, const Stamp& t, unsigned n = 1, const char* tag = "")
{
	std::string s = stem + "_" + stamp_text(t);
	if (n > 1)
		s += "_" + padded(int(n), 1);
	return s + tag + ".log";
}

// "<stem>_<stamp>[_<n>]_first_crash.log": the kept log of the first death of a series of map-server deaths.
inline std::string first_crash_name(const std::string& stem, const Stamp& t, unsigned n = 1)
{
	return archive_name(stem, t, n, kFirstCrashTag);
}

// The first archive name (with `tag`) that `exists` does not know (n = 1..kMaxSameSecond); "" when all are taken (the log is
// not moved).
template <class Exists>
std::string free_name(const std::string& stem, const Stamp& t, Exists exists, const char* tag = "")
{
	for (unsigned n = 1; n <= kMaxSameSecond; ++n)
	{
		std::string name = archive_name(stem, t, n, tag);
		if (!exists(name))
			return name;
	}
	return std::string();
}

// An empty log tells nothing: it is overwritten as before.
inline bool worth_keeping(unsigned long long size)
{
	return size > 0;
}

inline bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

// Is `name` an archive_name of `stem` (any letter case)? Only those are ever pruned.
inline bool is_archive_of(const std::string& name, const std::string& stem)
{
	if (stem.empty() || !ascii::istarts_with(name, stem + "_"))
		return false;
	static const char kPattern[] = "dddd-dd-dd_dd-dd-dd"; // stamp_text
	const size_t at = stem.size() + 1;
	const size_t len = sizeof(kPattern) - 1;
	if (name.size() < at + len)
		return false;
	for (size_t i = 0; i < len; ++i)
	{
		const char c = name[at + i];
		if (kPattern[i] == 'd' ? !is_digit(c) : c != kPattern[i])
			return false;
	}
	std::string rest = name.substr(at + len);
	if (rest.size() == 6 && rest[0] == '_' && rest[1] >= '2' && rest[1] <= char('0' + kMaxSameSecond))
		rest = rest.substr(2);
	return rest.size() == 4 && ascii::istarts_with(rest, ".log");
}

// Is `name` a first_crash_name of `stem` (any letter case)?
inline bool is_first_crash_of(const std::string& name, const std::string& stem)
{
	const std::string tail = std::string(kFirstCrashTag) + ".log";
	if (name.size() <= tail.size() || !ascii::istarts_with(std::string_view(name).substr(name.size() - tail.size()), tail))
		return false;
	return is_archive_of(name.substr(0, name.size() - tail.size()) + ".log", stem);
}

namespace detail
{
// `kept` as {name with its time first, name}: all but the newest `keep` names (the keys sort by their time).
inline std::vector<std::string> oldest_beyond(std::vector<std::pair<std::string, std::string>> kept, size_t keep)
{
	if (kept.size() <= keep)
		return {};
	std::sort(kept.begin(), kept.end());
	std::vector<std::string> out;
	for (size_t i = 0; i + keep < kept.size(); ++i)
		out.push_back(kept[i].second);
	return out;
}
} // namespace detail

// The archives of `stem` among `names` that go: all but the newest `keep` (the names sort by their time).
inline std::vector<std::string> to_prune(const std::vector<std::string>& names, const std::string& stem, size_t keep = kKeep)
{
	std::vector<std::pair<std::string, std::string>> ours;
	for (const std::string& n : names)
		if (is_archive_of(n, stem))
			ours.emplace_back(n.substr(stem.size() + 1), n); // the stem's letter case does not order them
	return detail::oldest_beyond(std::move(ours), keep);
}

// The first-crash logs of `stem` among `names` that go: all but the newest `keep`. They sort as the archives they were made
// from: the tag does not order them.
inline std::vector<std::string> first_crashes_to_prune(
    const std::vector<std::string>& names, const std::string& stem, size_t keep = kKeepFirstCrashes)
{
	const size_t tail = std::char_traits<char>::length(kFirstCrashTag) + 4; // the tag and ".log"
	std::vector<std::pair<std::string, std::string>> ours;
	for (const std::string& n : names)
		if (is_first_crash_of(n, stem))
			ours.emplace_back(n.substr(stem.size() + 1, n.size() - tail - stem.size() - 1) + ".log", n);
	return detail::oldest_beyond(std::move(ours), keep);
}

// The file at `path` under `to_root` instead of `from_root` (D:\G\a\logs\x.log, D:\G\a\, D:\G\ms1\ -> D:\G\ms1\logs\x.log): a
// map server's log is its world server's log name under its own data folder. "" when `path` is no file under `from_root`.
// Letter case does not matter; a trailing separator of either root does not either.
inline std::string rebased(const std::string& path, std::string from_root, std::string to_root)
{
	const auto trim = [](std::string& s) {
		while (!s.empty() && (s.back() == '\\' || s.back() == '/'))
			s.pop_back();
	};
	trim(from_root);
	trim(to_root);
	if (from_root.empty() || path.size() <= from_root.size() + 1 || !ascii::istarts_with(path, from_root))
		return std::string();
	const char next = path[from_root.size()];
	if (next != '\\' && next != '/')
		return std::string();
	return to_root + path.substr(from_root.size());
}

// ---------------------------------------------------------------- the copy of a first death's log

// A killed process ends asynchronously (TerminateProcess only starts its end): its last lines are in its log once it is gone. The
// copy waits for that at most kExitWaitMs on its own thread, kExitWaitHereMs when no thread could be made and the world server's
// frame copies. The next start of the same number waits for the dead process and for the copy, the copy at most kCopyHoldMs: one
// that takes longer lets the players go on (that start's move of the log may then fail, and the new log overwrites it).
constexpr unsigned kExitWaitMs = 5000;
constexpr unsigned kExitWaitHereMs = 250;
constexpr unsigned kCopyHoldMs = 15000;

// Does a copy begun at `since` (the caller's clock, ms) still hold the next start of its number at `now`? Only while it runs, and
// at most kCopyHoldMs; a clock that went back counts as no time passed.
inline bool copy_holds_start(bool running, unsigned long long since, unsigned long long now)
{
	return running && (now > since ? now - since : 0) < kCopyHoldMs;
}

// The log kept for a series of deaths: the give-up line of a series names the log of that series only. A series that began with a
// start that failed (no process, no log) names none, never the log of an older series.
struct SeriesLog
{
	unsigned series = 0; // ServerLife::series() of the death whose log is kept; 0: none yet
	std::string path; // where it is kept, "" when it could not be

	// The first death of series `of_series`: its log is kept at `at` ("" when it is not).
	void keep(unsigned of_series, const std::string& at)
	{
		series = of_series;
		path = at;
	}
	// Did the first death of series `now` keep (or try to keep) its log?
	bool kept_for(unsigned now) const { return now != 0 && now == series; }
	// Where the log of series `now` is kept: "" when it kept none.
	std::string of(unsigned now) const { return kept_for(now) ? path : std::string(); }
};
} // namespace log_keep
} // namespace coop
