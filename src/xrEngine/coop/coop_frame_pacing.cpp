#include "stdafx.h"
#include "coop_frame_pacing.h"

#include "../frame_limiter.h"
#include "../frame_pacing.h"
#include "../XR_IOConsole.h"
#include "../xr_ioc_cmd.h"

#include <chrono>

namespace coop_frame_pacing
{
namespace
{
// Below every other entry of the render list (the cursor -3, the tools -5): the frame's draws are all queued when it waits.
constexpr int kRenderPriority = -6;

int g_smooth = 0; // frame_pacing_smooth

uint64_t now_us()
{
	using namespace std::chrono;
	return uint64_t(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

// In Device.seqRender exactly while frame_pacing_smooth is 1.
class Pacer : public pureRender
{
public:
	void OnRender() override
	{
		const uint64_t hold = m_smoother.arrive(now_us());
		if (hold)
		{
			auto from = std::chrono::steady_clock::now();
			frame_limiter::wait<std::chrono::steady_clock>(from, float(double(hold) / 1000000.0), m_timer);
		}
		m_smoother.released(now_us());
	}

	void follow_setting()
	{
		const bool on = g_smooth && !g_dedicated_server;
		if (on == m_listed)
			return;
		if (on)
			Device.seqRender.Add(this, kRenderPriority);
		else
			Device.seqRender.Remove(this);
		m_listed = on;
		m_smoother.clear();
	}

private:
	frame_pacing::Smoother m_smoother;
	frame_limiter::Timer m_timer;
	bool m_listed = false;
};

// Made at the first frame_pacing_smooth 1 and never freed: the device's render list may still name it while the process ends.
Pacer* g_pacer = nullptr;

class CCC_FramePacing : public CCC_Integer
{
public:
	CCC_FramePacing(LPCSTR name) : CCC_Integer(name, &g_smooth, 0, 1) {}

	void Execute(LPCSTR args) override
	{
		CCC_Integer::Execute(args);
		if (!g_pacer && g_smooth)
			g_pacer = xr_new<Pacer>();
		if (g_pacer)
			g_pacer->follow_setting();
	}
};
} // namespace

void register_console()
{
	CMD1(CCC_FramePacing, "frame_pacing_smooth");
}
} // namespace coop_frame_pacing
