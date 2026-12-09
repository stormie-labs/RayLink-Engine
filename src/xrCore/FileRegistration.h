#pragma once

// A rescan replaces entries while resolving a lookup. The file set and open
// readers must share a recursive lock, including lookups during shutdown.
// Locator entry points hold it through iterator use. Their private file_find_it
// and check_pathes helpers run under that same lock.
class FileIndexGuard
{
    static xrCriticalSection& Lock()
    {
        static auto* lock = new xrCriticalSection();
        return *lock;
    }

    xrCriticalSectionGuard held{Lock()};
    // A batch holds the lock throughout its lifetime. Only reentrant removals
    // on this thread can invalidate a completed or in-progress parent walk.
    inline static thread_local u64 removals = 0;

public:
    static u64 RemovalCount() { return removals; }
    static void Invalidate() { ++removals; }
};

class FileRemovalGuard final : public FileIndexGuard
{
public:
    FileRemovalGuard() { Invalidate(); }
};

// A batch lives on the stack inside one locked directory or archive loop.
// Only consecutive registrations can share a completed parent walk. Files,
// including overrides, always pass through the ordered registry.
class FileRegistrationBatch
{
    inline static thread_local u64 chains = 0;
    inline static thread_local u64 reused = 0;
    u64 observed = 0;
    string_path parent{};
    bool complete = false;

    static bool Enabled(const char* name)
    {
        char value[2];
        return GetEnvironmentVariableA(name, value, 2) == 1 && value[0] == '1';
    }

public:
    static bool Reuse()
    {
        static const bool enabled = Enabled("RAYLINK_FS_REUSE_PARENTS");
        return enabled;
    }

private:
    void Forget()
    {
        parent[0] = 0;
        complete = false;
    }

    // Only the name orders the set. Keep its storage stable on an overlay,
    // replace all metadata, and skip the parent walk just as for a duplicate.
    template<class Files, class File>
    static bool Insert(Files& files, File& entry)
    {
        auto pos = files.lower_bound(entry);
        if (pos != files.end() && !files.key_comp()(entry, *pos))
        {
            entry.name = pos->name;
            const_cast<File&>(*pos) = entry;
            return false;
        }
        entry.name = xr_strdup(entry.name);
        files.insert(pos, entry);
        return true;
    }

    bool Covered(const char* folder, bool mayRescan)
    {
        if (Reporting()) ++chains;
        if (!Reuse() || mayRescan)
        {
            Forget();
            return false;
        }
        if (complete && observed == FileIndexGuard::RemovalCount() && xr_strcmp(parent, folder) == 0)
        {
            if (Reporting()) ++reused;
            return true;
        }
        observed = FileIndexGuard::RemovalCount();
        complete = false;
        xr_strcpy(parent, sizeof(parent), folder);
        return false;
    }

public:
    // Enumerate in caller order. Recursion can reallocate the source vector,
    // so finish reading the entry before invoking either callback.
    template<class Locator, class Files, class Archive, class Descend>
    void ScanEntry(Locator& locator, Files& files, LPCSTR root, const _finddata_t& entry,
        bool noRecurse, Archive archive, Descend descend)
    {
        string_path path;
        xr_strcpy(path, sizeof(path), root);
        xr_strcat(path, entry.name);
        xr_strlwr(path);
        if (entry.attrib & _A_HIDDEN) return;

        const bool directory = (entry.attrib & _A_SUBDIR) != 0;
        if (directory)
        {
            if (noRecurse || !xr_strcmp(entry.name, ".") || !xr_strcmp(entry.name, "..")) return;
            Forget();
            xr_strcat(path, "\\");
        }
        else if (const char* ext = strext(path); ext && (!strncmp(ext, ".db", 3) || !strncmp(ext, ".xdb", 4)))
        {
            Forget();
            archive(path);
            return;
        }

        const u32 size = u32(entry.size);
        Register(locator, files, {path, ~u32(0), 0, 0, size, size, u32(entry.time_write)}, directory ? nullptr : this);
        if (directory) descend(path);
    }

    // Archive records, loose entries and individual writes share the same
    // Windows name limit, case folding and timestamp precision.
    template<class Locator, class Files>
    static void Register(Locator& locator, Files& files, typename Locator::file entry, FileRegistrationBatch* batch = nullptr)
    {
        FileIndexGuard guard;
        string256 name;
        xr_strcpy(name, sizeof(name), entry.name);
        xr_strlwr(name);
        entry.name = name;
        entry.modif &= ~u32(3);
        if (!Insert(files, entry)) return;

        string_path cursor;
        xr_strcpy(cursor, sizeof(cursor), entry.name);
        bool first = true;
        while (cursor[0] && cursor[1])
        {
            string_path path, folder;
            _splitpath(cursor, path, folder, nullptr, nullptr);
            xr_strcat(path, folder);
            // Check readiness at the first split. A lookup can trigger a rescan.
            if (first && batch && batch->Covered(path, locator.m_Flags.test(Locator::flReady | Locator::flNeedRescan)))
                return;
            if (!locator.exist(path))
            {
                // New parents inherit the file CRC. Only a newly created
                // immediate directory also inherits its archive.
                entry.name = xr_strdup(path);
                if (!first) entry.vfs = 0xffffffff;
                entry.ptr = entry.size_real = entry.size_compressed = 0;
                entry.modif = u32(-1);
                const auto added = files.insert(entry);
                R_ASSERT(added.second);
            }
            first = false;
            xr_strcpy(cursor, sizeof(cursor), path);
            const auto length = xr_strlen(cursor);
            if (length) cursor[length - 1] = 0;
        }
        if (batch && !first) batch->complete = batch->parent[0] != 0;
    }

    static bool Reporting()
    {
        static const bool enabled = Enabled("RAYLINK_FS_INDEX_STATS");
        return enabled;
    }

    static void BeginIndex() { chains = reused = 0; }

    // Hash fields explicitly, excluding pointers and padding. Loose entries
    // have no indexed content CRC. This diagnostic never opens their files.
    template<class Files, class Archives, class Paths>
    static void Report(const Files& files, const Archives& archives, const Paths& paths)
    {
        if (!Reporting()) return;
        FileIndexGuard guard;
        const auto game = paths.find("$game_data$");
        const char* gameRoot = game == paths.end() ? nullptr : game->second->m_Path;
        u32 digest = 0;
        auto name = [](const char* text, u32 seed) {
            return crc32(text, u32(xr_strlen(text)) + 1, seed);
        };
        for (const auto& archive : archives)
        {
            digest = name(archive.path.c_str(), digest);
            digest = crc32(&archive.vfs_idx, sizeof(archive.vfs_idx), digest);
        }
        // Logs and saves can change between runs. Also report the game alias
        // separately, with the same archive mapping and registration fields.
        const size_t rootLength = gameRoot ? xr_strlen(gameRoot) : 0;
        u32 gameDigest = digest, gameFiles = 0;
        for (const auto& file : files)
        {
            const u32 fields[] = {file.vfs, file.crc, file.ptr, file.size_real, file.size_compressed, file.modif};
            digest = crc32(fields, sizeof(fields), name(file.name, digest));
            if (rootLength && strncmp(file.name, gameRoot, rootLength) == 0)
            {
                gameDigest = crc32(fields, sizeof(fields), name(file.name, gameDigest));
                ++gameFiles;
            }
        }
        Msg("* [FS-index] reuse_parents=%d parent_chains=%llu reused=%llu files=%u archives=%u "
            "metadata_crc=%08x game_files=%u game_metadata_crc=%08x",
            int(Reuse()), chains, reused, u32(files.size()), u32(archives.size()), digest, gameFiles, gameDigest);
    }
};
