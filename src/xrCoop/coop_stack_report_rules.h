// Anomaly Coop — the stack report written next to a minidump (xrEngine/coop/coop_stack_report.cpp): one line per frame of the
// crashed (or hung) thread with its module and the offset in it, and the function and source line where the symbols say them.
// Without a .pdb the module and offset lines still let a developer find the place later. Module paths are cut to the file name:
// a folder can carry the player's account name, and the report is meant to be sent.
// Pure C++17, header-only, no engine dependencies: used by xrEngine/coop/coop_stack_report.cpp and the unit-test exe
// (tests/test_stack_report.cpp).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace coop
{
namespace stack_report
{
constexpr uint32_t kMaxFrames = 64;
constexpr uint32_t kMaxModules = 32; // distinct modules listed under the frames
constexpr uint32_t kLineSize = 512;

// The file name of a path: after its last '\' or '/'.
inline const char* file_name_of(const char* path)
{
	if (!path)
		return "";
	const char* name = path;
	for (const char* p = path; *p; ++p)
		if (*p == '\\' || *p == '/')
			name = p + 1;
	return name;
}

// What is known of one frame. module: empty when no module holds the address; symbol, file: empty when the symbols say nothing.
struct Frame
{
	uint64_t address = 0;
	const char* module = "";
	uint64_t module_base = 0;
	const char* symbol = "";
	uint64_t displacement = 0;
	const char* file = "";
	uint32_t line = 0;
};

// "#NN module+0xOFFSET  symbol+0xDISP  (file:line)"; the parts the frame lacks are left out, an address without a module is
// written whole.
inline void format_frame(char* out, size_t size, uint32_t index, const Frame& f)
{
	if (!size)
		return;
	int n = 0;
	if (*f.module && f.address >= f.module_base)
		n = std::snprintf(out, size, "#%02u %s+0x%llx", index, file_name_of(f.module),
			static_cast<unsigned long long>(f.address - f.module_base));
	else
		n = std::snprintf(out, size, "#%02u 0x%016llx", index, static_cast<unsigned long long>(f.address));
	if (n > 0 && size_t(n) < size && *f.symbol)
		n += std::snprintf(out + n, size - n, "  %s+0x%llx", f.symbol, static_cast<unsigned long long>(f.displacement));
	if (n > 0 && size_t(n) < size && *f.file)
		std::snprintf(out + n, size - n, "  (%s:%u)", file_name_of(f.file), f.line);
}

// The modules the frames went through, each once, in the order first seen.
class ModuleSet
{
public:
	// False when the set is full or the base is no module.
	bool add(uint64_t base)
	{
		if (!base)
			return false;
		for (uint32_t i = 0; i < m_count; ++i)
			if (m_base[i] == base)
				return true;
		if (m_count == kMaxModules)
			return false;
		m_base[m_count++] = base;
		return true;
	}

	uint32_t count() const { return m_count; }
	uint64_t base(uint32_t i) const { return m_base[i]; }

private:
	uint64_t m_base[kMaxModules] = {};
	uint32_t m_count = 0;
};

// "<app>_<what>_<YYYYMMDD>-<HHMMSS>.<ext>": the name of a report or a dump. Characters of `app` outside [A-Za-z0-9._-] become '_'.
inline void file_name(char* out, size_t size, const char* app, const char* what, const char* ext, uint32_t year, uint32_t month,
	uint32_t day, uint32_t hour, uint32_t minute, uint32_t second)
{
	char clean[64];
	uint32_t i = 0;
	for (; app && app[i] && i + 1 < sizeof(clean); ++i)
	{
		const char c = app[i];
		const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			c == '-';
		clean[i] = ok ? c : '_';
	}
	clean[i] = '\0';
	std::snprintf(out, size, "%s_%s_%04u%02u%02u-%02u%02u%02u.%s", i ? clean : "game", what, year, month,
		day, hour, minute, second, ext);
}

// The report next to a dump: the dump's path with its extension (after the last '.' of the file name) replaced by ".stack.txt".
inline bool report_path_of(const char* dump, char* out, size_t size)
{
	const char* name = file_name_of(dump);
	const char* dot = std::strrchr(name, '.');
	const size_t keep = dot ? size_t(dot - dump) : std::strlen(dump);
	static const char tail[] = ".stack.txt";
	if (keep + sizeof(tail) > size)
		return false;
	std::memcpy(out, dump, keep);
	std::memcpy(out + keep, tail, sizeof(tail));
	return true;
}
} // namespace stack_report
} // namespace coop
