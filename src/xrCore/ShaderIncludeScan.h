#pragma once

#include "ShaderSourceCrcStats.h"
#include <chrono>

namespace shader_scan
{
inline bool fastIncludeScan()
{
	static const bool enabled = [] {
		char flag[2];
		return !(GetEnvironmentVariableA("RAYLINK_DX12_NO_CRC_FAST", flag, 2) == 1 && flag[0] == '1');
	}();
	return enabled;
}

inline bool nextCandidate(const char*& cursor, const char* sourceEnd)
{
	if (!fastIncludeScan())
		return true;

	const char* mark = static_cast<const char*>(memchr(cursor, '#', sourceEnd - cursor));
	if (!mark)
		return false;

	// Preserve prefixes, embedded NULs and whitespace counted toward the line limit.
	while (mark > cursor && mark[-1] != '\r' && mark[-1] != '\n')
		--mark;
	cursor = mark;
	return true;
}

inline thread_local u64 crcCalls = 0;
inline thread_local u64 crcUs = 0;

class Measurement
{
	using Clock = std::chrono::steady_clock;
	const Clock::time_point start = Clock::now();

public:
	~Measurement()
	{
		++crcCalls;
		crcUs += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
	}
};

inline ShaderSourceCrcStats stats()
{
	return {crcCalls, crcUs, fastIncludeScan()};
}
} // namespace shader_scan
