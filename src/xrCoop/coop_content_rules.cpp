#include "coop_content_rules.h"
#include "coop_protocol.h"
#include "coop_text.h"

#include <algorithm>
#include <utility>

namespace coop
{
namespace
{
using Patterns = std::vector<std::string>;
using View = std::string_view;

std::string normalized(View s)
{
	std::string out = ascii::lowered(s);
	std::replace(out.begin(), out.end(), '/', '\\');
	return out;
}

void canonicalize(Patterns& patterns)
{
	std::sort(patterns.begin(), patterns.end());
	patterns.erase(std::unique(patterns.begin(), patterns.end()), patterns.end());
}

const char* refusal(View p)
{
	if (p.empty())
	{
		return "empty pattern";
	}
	if (p.size() > ContentRules::kMaxLength)
	{
		return "pattern exceeds 200 bytes";
	}
	if (p.front() == '\\' || p.find(':') != View::npos || p.find("..") != View::npos)
	{
		return "expected a relative gamedata path";
	}
	if (p.find('=') != View::npos)
	{
		return "expected one pattern without an assignment";
	}
	if (p.find('?') != View::npos)
	{
		return "only * wildcards are supported";
	}
	if (std::any_of(p.begin(), p.end(), [](char c) { return static_cast<unsigned char>(c) < 32; }))
	{
		return "control character in path";
	}
	const size_t leaf = p.rfind('\\') + 1;
	const size_t star = p.find('*');
	if (leaf == p.size() || star < leaf)
	{
		bool visual = false;
		for (View root : {"shaders\\", "textures\\", "sounds\\", "configs\\environment\\", "configs\\text\\", "configs\\ui\\"})
		{
			if (p.substr(0, root.size()) == root)
			{
				visual = true;
			}
		}
		if (!visual)
		{
			return "folder patterns require a visual or sound folder";
		}
	}
	const size_t leaf_star = p.find('*', leaf);
	if (leaf_star != View::npos && leaf_star - leaf < 3)
	{
		return "expected three literal characters before the first filename wildcard";
	}
	return nullptr;
}

bool starts_with(View path, View prefix)
{
	return path.substr(0, prefix.size()) == prefix;
}

bool matches(View pattern, View path)
{
	if (pattern.empty())
	{
		return false;
	}
	const bool folder = pattern.back() == '\\';
	const size_t first_star = pattern.find('*');
	if (first_star == View::npos)
	{
		return folder ? path.size() > pattern.size() && starts_with(path, pattern) : path == pattern;
	}

	if (!starts_with(path, pattern.substr(0, first_star)))
	{
		return false;
	}
	size_t p = first_star, i = first_star, star = View::npos, retry = 0;
	while (i < path.size())
	{
		if (p == pattern.size() && folder)
		{
			return true;
		}
		if (p < pattern.size() && pattern[p] == '*')
		{
			star = ++p;
			retry = i;
		}
		else if (p < pattern.size() && pattern[p] == path[i])
		{
			if (path[i] == '\\')
			{
				star = View::npos;
			}
			++i;
			++p;
		}
		else if (star != View::npos && retry < path.size() && path[retry] != '\\')
		{
			p = star;
			i = ++retry;
		}
		else
		{
			return false;
		}
	}
	while (p < pattern.size() && pattern[p] == '*')
	{
		++p;
	}
	return p == pattern.size() && !folder;
}

bool local_canonical_path(const ContentRules& rules, View path)
{
	if (path.find("coop") != View::npos)
	{
		return content_declaration_file(path);
	}
	if (rules.local.empty() || path == "configs\\system.ltx" || starts_with(path, "spawns\\") ||
		starts_with(path, "levels\\") || starts_with(path, "ai\\"))
	{
		return false;
	}
	const auto hit = [path](const std::string& p) { return matches(p, path); };
	return std::any_of(rules.local.begin(), rules.local.end(), hit) &&
		!std::any_of(rules.check.begin(), rules.check.end(), hit);
}

bool read_list(Reader& r, Patterns& out)
{
	const uint64_t count = r.varu();
	if (!r.ok() || count > ContentRules::kMaxPatterns || count > r.remaining())
	{
		return false;
	}
	out.reserve(size_t(count));
	for (size_t i = 0; i < count; ++i)
	{
		const uint64_t size = r.varu();
		if (!r.ok() || size > ContentRules::kMaxLength || size > r.remaining())
		{
			return false;
		}
		const View raw(reinterpret_cast<const char*>(r.cursor()), size_t(size));
		auto pattern = normalized(ascii::trim(raw, ascii::space_tab_cr));
		if (refusal(pattern))
		{
			return false;
		}
		r.skip(size_t(size));
		out.push_back(std::move(pattern));
	}
	return true;
}
} // namespace

bool ContentRules::fits_wire() const
{
	for (const Patterns* list : {&local, &check})
	{
		if (list->size() > kMaxPatterns)
		{
			return false;
		}
		for (const std::string& pattern : *list)
		{
			if (refusal(pattern))
			{
				return false;
			}
		}
	}
	return true;
}

bool ContentRules::read(Reader& r, size_t* largest_wire_list)
{
	ContentRules result;
	if (!read_list(r, result.local) || !read_list(r, result.check))
	{
		r.skip(r.remaining() + 1);
		return false;
	}
	if (largest_wire_list)
	{
		*largest_wire_list = std::max(result.local.size(), result.check.size());
	}
	canonicalize(result.local);
	canonicalize(result.check);
	*this = std::move(result);
	return true;
}

void ContentRules::write(Writer& w) const
{
	for (const Patterns* list : {&local, &check})
	{
		w.varu(list->size());
		for (const auto& p : *list)
		{
			w.str(p);
		}
	}
}

bool operator==(const ContentRules& a, const ContentRules& b)
{
	return a.local == b.local && a.check == b.check;
}

ContentRules union_rules(const ContentRules& a, const ContentRules& b)
{
	ContentRules result = a;
	result.local.insert(result.local.end(), b.local.begin(), b.local.end());
	result.check.insert(result.check.end(), b.check.begin(), b.check.end());
	canonicalize(result.local);
	canonicalize(result.check);
	return result;
}

ContentDeclaration parse_declaration(View text)
{
	ContentDeclaration d;
	View section;
	if (text.substr(0, 3) == "\xEF\xBB\xBF")
	{
		text.remove_prefix(3);
	}
	while (!text.empty())
	{
		const size_t nl = text.find('\n');
		View line = text.substr(0, nl);
		text.remove_prefix(nl == View::npos ? text.size() : nl + 1);
		line = ascii::trim(line.substr(0, line.find(';')), ascii::space_tab_cr);
		if (line.empty())
		{
			continue;
		}
		if (line.front() == '[' && line.find(']') == line.size() - 1)
		{
			section = line;
			continue;
		}
		if (ascii::iequals(section, "[content]"))
		{
			const size_t eq = line.find('=');
			if (eq != View::npos && ascii::iequals(ascii::trim(line.substr(0, eq), ascii::space_or_tab), "name"))
			{
				d.name = ascii::trim(line.substr(eq + 1), ascii::space_or_tab);
			}
			continue;
		}
		const bool local = ascii::iequals(section, "[local]");
		if (!local && !ascii::iequals(section, "[check]"))
		{
			continue;
		}
		std::string pattern = normalized(line);
		if (const char* why = refusal(pattern))
		{
			d.refused.push_back(std::string(line) + ": " + why);
		}
		else
		{
			(local ? d.rules.local : d.rules.check).push_back(std::move(pattern));
		}
	}
	canonicalize(d.rules.local);
	canonicalize(d.rules.check);
	return d;
}

bool content_declaration_file(View path)
{
	const size_t sep = path.find_first_of("/\\");
	if (sep == View::npos || !ascii::iequals(path.substr(0, sep), "configs"))
	{
		return false;
	}
	const View file = path.substr(sep + 1);
	return ascii::istarts_with(file, "coop_content_") && file.find_first_of("/\\") == View::npos &&
		ascii::iequals(file.substr(file.size() - 4), ".ltx");
}

bool content_local(const ContentRules& rules, const std::string& gamedata_rel)
{
	if (rules.local.empty())
	{
		return content_declaration_file(gamedata_rel);
	}
	return local_canonical_path(rules, normalized(gamedata_rel));
}

ManifestView content_compared_entries(const Manifest& full, const ContentRules& rules)
{
	constexpr View gamedata = "gamedata\\";
	ManifestView kept;
	kept.reserve(full.size());
	for (const auto& entry : full)
	{
		const View path = entry.path;
		if (!starts_with(path, gamedata) || !local_canonical_path(rules, path.substr(gamedata.size())))
		{
			kept.push_back(&entry);
		}
	}
	return kept;
}

Manifest copy_manifest_entries(const ManifestView& entries)
{
	Manifest result;
	result.reserve(entries.size());
	for (const auto* entry : entries)
	{
		result.push_back(*entry);
	}
	return result;
}

Manifest content_filtered(const Manifest& full, const ContentRules& rules)
{
	return copy_manifest_entries(content_compared_entries(full, rules));
}

uint64_t content_fingerprint(const Manifest& full, const ContentRules& rules)
{
	return manifest_entries_fingerprint(content_compared_entries(full, rules));
}
} // namespace coop
