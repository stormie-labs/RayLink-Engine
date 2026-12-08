#pragma once

#include <chrono>
#include <windows.h>

namespace frame_limiter
{
// Use real focus even if simulation must stay active while another app has focus.
// Zero disables that limit. A lower player-selected limit always wins.
constexpr int effective_cap(bool focused, int requested, int background)
{
    return !focused && background && (!requested || background < requested) ? background : requested;
}

// One synchronization timer for the main thread. Use a scheduler sleep if the high resolution timer is unavailable.
class Timer
{
	HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
		TIMER_MODIFY_STATE | SYNCHRONIZE);

public:
	Timer() = default;
	Timer(const Timer&) = delete;
	Timer& operator=(const Timer&) = delete;

	~Timer()
	{
		if (handle)
			CloseHandle(handle);
	}

	void operator()(std::chrono::nanoseconds delay) const
	{
		LARGE_INTEGER due;
		due.QuadPart = -(delay.count() / 100); // relative, in 100 ns units
		if (handle && due.QuadPart < 0 && SetWaitableTimer(handle, &due, 0, nullptr, nullptr, FALSE))
		{
			if (WaitForSingleObject(handle, INFINITE) == WAIT_OBJECT_0)
				return;
		}
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(delay).count();
		if (ms > 0)
			Sleep(static_cast<DWORD>(ms));
	}
};

template<class Clock, class SleepUntilTail>
void wait(typename Clock::time_point& last, float seconds, SleepUntilTail&& sleep, bool focused = true)
{
	using namespace std::chrono;
	// A display can report zero Hz, making its reciprocal infinite. Use the
	// same fallback as GetMonitorRefresh before converting to integral ticks.
	if (!(seconds > 0.f && seconds <= 1.f))
		seconds = 1.f / 60.f;
	const auto deadline = last + ceil<typename Clock::duration>(duration<double>(seconds));
	// Leave a short margin for wake-up jitter. Only the monotonic clock releases the frame.
	const auto delay = deadline - Clock::now() - (focused ? microseconds(250) : microseconds(0));
	if (delay > Clock::duration::zero())
		sleep(duration_cast<nanoseconds>(delay));
	auto now = Clock::now();
	while (now < deadline)
	{
		YieldProcessor();
		now = Clock::now();
	}
	last = now; // no catch-up burst after a late wake or a long inactive stretch
}
}
