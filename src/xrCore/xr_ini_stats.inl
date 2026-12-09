// Anomaly Coop: the CInifile objects alive now (CInifile::LiveStats). The set and its lock are never freed: an ini that dies
// while the process exits, after the statics are gone, still finds them.
namespace
{
xrCriticalSection& live_lock()
{
	static xrCriticalSection* lock = new xrCriticalSection();
	return *lock;
}
xr_unordered_flat_set<CInifile*>& live_set()
{
	static xr_unordered_flat_set<CInifile*>* set = new xr_unordered_flat_set<CInifile*>();
	return *set;
}
} // namespace

// Called at the end of a constructor: the data is loaded, another thread's report reads sizes that do not move under it.
void CInifile::LiveAdd()
{
	xrCriticalSectionGuard g(live_lock());
	live_set().insert(this);
}

void CInifile::LiveRemove()
{
	xrCriticalSectionGuard g(live_lock());
	live_set().erase(this);
}

void CInifile::LiveStats(xr_vector<LiveRow>& rows, u64& instances, u64& sections, u64& items, u64& distinct_items)
{
	rows.clear();
	instances = sections = items = distinct_items = 0;
	xr_unordered_flat_map<xr_string, LiveRow> by_file;
	// Roots can change on write. Reuse counts only within this locked report.
	xr_unordered_flat_map<const Root*, u64> totals;
	{
		xrCriticalSectionGuard g(live_lock());
		for (const CInifile* ini : live_set())
		{
			xr_string name(ini->m_file_name[0] ? ini->m_file_name : "<from memory>");
			toLowerCase(name);
			LiveRow& row = by_file[name];
			++row.instances;
			++instances;
			const Root& root = ini->data();
			row.sections += root.size();
			sections += root.size();
			auto entry = totals.emplace(&root, 0);
			u64& count = entry.first->second;
			if (entry.second)
			{
				for (const Sect& sect : root)
					count += sect.Data.size();
				distinct_items += count;
			}
			row.items += count;
			items += count;
		}
	}
	rows.reserve(by_file.size());
	for (auto& pair : by_file)
	{
		pair.second.file = pair.first;
		rows.push_back(pair.second);
	}
	std::sort(rows.begin(), rows.end(), [](const LiveRow& a, const LiveRow& b) { return a.items != b.items ? a.items > b.items : a.file < b.file; });
}
