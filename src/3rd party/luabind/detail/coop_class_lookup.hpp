#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <typeinfo>

namespace luabind::detail
{
	// Each registry owns its map and these hints. Registration only inserts or
	// assigns, so a map node stays valid and exposes even a replacement value.
	// Erasing nodes would require invalidation before the erase.
	template<class Map>
	class coop_class_lookup
	{
		using entry = typename Map::value_type;
		struct slot
		{
			// Concurrent const lookups can share a hint. Registration and teardown
			// still require exclusive ownership of the registry.
			std::atomic<const entry*> node{nullptr};
		};

		static constexpr std::size_t slot_count = 16;
		mutable slot slots[slot_count];

	public:
		typename Map::mapped_type find(const Map& classes, const typename Map::key_type& info) const
		{
			if constexpr (std::is_same_v<typename Map::key_type, const std::type_info*>)
			{
				// Adjacent RTTI records often share low address bits.
				const auto address = reinterpret_cast<std::uintptr_t>(info) / alignof(std::type_info);
				const auto index = (address ^ (address / slot_count)) % slot_count;
				auto& hint = slots[index].node;
				const entry* node = hint.load(std::memory_order_relaxed);
				if (node && node->first == info)
				{
					return node->second;
				}

				// Different RTTI addresses can compare equivalent. The ordered map
				// resolves aliases and collisions and remains the source of truth.
				const auto it = classes.find(info);
				if (it == classes.end())
				{
					return nullptr;
				}
				if (it->first == info)
				{
					hint.store(&*it, std::memory_order_relaxed);
				}
				return it->second;
			}
			else
			{
				const auto it = classes.find(info);
				return it == classes.end() ? nullptr : it->second;
			}
		}
	};
}
