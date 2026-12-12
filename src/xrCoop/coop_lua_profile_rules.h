// Anomaly Coop — the Lua sampling profile (xrGame/coop/coop_lua_profile.cpp, console command coop_lua_profile). LuaJIT's own
// timer sampler (luaJIT_profile_start) calls back with the running function as "name@source:line" or "source:line"
// (luaJIT_profile_dumpstack at depth 1) and the VM state of the sample. The tally counts samples per function and adds them up
// per script file: what a script costs reads from the log whoever wrote it, and no mod is named. Past kMaxFunctions a new
// function counts as other: the table has a bound and nothing is dropped silently.
// Pure C++17, header-only, no engine dependencies: used by xrGame and by the unit-test exe (tests/test_lua_profile_rules.cpp).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coop_text.h"

namespace coop
{
namespace lua_profile
{
constexpr size_t kMaxFunctions = 4096;
constexpr uint32_t kMinIntervalMs = 1;
constexpr uint32_t kMaxIntervalMs = 100;
constexpr uint32_t kDefaultIntervalMs = 1;
constexpr uint32_t kDefaultTop = 20;
constexpr uint32_t kMaxTop = 200;

// LuaJIT's VM states of a sample: N compiled code, I interpreter, C a C function, G the garbage collector, J the trace compiler.
constexpr char kStateLetters[] = "NICGJ";
constexpr size_t kStates = sizeof(kStateLetters); // the five, then one for any other letter

inline size_t state_index(int vmstate)
{
	for (size_t i = 0; i + 1 < kStates; ++i)
		if (kStateLetters[i] == vmstate)
			return i;
	return kStates - 1;
}

inline const char* state_name(size_t index)
{
	static const char* const kNames[kStates] = {"compiled", "interpreted", "C function", "garbage collector", "trace compiler",
		"other"};
	return index < kStates ? kNames[index] : kNames[kStates - 1];
}

// The script file of a sample: after the first '@' (the name ends there, when there is one) up to the last ':'.
inline std::string_view source_of(std::string_view sample)
{
	if (sample.empty())
		return "?";
	const size_t at = sample.find('@');
	if (at != std::string_view::npos)
		sample.remove_prefix(at + 1);
	const size_t colon = sample.rfind(':');
	return colon == std::string_view::npos ? sample : sample.substr(0, colon);
}

// The file name of a source: after its last '\' or '/'. LuaJIT names a script by the path it was loaded from, cut from the
// left when long ("...ripts\x.script"); the folders are left out, as they can carry the player's account name.
inline std::string_view file_of(std::string_view source)
{
	const size_t slash = source.find_last_of("\\/");
	return slash == std::string_view::npos ? source : source.substr(slash + 1);
}

// The sample as the tally keeps it: its source cut to the file name ("update@x.script:120").
inline void compact(std::string_view sample, std::string& out)
{
	const size_t at = sample.find('@');
	const size_t from = at == std::string_view::npos ? 0 : at + 1;
	const size_t colon = sample.rfind(':');
	const size_t to = colon == std::string_view::npos || colon < from ? sample.size() : colon;
	const std::string_view source = sample.substr(from, to - from);
	const std::string_view file = file_of(source);
	out.assign(sample.data(), from);
	out.append(file.data(), file.size());
	out.append(sample.data() + to, sample.size() - to);
}

// A file the engine loaded as a script: "*.script", any case.
inline bool is_script_file(std::string_view name)
{
	constexpr std::string_view ext = ".script";
	if (name.size() <= ext.size())
		return false;
	for (size_t i = 0; i < ext.size(); ++i)
	{
		const char c = name[name.size() - ext.size() + i];
		if ((c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c) != ext[i])
			return false;
	}
	return true;
}

using Row = std::pair<std::string, uint64_t>;

class Tally
{
public:
	void add(std::string_view sample, int samples, int vmstate)
	{
		if (samples <= 0)
			return;
		const uint64_t n = uint64_t(samples);
		m_total += n;
		m_states[state_index(vmstate)] += n;
		compact(sample, m_key);
		const auto it = m_functions.find(m_key);
		if (it != m_functions.end())
			it->second += n;
		else if (m_functions.size() < kMaxFunctions)
			m_functions.emplace(m_key, n);
		else
			m_other += n;
	}

	void clear()
	{
		m_functions.clear();
		m_other = 0;
		m_total = 0;
		for (uint64_t& s : m_states)
			s = 0;
	}

	uint64_t total() const { return m_total; }
	uint64_t other() const { return m_other; }
	uint64_t state(size_t index) const { return index < kStates ? m_states[index] : 0; }

	// The `n` heaviest, heaviest first, equal counts by name.
	std::vector<Row> top_functions(size_t n) const
	{
		std::vector<Row> rows(m_functions.begin(), m_functions.end());
		return heaviest(std::move(rows), n);
	}

	std::vector<Row> top_sources(size_t n) const
	{
		std::unordered_map<std::string, uint64_t> files;
		for (const auto& f : m_functions)
			files[std::string(source_of(f.first))] += f.second;
		std::vector<Row> rows(files.begin(), files.end());
		return heaviest(std::move(rows), n);
	}

private:
	static std::vector<Row> heaviest(std::vector<Row> rows, size_t n)
	{
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
			return a.second != b.second ? a.second > b.second : a.first < b.first;
		});
		if (rows.size() > n)
			rows.resize(n);
		return rows;
	}

	std::unordered_map<std::string, uint64_t> m_functions;
	std::string m_key; // reused: a sample of a known function allocates nothing
	uint64_t m_other = 0;
	uint64_t m_total = 0;
	uint64_t m_states[kStates]{};
};

inline double share(uint64_t part, uint64_t total)
{
	return total ? double(part) * 100.0 / double(total) : 0.0;
}

// The sampler's mode string: "i<ms>".
inline void sampler_mode(uint32_t interval_ms, char (&out)[8])
{
	std::snprintf(out, sizeof(out), "i%u", interval_ms);
}

struct Command
{
	enum Kind : uint8_t
	{
		Bad,
		Start, // value: the interval, ms
		Stop,
		Print, // value: how many rows
		Clear,
	};
	Kind kind = Bad;
	uint32_t value = 0;
};

// "start [ms]" | "stop" | "print [rows]" | "clear", the word in any case.
inline Command parse_command(std::string_view args)
{
	const auto blank = [](char c) { return ascii::space_or_tab(c); };
	const auto word = [&](std::string_view& s) {
		while (!s.empty() && blank(s.front()))
			s.remove_prefix(1);
		size_t n = 0;
		while (n < s.size() && !blank(s[n]))
			++n;
		const std::string_view w = s.substr(0, n);
		s.remove_prefix(n);
		return w;
	};
	std::string_view rest = args;
	const std::string_view verb = word(rest);
	const std::string_view value = word(rest);
	if (!word(rest).empty())
		return Command();
	const auto number = [&](uint32_t def, uint32_t lo, uint32_t hi, Command::Kind kind) {
		Command c;
		uint64_t v = def;
		if (!value.empty() && !ascii::parse_decimal(value, hi, v, 3, false))
			return c;
		if (v < lo)
			return c;
		c.kind = kind;
		c.value = uint32_t(v);
		return c;
	};
	if (ascii::iequals(verb, "start"))
		return number(kDefaultIntervalMs, kMinIntervalMs, kMaxIntervalMs, Command::Start);
	if (ascii::iequals(verb, "print"))
		return number(kDefaultTop, 1, kMaxTop, Command::Print);
	Command c;
	if (!value.empty())
		return c;
	if (ascii::iequals(verb, "stop"))
		c.kind = Command::Stop;
	else if (ascii::iequals(verb, "clear"))
		c.kind = Command::Clear;
	return c;
}
} // namespace lua_profile
} // namespace coop
