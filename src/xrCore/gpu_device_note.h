#pragma once

#include "gpu_device_lost.h"
#include <atomic>
#include <excpt.h>

namespace xr_gpu
{
class DeviceNote
{
public:
	using Callback = bool(long, char*, unsigned int);

	void set(Callback* note)
	{
		callback.store(note, std::memory_order_release);
	}

	bool read(long code, char* out, unsigned int size) const
	{
		if (!out || !size)
			return false;
		out[0] = 0;
		Callback* const note = callback.load(std::memory_order_acquire);
		if (!note || !is_device_lost(code))
			return false;
		const bool written = invoke(note, code, out, size);
		out[size - 1] = 0;
		if (!written)
			out[0] = 0;
		return written && out[0] != 0;
	}

	void describe(long code, bool has_system_text, char* text, size_t size) const
	{
		char note[256];
		if (!read(code, note, sizeof(note)))
			return;
		if (!has_system_text)
			reason_text(code, text, size);
		append_before_line_end(text, size, note);
	}

private:
	// Keep SEH separate from C++ unwinding. A driver fault must leave the original crash report intact.
	static bool invoke(Callback* note, long code, char* out, unsigned int size)
	{
		__try
		{
			return note(code, out, size);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	// The renderer installs and clears this pointer. Each crash handler takes one snapshot.
	static_assert(std::atomic<Callback*>::is_always_lock_free, "Crash handlers cannot wait for the renderer.");
	std::atomic<Callback*> callback{nullptr};
};
}
