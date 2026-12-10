#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace luabind::detail
{
template <typename Owner, typename Key, typename Value, std::size_t Capacity>
class generation_cache
{
	static_assert(Capacity != 0 && (Capacity & (Capacity - 1)) == 0);
	static_assert(std::is_pointer_v<Key> && std::is_pointer_v<Value>);

	struct entry
	{
		const Owner* owner = nullptr;
		Key key = nullptr;
		Value value = nullptr;
		std::uint64_t generation = 0;
		bool valid = false;
	};

	static std::size_t slot(Key key) noexcept
	{
		return (reinterpret_cast<std::uintptr_t>(key) >> 4) & (Capacity - 1);
	}

	entry entries_[Capacity]{};

public:
	bool find(const Owner* owner, Key key, std::uint64_t generation, Value& value) const noexcept
	{
		const entry& cached = entries_[slot(key)];
		if (!cached.valid || cached.owner != owner || cached.key != key || cached.generation != generation)
			return false;

		value = cached.value;
		return true;
	}

	void store(const Owner* owner, Key key, std::uint64_t generation, Value value) noexcept
	{
		entries_[slot(key)] = {owner, key, value, generation, true};
	}

	static generation_cache& for_current_thread() noexcept
	{
		static thread_local generation_cache cache;
		return cache;
	}
};
} // namespace luabind::detail
