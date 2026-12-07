#include "stdafx.h"
#pragma hdrstop

#include "mezz_stringbuffer.h"
#include <cstring>

extern BOOL dltx_use_cache;
extern BOOL print_dltx_warnings;

namespace
{
// GAMMA opens this file from the shared game configuration directory. A writer
// truncates it before the first byte is ready. Hold the same lock through close
// in every game process, including readers that keep the file mapped while parsing.
class OptionsFileAccess
{
	HANDLE mutex = nullptr;

public:
	explicit OptionsFileAccess(const char* path)
	{
		if (!path) return;
		const char* name = path;
		for (const char* p = path; *p; ++p)
			if (*p == '/' || *p == '\\') name = p + 1;
		if (_stricmp(name, "axr_options.ltx") != 0) return;

		// One lock per Windows session also covers relative paths and linked game directories.
		mutex = CreateMutexW(nullptr, FALSE, L"Local\\RayLink.AxrOptions");
		R_ASSERT2(mutex, "Cannot open the shared game settings lock");
		const DWORD result = WaitForSingleObject(mutex, 30000);
		R_ASSERT2(result == WAIT_OBJECT_0 || result == WAIT_ABANDONED, "Cannot lock shared game settings");
		if (result == WAIT_ABANDONED)
			Msg("! The previous process exited while accessing axr_options.ltx");
	}

	~OptionsFileAccess()
	{
		if (!mutex) return;
		ReleaseMutex(mutex);
		CloseHandle(mutex);
	}

	OptionsFileAccess(const OptionsFileAccess&) = delete;
	OptionsFileAccess& operator=(const OptionsFileAccess&) = delete;
	bool shared() const { return mutex != nullptr; }
};
}

CInifile::CInifile(LPCSTR szFileName,
                   BOOL ReadOnly,
                   BOOL bLoad,
                   BOOL SaveAtEnd,
                   u32 sect_count
#ifndef _EDITOR
                   , allow_include_func_t allow_include_func
#endif
)

{
	PROF_EVENT("CInifile::CInifile FileName");
	if (szFileName && strstr(szFileName, "system"))
		Msg("-----loading %s", szFileName);

	m_file_name[0] = 0;
	m_flags.zero();
	if (szFileName)
		xr_strcpy(m_file_name, sizeof(m_file_name), szFileName);

	m_flags.set(eSaveAtEnd, SaveAtEnd);
	m_flags.set(eReadOnly, ReadOnly);

	if (bLoad)
	{
		const OptionsFileAccess access(szFileName);
		// Other processes cannot invalidate our cached copy when they save.
		if (access.shared()) InvalidateCache(szFileName);

		// Find in cache and use it, skip initiating IReader
		if (dltx_use_cache && IsValidFileNameForCache())
		{
			xr_string FileName(m_file_name);
			toLowerCase(FileName);

			xrCriticalSectionGuard g(CacheCS);
			auto CachedDataIt = CachedData.find(FileName);
			if (CachedDataIt != CachedData.end())
			{
				if (print_dltx_warnings)
					Msg("[DLTX] [%s] Found data in cache", m_file_name);
				// the cache's own root, shared (see m_shared): no copy
				m_shared = CachedDataIt->second;
				m_view.store(m_shared.get(), std::memory_order_release);
				LiveAdd();
				return;
			}
		}

		string_path path, folder;
		_splitpath(m_file_name, path, folder, 0, 0);
		xr_strcat(path, sizeof(path), folder);
		IReader* R = FS.r_open(szFileName);
		if (R)
		{
			if (sect_count)
				DATA.reserve(sect_count);
			Load(R, path
#ifndef _EDITOR
			     , allow_include_func
#endif
			);
			FS.r_close(R);
		}
	}
	LiveAdd();
}

bool CInifile::save_as(LPCSTR new_fname)
{
	// save if needed
	if (new_fname && new_fname[0])
		xr_strcpy(m_file_name, sizeof(m_file_name), new_fname);

	R_ASSERT(m_file_name&&m_file_name[0]);
	const OptionsFileAccess access(m_file_name);
	IWriter* F = FS.w_open_ex(m_file_name);
	if (!F)
		return false;
	if (!F->valid())
	{
		FS.w_close(F);
		return false;
	}

	xr_string FileName(m_file_name);
	toLowerCase(FileName);
	InvalidateCache(FileName.c_str());
	save_as(*F);
	FS.w_close(F);
	return (true);
}
