#pragma once

#include <cstdint>

namespace coop
{
namespace voice_lifecycle
{
enum class Phase : std::uint8_t
{
	None,
	WaitReady,
	Rebind,
	Live
};

struct Update
{
	Phase phase = Phase::None;
	bool invalidate_world = false;
	bool initial = false;
};

class Tracker
{
public:
	Update observe(std::uint32_t epoch, std::uint32_t world_generation, bool ready) noexcept
	{
		if (!m_initialized)
		{
			m_initialized = true;
			m_epoch = epoch;
			m_world_generation = world_generation;
			m_ready = ready;
			return {ready ? Phase::Live : Phase::WaitReady, false, true};
		}

		const bool changed = epoch != m_epoch || world_generation != m_world_generation;
		if (changed)
		{
			const bool invalidate = m_ready && !m_transition_pending;
			const bool already_pending = m_transition_pending;
			m_epoch = epoch;
			m_world_generation = world_generation;
			m_ready = ready;
			m_transition_pending = true;
			if (ready)
				return {Phase::Rebind, invalidate, false};
			return {already_pending ? Phase::None : Phase::WaitReady, invalidate, false};
		}

		if (!ready)
		{
			if (!m_ready)
				return {};
			const bool invalidate = !m_transition_pending;
			m_ready = false;
			m_transition_pending = true;
			return {Phase::WaitReady, invalidate, false};
		}

		m_ready = true;
		if (m_transition_pending)
		{
			m_transition_pending = false;
			return {Phase::Live, false, false};
		}
		return {};
	}

	Phase phase() const noexcept
	{
		if (!m_ready)
			return Phase::WaitReady;
		return m_transition_pending ? Phase::Rebind : Phase::Live;
	}

	bool ready() const noexcept { return m_ready; }

	void clear() noexcept { *this = {}; }

private:
	std::uint32_t m_epoch = 0;
	std::uint32_t m_world_generation = 0;
	bool m_initialized = false;
	bool m_ready = false;
	bool m_transition_pending = false;
};
} // namespace voice_lifecycle
} // namespace coop
