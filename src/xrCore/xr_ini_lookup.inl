#pragma once

namespace ini_lookup
{
	using section_name = char[256];

	inline void normalize(section_name& section, LPCSTR name)
	{
		xr_strcpy(section, sizeof(section), name);
		strlwr(section);
	}

	inline const CInifile::Sect* exact(const CInifile::Root& root, LPCSTR name)
	{
		const auto it = std::lower_bound(root.begin(), root.end(), name, sect_pred);
		return it != root.end() && xr_strcmp(*it->Name, name) == 0 ? &*it : nullptr;
	}

	// line_exist first requires an exact match, then reads the lower-case section.
	// Reuse that match only within this call and only when normalization agrees.
	inline const CInifile::Sect* for_line(const CInifile& ini, const CInifile::Root& root, LPCSTR name)
	{
		const auto* match = exact(root, name);
		if (!match)
		{
			return nullptr;
		}

		section_name section;
		if (name && *name && strlen(name) < sizeof(section))
		{
			normalize(section, name);
			if (xr_strcmp(section, name) == 0)
			{
				return match;
			}
		}

		// Keep the reader's validation, diagnostics and mixed-case resolution.
		return &ini.r_section(name);
	}
}
