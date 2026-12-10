#include "stdafx.h"
#include "level_preload.h"
#include "FS_internal.h"
#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace level_preload
{
// Off: on the Mac (Wine, fast SSD) transitions took the same time with it (the level's own phase is ~0.9 s either way);
// to measure where reading is slow (the Deck's card, hard disks) before turning it on
int enabled = 1;
int budget_mb = 768;

namespace
{
struct buffer
{
	void* data;
	u32 size;
};

std::mutex s_lock;
std::unordered_map<std::string, buffer> s_files; // full path, lower case
string64 s_level = "";
std::thread s_thread;
std::atomic<bool> s_stop{false};
std::atomic<bool> s_done{false};
std::atomic<bool> s_active{false};
u64 s_read_bytes = 0, s_taken_bytes = 0;
u32 s_taken = 0;
float s_read_ms = 0.f;
u64 s_last_asked = 0; // GetTickCount64 of the last start() for this level

std::string key_of(LPCSTR path)
{
	std::string k = path;
	for (char& c : k)
		c = char(tolower(u8(c)));
	return k;
}

void free_all()
{
	for (auto& it : s_files)
		xr_free(it.second.data);
	s_files.clear();
}

void stop_thread()
{
	s_stop = true;
	if (s_thread.joinable())
		s_thread.join();
}

void run(std::string level, u64 budget)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	CTimer timer;
	timer.Start();
	string_path folder;
	string_path relative_folder;
	xr_sprintf(relative_folder, "%s\\", level.c_str());
	FS.update_path(folder, "$game_levels$", relative_folder);
	FS_FileSet files;
	FS.file_list(files, folder, FS_ListFiles | FS_RootOnly, "*");
	u64 total = 0;
	u64 skipped_bytes = 0;
	u32 count = 0, skipped = 0;
	for (const FS_File& file : files)
	{
		if (s_stop)
			break;
		// Collision data uses its own cache in appdata.
		if (strstr(file.name.c_str(), ".cform") || file.size <= 0)
			continue;
		// Opening an archive member may already decompress it. Check the indexed size first.
		if (u64(file.size) > budget - total)
		{
			++skipped;
			skipped_bytes += file.size;
			continue;
		}
		string_path full;
		xr_sprintf(full, "%s%s", folder, file.name.c_str());
		IReader* R = FS.r_open(full);
		if (!R)
			continue;
		const int length = R->length();
		// Keep the budget even if a loose file changed since the index was read.
		if (!s_stop && length > 0 && u64(length) <= budget - total)
		{
			const u32 size = u32(length);
			void* data = xr_malloc(size);
			CopyMemory(data, R->pointer(), size);
			total += size;
			++count;
			std::lock_guard<std::mutex> lock(s_lock);
			s_files[key_of(full)] = {data, size};
		}
		FS.r_close(R);
	}
	std::lock_guard<std::mutex> lock(s_lock);
	s_read_bytes = total;
	s_read_ms = timer.GetElapsed_sec() * 1000.f;
	s_done = true;
	Msg("* Level preload: %s, %u files, %.0f MB read ahead in %.0f ms%s", level.c_str(), count, double(total) / 1048576.0,
	    s_read_ms, s_stop ? " (stopped)" : "");
	if (skipped)
		Msg("* Level preload: %s, budget skipped %u files (%.1f MiB) before opening them",
		    level.c_str(), skipped, double(skipped_bytes) / 1048576.0);
}
}

void start(LPCSTR level)
{
	if (!enabled || budget_mb <= 0 || !level || !level[0])
		return;
	const u64 budget = u64(budget_mb) << 20;
	{
		std::lock_guard<std::mutex> lock(s_lock);
		s_last_asked = GetTickCount64();
		if (!xr_strcmp(s_level, level))
			return;
	}
	stop_thread();
	std::lock_guard<std::mutex> lock(s_lock);
	free_all();
	xr_strcpy(s_level, level);
	s_active.store(true, std::memory_order_release);
	s_stop = false;
	s_done = false;
	s_read_bytes = s_taken_bytes = 0;
	s_taken = 0;
	Msg("* Level preload: reading %s ahead (near its level changer)", level);
	s_thread = std::thread(run, std::string(level), budget);
}

IReader* take(LPCSTR full_path)
{
	if (!s_active.load(std::memory_order_acquire))
		return nullptr;
	std::lock_guard<std::mutex> lock(s_lock);
	auto it = s_files.find(key_of(full_path));
	if (it == s_files.end())
		return nullptr;
	const buffer b = it->second;
	s_files.erase(it);
	++s_taken;
	s_taken_bytes += b.size;
	return xr_new<CTempReader>(b.data, int(b.size), 0);
}

void loaded(LPCSTR level)
{
	if (!s_level[0])
		return;
	stop_thread();
	std::lock_guard<std::mutex> lock(s_lock);
	if (!xr_strcmp(s_level, level))
		Msg("* Level preload: %s loaded, %u files (%.0f MB) came from memory, %.0f MB unused", level, s_taken,
		    double(s_taken_bytes) / 1048576.0, double(s_read_bytes - _min(s_read_bytes, s_taken_bytes)) / 1048576.0);
	free_all();
	s_level[0] = 0;
	s_active.store(false, std::memory_order_release);
}

LPCSTR pending()
{
	return s_level;
}

void shutdown()
{
	stop_thread();
	std::lock_guard<std::mutex> lock(s_lock);
	free_all();
	s_level[0] = 0;
	s_active.store(false, std::memory_order_release);
}

void expire(u32 ms)
{
	if (!s_level[0] || GetTickCount64() - s_last_asked < ms)
		return;
	stop_thread();
	std::lock_guard<std::mutex> lock(s_lock);
	Msg("* Level preload: %s not needed for %u s, freed", s_level, ms / 1000);
	free_all();
	s_level[0] = 0;
	s_active.store(false, std::memory_order_release);
}
}
