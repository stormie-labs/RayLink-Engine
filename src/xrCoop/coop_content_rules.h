// Content declarations may let players differ in how the game looks. A declaration must never
// switch off the comparison for scripts or configs wholesale. Any path component containing "coop", the
// spawns, levels and ai trees, and configs\system.ltx stay compared. Only configs\coop_content_*.ltx
// is always local, so a declaration can exist on one peer. Disk and wire use the same pattern rules.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace coop
{
class Reader;
class Writer;

// One file of the content manifest: relative path (lowercase, '\\' separators) and content hash.
struct ManifestEntry
{
	std::string path;
	uint64_t hash = 0;
};
using Manifest = std::vector<ManifestEntry>;
// Borrowed entries in manifest order. The source manifest must outlive the view and keep its entries in place.
using ManifestView = std::vector<const ManifestEntry*>;

struct ContentRules
{
	// Canonical lists use sorted, unique lower-case paths with backslashes.
	std::vector<std::string> local, check;
	static constexpr size_t kMaxPatterns = 1024;
	// The most patterns one peer may add per list. Real declarations hold only a few.
	static constexpr size_t kMaxPeerPatterns = 128;
	static constexpr size_t kMaxLength = 200;

	bool fits_wire() const;
	void write(Writer& w) const;
	// The Hello budget counts transmitted patterns before duplicate paths are collapsed.
	bool read(Reader& r, size_t* largest_wire_list = nullptr);
};
bool operator==(const ContentRules& a, const ContentRules& b);
inline bool operator!=(const ContentRules& a, const ContentRules& b) { return !(a == b); }
ContentRules union_rules(const ContentRules& a, const ContentRules& b);

struct ContentDeclaration
{
	std::string name;
	ContentRules rules;
	std::vector<std::string> refused;
};

ContentDeclaration parse_declaration(std::string_view text);
bool content_declaration_file(std::string_view gamedata_rel);
bool content_local(const ContentRules& rules, const std::string& gamedata_rel);
ManifestView content_compared_entries(const Manifest& full, const ContentRules& rules);
Manifest copy_manifest_entries(const ManifestView& entries);
Manifest content_filtered(const Manifest& full, const ContentRules& rules);
uint64_t content_fingerprint(const Manifest& full, const ContentRules& rules);
} // namespace coop
