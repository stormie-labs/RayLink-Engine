#pragma once

#include <windows.h>
#include <dxgi1_3.h>
#include <atomic>
#include <chrono>

// The swap chain's frame latency waitable object. Without it the CPU learns that the display queue is full only inside
// Present, after it already sampled input and simulated the next frame. With it the frame waits at its start, before
// input and game logic, so the input a frame shows is younger by the time the queue had kept it.
// Every swap chain of the renderer is created with the flag: the plain chain, the Streamline proxy and the FSR frame
// generation proxy, which supplies its own object, and the XeSS proxy. The flag stays through every ResizeBuffers via the
// creation flags. Main thread only, except the counters the console reads.
namespace dx12::latency
{
// r4_frame_latency: frames the CPU may queue ahead of the display. 0 creates the swap chain without the object, so
// DXGI limits the queue inside Present as before. Read at swap chain creation (once per run): a change applies when the game starts again.
inline int frames = 2;

// No wait lasts longer than kTimeoutMs. After kTimeoutsInRow timeouts in a row the frames stop waiting for kPause
// Presents, then try again; a failed wait ends the waiting until the next swap chain.
constexpr DWORD kTimeoutMs = 200;
constexpr unsigned kTimeoutsInRow = 5;
constexpr unsigned kPause = 600;

enum class Outcome { None, Waited, TimedOut, Paused, Failed };

// For r4_frame_times: since the swap chain was created.
struct Counters
{
	std::atomic<unsigned> limit{}, waits{}, timeouts{}, pauses{};
	std::atomic<double> lastUs{}, totalUs{}, longestUs{};
	std::atomic<bool> attached{}, failed{};
	void Reset()
	{
		limit = waits = timeouts = pauses = 0;
		lastUs = totalUs = longestUs = 0.0;
		attached = failed = false;
	}
};
inline Counters counters;

struct State
{
	HANDLE handle{};
	bool owed{};       // a Present entered the queue since the last wait: each wait takes one slot it returns
	unsigned inRow{};  // timeouts in a row
	unsigned paused{}; // Presents left without waiting
	bool failed{};
};
inline State state;

inline UINT Flag()
{
	return frames > 0 ? UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) : 0u;
}

inline void Detach()
{
	if (state.handle)
		CloseHandle(state.handle);
	state = {};
	counters.Reset();
}

// After the swap chain was created with Flag(). borrowed: the object belongs to a proxy, so a duplicate is kept.
inline HRESULT Attach(IDXGISwapChain1* chain, bool borrowed)
{
	Detach();
	if (!chain || !Flag())
		return S_FALSE;
	IDXGISwapChain2* waitable = nullptr;
	HRESULT hr = chain->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&waitable));
	if (FAILED(hr))
		return hr;
	const UINT limit = UINT(frames < 1 ? 1 : frames > 3 ? 3 : frames);
	hr = waitable->SetMaximumFrameLatency(limit);
	HANDLE handle = SUCCEEDED(hr) ? waitable->GetFrameLatencyWaitableObject() : nullptr;
	waitable->Release();
	if (FAILED(hr))
		return hr;
	if (!handle)
		return E_HANDLE;
	if (borrowed)
	{
		HANDLE own = nullptr;
		if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &own, SYNCHRONIZE, FALSE, 0))
			return HRESULT_FROM_WIN32(GetLastError());
		handle = own;
	}
	state.handle = handle;
	state.owed = true;
	counters.limit = limit;
	counters.attached = true;
	return S_OK;
}

// After a Present that entered the queue (S_OK, not a test or an occluded window).
inline void Presented()
{
	if (!state.handle)
		return;
	state.owed = true;
	if (state.paused)
		--state.paused;
}

// At the start of a frame. Never blocks longer than kTimeoutMs.
inline Outcome Wait()
{
	if (!state.handle || state.failed || !state.owed)
		return Outcome::None;
	state.owed = false;
	if (state.paused)
		return Outcome::None;
	const auto start = std::chrono::steady_clock::now();
	const DWORD result = WaitForSingleObjectEx(state.handle, kTimeoutMs, FALSE);
	const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
	counters.lastUs = us;
	counters.totalUs = counters.totalUs + us;
	if (us > counters.longestUs)
		counters.longestUs = us;
	if (result == WAIT_OBJECT_0)
	{
		state.inRow = 0;
		++counters.waits;
		return Outcome::Waited;
	}
	if (result == WAIT_TIMEOUT)
	{
		++counters.timeouts;
		if (++state.inRow < kTimeoutsInRow)
			return Outcome::TimedOut;
		state.inRow = 0;
		state.paused = kPause;
		++counters.pauses;
		return Outcome::Paused;
	}
	state.failed = true;
	counters.failed = true;
	return Outcome::Failed;
}
}
