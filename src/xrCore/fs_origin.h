#pragma once

#include "../xrCoop/coop_fs_origin_rules.h" // Anomaly Coop: the text (pure rules, tests/test_fs_origin.cpp)

// Anomaly Coop: where the engine's file system took a file from: the archive it registered the file from, or the folder of a loose
// file, as coop::fs_origin::describe writes it ("archive db\x.db0", "folder gamedata\scripts"). Only what the file system
// itself knows; a virtual folder laid over the game's shows as the folder the game sees.
// Main thread, as every lookup of the file system.
namespace fs_origin
{
// The origin of `name` under the path alias `alias` (as "$game_scripts$").
inline void describe(LPCSTR alias, LPCSTR name, char* out, size_t size)
{
	const FS_Path* root = FS.get_path("$fs_root$");
	const char* root_path = root ? root->m_Path : "";
	const CLocatorAPI::file* desc = FS.exist(alias, name);
	if (!desc)
		coop::fs_origin::describe(out, size, false, nullptr, root_path);
	else if (desc->vfs != u32(-1) && desc->vfs < FS.m_archives.size())
		coop::fs_origin::describe(out, size, true, *FS.m_archives[desc->vfs].path, root_path);
	else
		coop::fs_origin::describe(out, size, false, desc->name, root_path);
}
} // namespace fs_origin
