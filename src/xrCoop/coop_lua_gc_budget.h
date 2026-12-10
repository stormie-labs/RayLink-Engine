#pragma once

namespace coop
{
namespace lua_gc_budget
{
constexpr int kMinSliceUs = 100;
constexpr int kMaxSliceUs = 1200;
constexpr int kInitialSliceUs = 400;

class Controller
{
public:
	int slice_us() const { return m_slice_us; }

	void reset()
	{
		m_slice_us = kInitialSliceUs;
		m_last_debt_kb = 0;
		m_last_userdata_kb = 0;
		m_has_sample = false;
	}

	void observe(int elapsed_us, int debt_kb, int heap_kb, int userdata_kb)
	{
		const int debt = debt_kb > 0 ? debt_kb : 0;
		const int heap = heap_kb > 0 ? heap_kb : 1;
		const int userdata = userdata_kb > 0 ? userdata_kb : 0;
		const int growth_threshold = m_last_debt_kb / 8 > 8 ? m_last_debt_kb / 8 : 8;
		const bool debt_rising =
			m_has_sample && debt > m_last_debt_kb && debt - m_last_debt_kb > growth_threshold;
		const int userdata_growth_threshold = m_last_userdata_kb / 8 > 8 ? m_last_userdata_kb / 8 : 8;
		const bool userdata_rising = m_has_sample && userdata > m_last_userdata_kb &&
			userdata - m_last_userdata_kb > userdata_growth_threshold;
		const bool userdata_dominant = userdata >= 256 && userdata > heap / 8;

		if (elapsed_us > m_slice_us + m_slice_us / 2)
			m_slice_us = bound(m_slice_us * 3 / 4);
		else if (debt_rising || debt >= 256 || debt > heap / 16 || userdata_rising || userdata_dominant)
			m_slice_us = bound(m_slice_us + (m_slice_us / 8 > 25 ? m_slice_us / 8 : 25));
		else if (debt <= (heap / 128 > 32 ? heap / 128 : 32) && debt <= m_last_debt_kb)
			m_slice_us = bound(m_slice_us * 7 / 8);

		m_last_debt_kb = debt;
		m_last_userdata_kb = userdata;
		m_has_sample = true;
	}

private:
	static int bound(int value)
	{
		return value < kMinSliceUs ? kMinSliceUs : value > kMaxSliceUs ? kMaxSliceUs : value;
	}

	int m_slice_us = kInitialSliceUs;
	int m_last_debt_kb = 0;
	int m_last_userdata_kb = 0;
	bool m_has_sample = false;
};
} // namespace lua_gc_budget
} // namespace coop
