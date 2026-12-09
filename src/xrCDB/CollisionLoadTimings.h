#pragma once
#include <atomic>

// A level read can include decompression at open and page faults on the first
// copy. Keep both timings. A reader supplied by the caller has no open sample.
namespace collision_load
{
inline bool Enabled(const char* name)
{
    char value[2];
    return GetEnvironmentVariableA(name, value, 2) == 1 && value[0] == '1';
}

inline u64 Tick()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

inline u64 Start()
{
    static const bool enabled = Enabled("RAYLINK_CDB_LOAD_STATS");
    return enabled ? Tick() : 0;
}

inline double Milliseconds(u64 from, u64 to)
{
    static const double scale = [] {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return 1000.0 / double(frequency.QuadPart);
    }();
    return from && to ? double(to - from) * scale : -1.0;
}

struct LoadTimes
{
    u64 openStart{}, opened{}, copying{}, copied{}, remapped{}, queued{};
    u32 vertices{}, triangles{};
    u64 Mark() const { return opened ? Tick() : 0; }
};

template<class Tree, class Group>
void Observe(Tree* tree, Group& tasks, bool published, bool teardown)
{
    const u64 queued = tree ? tree->firstQuery.exchange(0) : 0;
    const u64 first = queued ? Tick() : 0;
    double waited = 0;
    if (!published)
    {
        Log("! WARNING: syncronized CDB::query");
        const u64 start = queued ? Tick() : 0;
        tasks.wait();
        if (queued) waited = Milliseconds(start, Tick());
    }
    if (queued)
        Msg("* [CDB-first] id=%llu consumer=%s after_queue_ms=%.3f wait_ms=%.3f",
            queued, teardown ? "teardown" : "query", Milliseconds(queued, first), waited);
    if (!tree) return;
    tree->CheckFailure(teardown);
    // Publication permits queries before the worker returns. Only teardown
    // needs that tail. An unpublished tree already joined the task above.
    if (teardown && published && tree->submitted) tasks.wait();
}
}

namespace Opcode
{
// Only level loading supplies this record. Finish logging before publishing
// readiness, since the first consumer may immediately destroy the model.
struct LevelBuild
{
    collision_load::LoadTimes times;
    u64 started{}, indexed{}, checked{}, prepared{}, split{}, packed{};
    size_t bytes{};
    const char* centers = "off";

    explicit LevelBuild(collision_load::LoadTimes input) : times(input), started(times.Mark()) {}
    LevelBuild(const LevelBuild&) = delete;
    LevelBuild& operator=(const LevelBuild&) = delete;

    ~LevelBuild() { Complete(false); }

    void Complete(bool succeeded)
    {
        using collision_load::Milliseconds;
        if (!times.queued) return;
        const u64 end = collision_load::Tick();
        Msg("* [CDB-load] id=%llu vertices=%u triangles=%u open_ms=%.3f init_ms=%.3f copy_ms=%.3f "
            "callback_ms=%.3f close_ms=%.3f queue_ms=%.3f build_ms=%.3f centers=%s bytes=%llu "
            "indices_ms=%.3f check_ms=%.3f centers_ms=%.3f split_ms=%.3f pack_ms=%.3f ready=%d",
            times.queued, times.vertices, times.triangles,
            Milliseconds(times.openStart, times.opened), Milliseconds(times.opened, times.copying),
            Milliseconds(times.copying, times.copied), Milliseconds(times.copied, times.remapped),
            Milliseconds(times.remapped, times.queued), Milliseconds(times.queued, started),
            Milliseconds(started, end), centers, u64(bytes), Milliseconds(started, indexed),
            Milliseconds(indexed, checked), Milliseconds(checked, prepared),
            Milliseconds(prepared, split), Milliseconds(split, packed), int(succeeded));
        times.queued = 0;
    }
};
}
