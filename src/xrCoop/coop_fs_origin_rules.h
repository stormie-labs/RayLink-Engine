// Anomaly Coop — where the engine's file system took a file from (xrCore/fs_origin.h): an archive of the game, or a folder of
// loose files. Only what the file system itself knows: the archive it registered the file from, or the folder the file lies in.
// The text names a path below the game's root, or else only the last folder or the archive's file name: never a full path,
// which can carry the player's account name.
// Pure C++17, header-only, no engine dependencies: used by xrCore/fs_origin.h and the unit-test exe (tests/test_fs_origin.cpp).
#pragma once

#include <cstddef>
#include <cstdio>
#include <cstring>

namespace coop
{
namespace fs_origin
{
constexpr size_t kTextSize = 128;

inline bool separator(char c)
{
	return c == '\\' || c == '/';
}

inline char lower(char c)
{
	return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
}

// The part of `path` below `root` (either slash, any case), without the separator after the root; nullptr when it is not below.
inline const char* below(const char* path, const char* root)
{
	if (!path || !root || !*root)
		return nullptr;
	size_t i = 0;
	for (; root[i]; ++i)
	{
		const bool both = separator(root[i]) && separator(path[i]);
		if (!both && lower(root[i]) != lower(path[i]))
			return nullptr;
	}
	if (separator(root[i - 1]))
		return path + i;
	return separator(path[i]) ? path + i + 1 : nullptr;
}

// The last component of `path` before `end` (exclusive) and its length.
inline const char* last_component(const char* path, size_t end, size_t& length)
{
	size_t from = end;
	while (from > 0 && !separator(path[from - 1]))
		--from;
	length = end - from;
	return path + from;
}

// "archive <path>" for a file registered from the archive at `container`, "folder <path>" for a loose file at `container`
// (the folder is the file's own). The path is the one below `root`, else the archive's file name or the file's last folder.
inline void describe(char* out, size_t size, bool archive, const char* container, const char* root)
{
	if (!size)
		return;
	if (!container || !*container)
	{
		std::snprintf(out, size, "not in the file system");
		return;
	}
	const char* rel = below(container, root);
	const char* text = rel ? rel : container;
	size_t end = std::strlen(text);
	if (!archive)
	{
		while (end > 0 && !separator(text[end - 1]))
			--end; // the file's own name off
		while (end > 0 && separator(text[end - 1]))
			--end;
	}
	size_t length = end;
	const char* shown = text;
	if (!rel)
		shown = last_component(text, end, length);
	if (!length)
		std::snprintf(out, size, archive ? "archive ?" : "folder (the game's root)");
	else
		std::snprintf(out, size, "%s %.*s", archive ? "archive" : "folder", int(length), shown);
}
} // namespace fs_origin
} // namespace coop
