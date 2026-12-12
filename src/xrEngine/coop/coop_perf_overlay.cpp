#include "stdafx.h"
#include "coop_perf_overlay.h"

#include "../GameFont.h"
#include "../Stats.h"
#include "../XR_IOConsole.h"
#include "../xr_ioc_cmd.h"
#include "../../xrCoop/coop_frame_stats_rules.h"
#include "../../xrCoop/coop_gpu_passes_rules.h"

#include <atomic>
#include <chrono>
#include <psapi.h> // GetProcessMemoryInfo (K32GetProcessMemoryInfo in kernel32)

namespace coop_perf_overlay
{
namespace
{
using namespace coop::frame_stats;

constexpr float kTextHeight = 0.02f; // of the screen height, as the stock camera position line
constexpr float kMargin = 8.f; // px from the screen's edges
constexpr u32 kTextColor = 0xFFF0F0F0;
// The render list runs from the highest priority down: after the level, the HUD and the menus, before the console (1) and the
// cursor (-3), so the console still covers the overlay.
constexpr int kRenderPriority = 2;

int g_detail = 0; // perf_overlay
int g_corner = 0; // perf_overlay_pos
std::atomic<GpuReport> g_gpu_report{nullptr}; // the renderer's, while its device lives

uint64_t now_us()
{
	using namespace std::chrono;
	return uint64_t(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

// The process's private memory, MB; 0 when Windows does not say.
uint32_t memory_mb()
{
	PROCESS_MEMORY_COUNTERS_EX counters{};
	if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
		return 0;
	return uint32_t(counters.PrivateUsage >> 20);
}

// The frame lines, then the GPU lines (none below perf_overlay 2).
void draw_lines(CGameFont& font, const Lines& lines, const coop::gpu_passes::Lines& gpu, Corner corner)
{
	const char* text[kMaxLines + 1 + coop::gpu_passes::kShown];
	uint32_t count = 0;
	for (uint32_t i = 0; i < lines.count; ++i)
		text[count++] = lines.text[i];
	for (uint32_t i = 0; i < gpu.count; ++i)
		text[count++] = gpu.text[i];
	const float saved = font.GetHeight();
	font.SetHeightI(kTextHeight);
	font.SetColor(kTextColor);
	const float step = font.CurrentHeight_();
	const bool right = corner == Corner::TopRight || corner == Corner::BottomRight;
	const bool bottom = corner == Corner::BottomLeft || corner == Corner::BottomRight;
	float y = bottom ? float(Device.dwHeight) - kMargin - step * float(count) : kMargin;
	for (uint32_t i = 0; i < count; ++i, y += step)
	{
		const float x = right ? float(Device.dwWidth) - kMargin - font.SizeOf_(text[i]) : kMargin;
		font.Out(x, y, "%s", text[i]);
	}
	font.OnRender();
	font.SetHeight(saved);
}

// In Device.seqRender while perf_overlay is above 0: each call is one drawn frame, between the device's Begin and End.
class Overlay : public pureRender
{
public:
	void OnRender() override
	{
		CGameFont* font = Device.Statistic ? Device.Statistic->Font() : nullptr;
		if (!font)
			return;
		const int detail = detail_of(g_detail);
		const uint64_t now = now_us();
		if (m_have_frame)
			m_ring.push(uint32_t(std::min<uint64_t>(now - m_frame_us, kGapUs)));
		m_frame_us = now;
		m_have_frame = true;
		if (refresh_due(now, m_text_us, !m_have_text || detail != m_detail))
		{
			m_lines = describe(summarize(m_ring, m_scratch), detail, detail > 1 ? memory_mb() : 0);
			ask_gpu(detail > 1);
			m_text_us = now;
			m_detail = detail;
			m_have_text = true;
		}
		draw_lines(*font, m_lines, m_gpu_lines, corner_of(g_corner));
	}

	// perf_overlay changed: in the render list exactly while it is on. Off forgets the last frame, so the first interval after
	// it is switched on again is not the time it was off.
	void follow_setting()
	{
		const bool on = detail_of(g_detail) > 0;
		if (on == m_listed)
			return;
		if (on)
			Device.seqRender.Add(this, kRenderPriority);
		else
			Device.seqRender.Remove(this);
		m_listed = on;
		m_have_frame = false;
		m_have_text = false;
		if (!on)
			ask_gpu(false);
	}

private:
	// The renderer's GPU lines while `want`; a refusal leaves them out until the next refresh, a renderer without an answer always.
	void ask_gpu(bool want)
	{
		const GpuReport report = g_gpu_report.load();
		if (want && report)
		{
			m_gpu = coop::gpu_passes::Report();
			m_asked = true;
			m_gpu_lines = report(true, m_gpu) ? coop::gpu_passes::describe(m_gpu) : coop::gpu_passes::Lines();
			return;
		}
		if (m_asked && report)
			report(false, m_gpu);
		m_asked = false;
		m_gpu_lines = coop::gpu_passes::Lines();
	}

	Ring m_ring;
	uint32_t m_scratch[kCapacity];
	Lines m_lines;
	coop::gpu_passes::Report m_gpu;
	coop::gpu_passes::Lines m_gpu_lines;
	bool m_asked = false; // the renderer was asked with on and not told off since
	uint64_t m_frame_us = 0; // the previous drawn frame
	uint64_t m_text_us = 0; // the last rewrite of the text
	int m_detail = 0; // the detail the text was written for
	bool m_have_frame = false;
	bool m_have_text = false;
	bool m_listed = false;
};

// Made at the first perf_overlay above 0: an overlay never switched on costs no memory. Never freed: the device's render list
// may still name it while the process ends.
Overlay* g_overlay = nullptr;

class CCC_PerfOverlay : public CCC_Integer
{
public:
	CCC_PerfOverlay(LPCSTR name) : CCC_Integer(name, &g_detail, 0, kDetailMax) {}

	void Execute(LPCSTR args) override
	{
		CCC_Integer::Execute(args);
		if (!g_overlay && g_detail > 0)
			g_overlay = xr_new<Overlay>();
		if (g_overlay)
			g_overlay->follow_setting();
	}
};
} // namespace

void publish_gpu_report(GpuReport report)
{
	g_gpu_report.store(report);
}

void register_console()
{
	CMD1(CCC_PerfOverlay, "perf_overlay");
	CMD4(CCC_Integer, "perf_overlay_pos", &g_corner, 0, 3);
}
} // namespace coop_perf_overlay
