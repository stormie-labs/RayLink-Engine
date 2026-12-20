// Anomaly Coop: the loose part of the content manifest, and the sizes of its text files read before a session needs them.
//
// Manager::manifest() (xrGame/coop/coop_manager.cpp) lists the loose files of gamedata and gives every text file its size
// without CR (manifest_lf_size): it has to read every text file of the build, seconds of a frozen main thread on a large
// mod list. A Prebuild reads them on its own threads beforehand. It walks the gamedata folder on disk by itself and reads
// with plain file I/O: these threads never touch the engine's file system object, whose lock would hold the game's own file
// calls meanwhile. For each text file it records the file's size and last write time on disk, taken before the read, and
// the size without CR of the bytes it read.
//
// manifest() still takes the engine's own file list on the main thread, in its order, and makes every entry with
// loose_entry below: the list and its order are the old ones by construction. wait() keeps only the records whose file on
// disk still has the recorded size and last write time; a text file without such a record (none, changed since, a name the
// walk could not match) is read there and then the old way. So every size is the one the old serial read gives, and the
// fingerprint with it.
//
// Threads: start, wait and stop belong to one owner thread. The readers fill their own slots, which the owner sees only
// after the last reader is joined.
//
// Failures cost only the read-ahead, never the game: nothing is thrown out of a Prebuild. A thread the system cannot give (out
// of memory or of commit: std::thread throws) is not made; with no thread at all nothing starts and wait() returns at once with
// no record. A reader that throws (out of memory) stops; what it took and did not finish has no record, and a check that cannot
// finish trusts no record. Whatever has no record is read by manifest() the old way.
#pragma once

#include "coop_hash.h"
#include "coop_protocol.h"

// The game's sources include this after xrCore marks the C allocation and string functions deprecated (C4995); the
// standard headers below call them.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4995)
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <share.h>
#endif
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace coop
{
namespace content
{
// A manifest entry's hash: FNV-1a 64 of the size's bytes. NET-01: the b73 Windows build hashed the
// raw bytes of a 32-bit `long` (LLP64: 4 bytes, little-endian). On macOS ARM64 (LP64) `long` is
// 8 bytes, so hashing the raw bytes of `long` would give another e.hash for the same file — another
// content_fp, and a false ContentMismatch against Windows peers (and against any manifest or save
// already written). The hash is taken from the fixed wire form instead: the value as a u32 in
// little-endian, exactly the 4 bytes the Windows build hashed. Callers pass the value cut to u32:
// `long` sizes always fit (they were 32-bit where the format was born); an archive's u32 passes
// unchanged.
inline uint64_t size_hash(uint32_t size)
{
	const uint8_t le[4] = {static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8),
		static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24)};
	return fnv1a64(le, sizeof(le));
}

// manifest_lf_size of bytes that come in pieces: a CR that ends one piece pairs with an LF that starts the next.
class LfCounter
{
public:
	void feed(const uint8_t* data, size_t size)
	{
		if (!size)
			return;
		const uint8_t* p = data;
		const uint8_t* const end = data + size;
		while (const void* hit = std::memchr(p, '\n', size_t(end - p)))
		{
			const uint8_t* lf = static_cast<const uint8_t*>(hit);
			if (lf == data ? m_last_cr : lf[-1] == '\r')
				++m_pairs;
			p = lf + 1;
		}
		m_last_cr = end[-1] == '\r';
		m_size += size;
	}
	uint64_t lf_size() const { return m_size - m_pairs; }

private:
	uint64_t m_size = 0;
	uint64_t m_pairs = 0;
	bool m_last_cr = false;
};

// The name the engine's file list gives a loose file: its path relative to gamedata with '\\' separators, lowercase. False
// for a name with a character outside ASCII: the engine lowers those by its locale, so such a file is left to the old read.
// CharT is wchar_t on Windows (path::native) and char (UTF-8) where std::filesystem::path::value_type is char; the rule
// reads the same for both: anything outside 1..0x7F refuses, '\\' and case folding are ASCII.
template <class CharT>
inline bool list_name(const std::basic_string<CharT>& relative, std::string& name)
{
	name.clear();
	name.reserve(relative.size());
	for (const CharT c : relative)
	{
		if (c <= 0 || c >= 0x80)
			return false;
		char a = static_cast<char>(c);
		if (a == '/')
			a = '\\';
		else if (a >= 'A' && a <= 'Z')
			a = static_cast<char>(a - 'A' + 'a');
		name.push_back(a);
	}
	return !name.empty();
}

// A loose file whose manifest size is its size without CR: a text file the manifest keeps (not game-written, not visual).
inline bool sized_as_text(const std::string& name)
{
	return manifest_text_file(name) && !manifest_game_written(name) && !manifest_visual_only(name);
}

// A file's size and last write time on disk, as the file system reports them now.
struct DiskStamp
{
	uint64_t size = 0;
	std::filesystem::file_time_type write_time{};

	bool operator==(const DiskStamp& o) const { return size == o.size && write_time == o.write_time; }
	bool operator!=(const DiskStamp& o) const { return !(*this == o); }
};

inline bool stamp_of(const std::filesystem::path& file, DiskStamp& stamp)
{
	std::error_code ec;
	stamp.size = std::filesystem::file_size(file, ec);
	if (ec)
		return false;
	stamp.write_time = std::filesystem::last_write_time(file, ec);
	return !ec;
}

// What a Prebuild knew of one text file: where it is, its stamp before it was read, the size without CR of the bytes read.
struct TextRecord
{
	std::filesystem::path file;
	DiskStamp stamp;
	uint64_t lf_size = 0;
};
// By the name of the engine's file list (list_name).
using TextRecords = std::unordered_map<std::string, TextRecord>;

// Reads `file` to its end through `buffer` (not empty); true with the size without CR when exactly `expected` bytes came:
// a file that changed its size since its stamp was taken is not recorded.
inline bool read_lf_size(const std::filesystem::path& file, uint64_t expected, std::vector<uint8_t>& buffer,
	uint64_t& lf_size)
{
#ifdef _WIN32
	std::FILE* f = _wfsopen(file.c_str(), L"rb", _SH_DENYNO); // shared: the game may write the file meanwhile
#else
	std::FILE* f = std::fopen(file.c_str(), "rb");
#endif
	if (!f)
		return false;
	std::setvbuf(f, nullptr, _IONBF, 0); // the buffer below is the only one: each fread is one read of the file
	LfCounter counter;
	uint64_t got = 0;
	for (;;)
	{
		const size_t n = std::fread(buffer.data(), 1, buffer.size(), f);
		counter.feed(buffer.data(), n);
		got += n;
		if (n < buffer.size())
			break;
	}
	const bool ok = !std::ferror(f) && got == expected;
	std::fclose(f);
	if (ok)
		lf_size = counter.lf_size();
	return ok;
}

// Where the sizes of the text files of one manifest came from.
struct TextCounts
{
	uint32_t recorded = 0; // a record of a Prebuild
	uint32_t read_now = 0; // read by the caller's read_now
};

// The manifest entry of one loose file of the engine's file list: `name` relative to gamedata as the list gives it,
// `listed_size` the list's size of it. False for a file the manifest leaves out. A text file gets its size without CR from
// its record (records: the current ones, Prebuild::wait), else from read_now(name, size), which leaves `size` (the listed
// size) as it is when it cannot read the file. The steps and the size type are the ones the manifest always had.
template <class ReadNow>
bool loose_entry(const std::string& name, long listed_size, const TextRecords& records, ReadNow&& read_now,
	ManifestEntry& e, TextCounts& counts)
{
	if (manifest_game_written(name))
		return false; // per-player settings and caches the game rewrites while running: not content
	if (manifest_visual_only(name))
		return false; // textures: how the world looks, not what the host and the clients simulate
	e.path = "gamedata\\" + name;
	long size = listed_size;
	// A text file counts its size without CR: no machine in a session has to have the other's line endings.
	if (manifest_text_file(name))
	{
		const auto known = records.find(name);
		if (known != records.end())
		{
			size = long(known->second.lf_size);
			++counts.recorded;
		}
		else
		{
			read_now(name, size);
			++counts.read_now;
		}
	}
	// NET-01: cut to the 32-bit value the b73 hash always saw (long was 4 bytes on Windows).
	e.hash = size_hash(uint32_t(size));
	return true;
}

// Reads the text files under one gamedata folder on its own threads (see the top of the file).
class Prebuild
{
public:
	// Called on every reading thread: true when it starts, false once an owner waits for the records. The readers keep a
	// background priority until a session needs them, so they do not slow the game's own loading.
	using Priority = void (*)(bool background);
	// Asked before every thread a Prebuild makes: false, or a throw, stands for a system that gives none (out of memory or of
	// commit). The game passes none; tests use it.
	using ThreadGate = bool (*)();

	struct Stats
	{
		uint32_t text_files = 0; // found by the walk
		uint32_t recorded = 0; // read completely with an unchanged size
		uint64_t bytes = 0; // of the recorded files
		uint32_t walk_ms = 0;
		uint32_t read_ms = 0;
		uint32_t stale = 0; // records wait() dropped: their file changed since it was read, or the check could not finish
		uint32_t check_ms = 0; // wait()'s look at every recorded file
		bool cancelled = false;
		bool failed = false; // a thread was not given or a reader ran out of memory: manifest() read what had no record
	};

	Prebuild() = default;
	Prebuild(const Prebuild&) = delete;
	Prebuild& operator=(const Prebuild&) = delete;
	// The owner stops it before its module unloads (Manager::app_end): this is the last resort.
	~Prebuild() { stop(); }

	// Starts reading the text files under `gamedata` on `readers` threads (one at least). Once per Prebuild, whether it started
	// or not. When the system gives no thread nothing runs: started() stays false and wait() returns no record at once.
	void start(std::filesystem::path gamedata, unsigned readers, Priority priority = nullptr, ThreadGate gate = nullptr)
	{
		if (m_tried)
			return;
		m_tried = true;
		m_root = std::move(gamedata);
		m_readers = readers ? readers : 1;
		m_priority = priority;
		m_gate = gate;
		// started only once its thread exists: wait() never waits for a reader that is not there
		m_started = make_thread(m_thread, [this] { run(); });
		if (!m_started)
			m_stats.failed = true;
	}
	bool started() const { return m_started; }
	// True once the readers are done: wait() would not wait for them.
	bool ready()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_done;
	}

	// The records whose file on disk still has the recorded stamp. Waits for the readers if they are not done (they leave
	// their background priority for it), then looks at every recorded file again. Empty if it was never started or was
	// stopped. The first call settles the records; later calls return them as they are.
	const TextRecords& wait()
	{
		if (!m_started || m_checked)
			return m_records;
		m_urgent.store(true);
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_done_cv.wait(lock, [this] { return m_done; });
		}
		if (m_thread.joinable())
			m_thread.join();
		drop_stale();
		m_checked = true;
		return m_records;
	}
	// Valid after wait.
	const Stats& stats() const { return m_stats; }

	// Ends the readers (each finishes the file it reads), joins them and drops the records. Idempotent.
	void stop()
	{
		m_cancel.store(true);
		if (m_thread.joinable())
			m_thread.join();
		TextRecords().swap(m_records);
		m_checked = true;
	}

private:
	using Clock = std::chrono::steady_clock;
	static constexpr size_t kBufferBytes = 256 * 1024;

	struct Job
	{
		std::string name;
		TextRecord record;
	};

	// One reading thread's priority: background from its start until an owner waits.
	class PriorityScope
	{
	public:
		PriorityScope(Priority set, const std::atomic<bool>& urgent) : m_set(set), m_urgent(urgent)
		{
			if (m_set && !m_urgent.load())
			{
				m_set(true);
				m_background = true;
			}
		}
		~PriorityScope() { leave(); }
		PriorityScope(const PriorityScope&) = delete;
		PriorityScope& operator=(const PriorityScope&) = delete;

		void check()
		{
			if (m_background && m_urgent.load())
				leave();
		}

	private:
		// Also from the destructor, so it lets nothing out.
		void leave()
		{
			if (!m_background)
				return;
			m_background = false;
			try
			{
				m_set(false);
			}
			catch (...)
			{
			}
		}

		Priority m_set;
		const std::atomic<bool>& m_urgent;
		bool m_background = false;
	};

	static uint32_t ms_since(Clock::time_point from)
	{
		return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count());
	}

	// gamedata's own textures\ and sounds\ (manifest_visual_only): nothing under them is read.
	// CharT follows std::filesystem::path::value_type: wchar_t on Windows, char elsewhere.
	template <class CharT>
	static bool visual_folder(const std::basic_string<CharT>& folder)
	{
#if defined(_WIN32)
		for (const CharT* visual : {L"textures", L"sounds"})
#else
		for (const CharT* visual : {"textures", "sounds"})
#endif
		{
			const size_t n = std::char_traits<CharT>::length(visual);
			if (folder.size() != n)
				continue;
			size_t same = 0;
			while (same < n && (folder[same] | 0x20) == visual[same])
				++same;
			if (same == n)
				return true;
		}
		return false;
	}

	// Makes `thread` (not joinable) run `body`. False when the gate says no or the system gives no thread (std::thread throws
	// then); nothing is thrown out of here.
	template <class Body>
	bool make_thread(std::thread& thread, Body&& body)
	{
		try
		{
			if (m_gate && !m_gate())
				return false;
			thread = std::thread(std::forward<Body>(body));
			return true;
		}
		catch (...)
		{
			return false;
		}
	}

	// Runs body(i, scratch) for every i below count on the readers: the calling thread and readers - 1 more, fewer when the
	// system gives no more threads. `scratch` is the thread's own buffer, empty at first. Nothing is thrown out of here: a thread
	// whose body throws (out of memory) stops, and an item it took and did not finish keeps the "not done" its caller set.
	template <class Body>
	void on_readers(size_t count, Body&& body)
	{
		std::atomic<size_t> next{0};
		const auto loop = [&] {
			try
			{
				PriorityScope priority(m_priority, m_urgent);
				std::vector<uint8_t> scratch;
				for (;;)
				{
					priority.check();
					if (m_cancel.load())
						return;
					const size_t i = next.fetch_add(1);
					if (i >= count)
						return;
					body(i, scratch);
				}
			}
			catch (...)
			{
				m_failed.store(true);
			}
		};
		const size_t more = m_readers > 1 && count > 1 ? (m_readers - 1 < count - 1 ? m_readers - 1 : count - 1) : 0;
		std::vector<std::thread> helpers;
		try
		{
			helpers.reserve(more); // the room first: the threads below go in without an allocation that could throw
		}
		catch (...)
		{
			m_failed.store(true);
		}
		while (helpers.size() < helpers.capacity() && helpers.size() < more)
		{
			helpers.emplace_back();
			if (!make_thread(helpers.back(), loop))
			{
				helpers.pop_back();
				m_failed.store(true);
				break; // the system gives no more threads now: the ones made share the work
			}
		}
		loop();
		for (std::thread& h : helpers)
			h.join();
	}

	// The text files the manifest reads. A folder the walk cannot enter ends the walk early: the files it did not reach are
	// read by manifest() itself.
	std::vector<Job> walk()
	{
		namespace fs = std::filesystem;
		PriorityScope priority(m_priority, m_urgent);
		std::vector<Job> jobs;
		std::error_code ec;
		fs::recursive_directory_iterator it(m_root, fs::directory_options::skip_permission_denied, ec);
		const fs::recursive_directory_iterator end;
		const fs::path::string_type& root = m_root.native();
		std::string name;
		for (; !ec && it != end; it.increment(ec))
		{
			priority.check();
			if (m_cancel.load())
				break;
			const fs::directory_entry& entry = *it;
			std::error_code kind;
			const bool folder = entry.is_directory(kind);
			if (kind)
				continue;
			if (folder)
			{
				if (it.depth() == 0 && visual_folder(entry.path().filename().native()))
					it.disable_recursion_pending();
				continue;
			}
			const bool file = entry.is_regular_file(kind);
			if (kind || !file)
				continue;
			const fs::path::string_type& full = entry.path().native();
			size_t from = root.size();
			while (from < full.size() && (full[from] == L'\\' || full[from] == L'/'))
				++from;
			if (!list_name(full.substr(from), name) || !sized_as_text(name))
				continue;
			Job job;
			job.name = name;
			job.record.file = entry.path();
			jobs.push_back(std::move(job));
		}
		return jobs;
	}

	// The reading thread. Whatever happens it says it is done: wait() never waits for ever.
	void run()
	{
		TextRecords records;
		Stats stats;
		try
		{
			read_all(records, stats);
		}
		catch (...)
		{
			// out of memory while walking or recording: no record is trusted, manifest() reads every text file itself
			TextRecords().swap(records);
			stats = Stats();
			m_failed.store(true);
		}
		stats.failed = m_failed.load();
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_records.swap(records);
			m_stats = stats;
			m_done = true;
		}
		m_done_cv.notify_all();
	}

	void read_all(TextRecords& records, Stats& stats)
	{
		const Clock::time_point walk_start = Clock::now();
		std::vector<Job> jobs = walk();
		stats.text_files = uint32_t(jobs.size());
		stats.walk_ms = ms_since(walk_start);

		// The stamp is taken before the read: a change while the file is read shows as another stamp in wait().
		const Clock::time_point read_start = Clock::now();
		std::vector<uint8_t> done(jobs.size(), 0);
		on_readers(jobs.size(), [&](size_t i, std::vector<uint8_t>& buffer) {
			if (buffer.empty())
				buffer.resize(kBufferBytes);
			TextRecord& r = jobs[i].record;
			done[i] = stamp_of(r.file, r.stamp) && read_lf_size(r.file, r.stamp.size, buffer, r.lf_size) ? 1 : 0;
		});
		stats.read_ms = ms_since(read_start);
		stats.cancelled = m_cancel.load();

		records.reserve(jobs.size());
		for (size_t i = 0; i < jobs.size(); ++i)
			if (done[i])
			{
				++stats.recorded;
				stats.bytes += jobs[i].record.stamp.size;
				records.emplace(std::move(jobs[i].name), std::move(jobs[i].record));
			}
	}

	// Drops every record whose file on disk has another stamp now (edited, replaced or gone since it was read). A record the
	// check did not get to (a reader that ran out of memory, no room for the check itself) is dropped too.
	void drop_stale()
	{
		const Clock::time_point start = Clock::now();
		try
		{
			std::vector<TextRecords::iterator> all;
			all.reserve(m_records.size());
			for (auto it = m_records.begin(); it != m_records.end(); ++it)
				all.push_back(it);
			std::vector<uint8_t> same(all.size(), 0); // 1 once the file is seen with its recorded stamp
			on_readers(all.size(), [&](size_t i, std::vector<uint8_t>&) {
				const TextRecord& r = all[i]->second;
				DiskStamp now;
				same[i] = stamp_of(r.file, now) && now == r.stamp ? 1 : 0;
			});
			for (size_t i = 0; i < all.size(); ++i)
				if (!same[i])
				{
					++m_stats.stale;
					m_records.erase(all[i]); // the other iterators stay valid
				}
		}
		catch (...)
		{
			m_stats.stale += uint32_t(m_records.size());
			TextRecords().swap(m_records);
			m_failed.store(true);
		}
		m_stats.failed = m_stats.failed || m_failed.load();
		m_stats.check_ms = ms_since(start);
	}

	std::filesystem::path m_root;
	unsigned m_readers = 1;
	Priority m_priority = nullptr;
	ThreadGate m_gate = nullptr;
	bool m_tried = false; // start() was called
	bool m_started = false; // and its thread exists
	bool m_checked = false;
	std::thread m_thread;
	std::atomic<bool> m_cancel{false};
	std::atomic<bool> m_urgent{false};
	std::atomic<bool> m_failed{false}; // any thread: a thread was not given or a reader threw
	std::mutex m_mutex;
	std::condition_variable m_done_cv;
	bool m_done = false;
	TextRecords m_records;
	Stats m_stats;
};
} // namespace content
} // namespace coop
