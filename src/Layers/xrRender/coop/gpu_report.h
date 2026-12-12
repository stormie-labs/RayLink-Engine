#pragma once

#include "../../../xrCoop/coop_gpu_passes_rules.h"
#include "../../../xrEngine/coop/coop_perf_overlay.h"

// Private to dx10HW.cpp (through device_output.h): the renderer's answer to perf_overlay 2 (coop_perf_overlay.h GpuReport).
namespace coop_render
{
#if defined(USE_DX11) && !defined(RAYLINK_DX12)
// DX11: the GPU time of the renderer's pass marks (PIX_EVENT, dxPixEventWrapper). The marks reach the device context's annotation
// interface (HW.pAnnotation); while the overlay asks, HW.pAnnotation is this stand-in, which writes a timestamp query at each
// begin and end, passes the call on to the real interface, and says a listener is there so the markers are issued at all. A frame
// is bracketed by a disjoint query from its first mark to the next frame's first mark and read kSlots frames later, without a
// flush. The queries are made at the first ask and released, and the real interface put back, when the overlay stops or the device
// goes. Threads: the thread that owns the immediate context (the main thread), one call at a time.
class PassTimer final : public ID3DUserDefinedAnnotation
{
public:
	// The overlay's ask: on, the times since the previous ask (the timer starts at the first); off, the timer stops. False: the
	// queries could not be made.
	bool ask(bool on, coop::gpu_passes::Report& out)
	{
		if (!on)
		{
			stop();
			return true;
		}
		if (!m_live && !start())
			return false;
		m_tally.report(out);
		m_tally.clear();
		return true;
	}

	// The device goes (the context may be gone already): put the real interface back and release the queries without a call to
	// the context.
	void stop()
	{
		if (HW.pAnnotation == this)
			HW.pAnnotation = m_real;
		release();
		m_live = m_recording = false;
		m_tally.clear();
		m_slots.clear();
	}

	// IUnknown: the stand-in lives as long as the renderer's module; other interfaces are the real one's.
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
	{
		if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3DUserDefinedAnnotation))
		{
			*out = static_cast<ID3DUserDefinedAnnotation*>(this);
			return S_OK;
		}
		return m_real ? m_real->QueryInterface(riid, out) : E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }

	// The marker keeps its end only for a begin answered with 0 or more: the depth stands in when no tool listens. Only a begin
	// opens a new frame; an end belongs to the frame of its begin, which stays open until the next frame's first begin.
	INT STDMETHODCALLTYPE BeginEvent(LPCWSTR name) override
	{
		if (m_live)
		{
			if (Device.dwFrame != m_frame || !m_recording)
				next_frame();
			stamp(m_marks[m_slot].begin(name));
		}
		const INT real = m_real ? m_real->BeginEvent(name) : -1;
		return real >= 0 ? real : INT(m_marks[m_slot].open());
	}

	INT STDMETHODCALLTYPE EndEvent() override
	{
		if (m_live && m_recording)
			stamp(m_marks[m_slot].end());
		const INT real = m_real ? m_real->EndEvent() : -1;
		return real >= 0 ? real : INT(m_marks[m_slot].open());
	}

	void STDMETHODCALLTYPE SetMarker(LPCWSTR name) override
	{
		if (m_real)
			m_real->SetMarker(name);
	}

	BOOL STDMETHODCALLTYPE GetStatus() override { return m_live ? TRUE : (m_real ? m_real->GetStatus() : FALSE); }

private:
	static constexpr u32 kStamps = 2 * coop::gpu_passes::kMaxMarks;

	bool start()
	{
		if (!HW.pDevice || !HW.pContext || !HW.pAnnotation)
			return false;
		D3D11_QUERY_DESC disjoint = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
		D3D11_QUERY_DESC stamp = {D3D11_QUERY_TIMESTAMP, 0};
		for (u32 s = 0; s < coop::gpu_passes::kSlots; ++s)
		{
			if (FAILED(HW.pDevice->CreateQuery(&disjoint, &m_disjoint[s])))
			{
				release();
				return false;
			}
			for (u32 i = 0; i < kStamps; ++i)
				if (FAILED(HW.pDevice->CreateQuery(&stamp, &m_stamps[s][i])))
				{
					release();
					return false;
				}
		}
		m_real = HW.pAnnotation; // HW's reference: it goes back with the pointer
		HW.pAnnotation = this;
		m_frame = Device.dwFrame;
		m_recording = false;
		m_live = true;
		return true;
	}

	void release()
	{
		for (u32 s = 0; s < coop::gpu_passes::kSlots; ++s)
		{
			if (m_disjoint[s])
				m_disjoint[s]->Release();
			m_disjoint[s] = nullptr;
			for (ID3D11Query*& q : m_stamps[s])
			{
				if (q)
					q->Release();
				q = nullptr;
			}
		}
	}

	// The timestamp of a begin or an end; -1: the mark is skipped.
	void stamp(int index)
	{
		if (index >= 0)
			HW.pContext->End(m_stamps[m_slot][index]);
	}

	void next_frame()
	{
		if (m_recording)
		{
			HW.pContext->End(m_disjoint[m_slot]);
			m_slots.close(m_slot);
		}
		read_ready();
		m_frame = Device.dwFrame;
		m_slot = m_slots.open(m_frame);
		m_marks[m_slot].clear();
		HW.pContext->Begin(m_disjoint[m_slot]);
		m_recording = true;
	}

	// Every closed frame the GPU has answered goes into the tally; an unanswered one waits for the next frame.
	void read_ready()
	{
		using namespace coop::gpu_passes;
		for (u32 s = 0; s < kSlots; ++s)
		{
			if (m_slots.state(s) != Slots::State::Closed)
				continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock = {};
			if (HW.pContext->GetData(m_disjoint[s], &clock, sizeof(clock), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
				continue;
			m_slots.read(s);
			if (clock.Disjoint)
				continue;
			const FrameMarks& marks = m_marks[s];
			double frame_us = 0;
			for (u32 i = 0; i < marks.count(); ++i)
			{
				const FrameMarks::Mark& m = marks.mark(i);
				UINT64 begin = 0, end = 0;
				if (!m.closed ||
				    HW.pContext->GetData(m_stamps[s][2 * i], &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
				    HW.pContext->GetData(m_stamps[s][2 * i + 1], &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
					continue;
				const double us = ticks_us(begin, end, clock.Frequency);
				if (us < 0)
					continue;
				if (m.depth == 0)
					frame_us += us;
				if (shown_as_pass(m.depth, m.has_child))
				{
					char name[kNameSize];
					narrow(m.name, name);
					m_tally.add(name, us);
				}
			}
			m_tally.frame(frame_us);
		}
	}

	ID3DUserDefinedAnnotation* m_real = nullptr;
	ID3D11Query* m_disjoint[coop::gpu_passes::kSlots] = {};
	ID3D11Query* m_stamps[coop::gpu_passes::kSlots][kStamps] = {};
	coop::gpu_passes::FrameMarks m_marks[coop::gpu_passes::kSlots];
	coop::gpu_passes::Slots m_slots;
	coop::gpu_passes::Tally m_tally;
	u32 m_slot = 0;
	u32 m_frame = 0;
	bool m_recording = false;
	bool m_live = false;
};

static PassTimer pass_timer;
#endif

#ifdef RAYLINK_DX12
// DX12: the pass times of the latest completed frame from the renderer's own frame trace. An ask keeps the trace's sampling on;
// it stops by itself some frames after the last ask, so an overlay switched off needs no call.
static void frame_report_passes(coop::gpu_passes::Report& out)
{
	const dx12::FrameReport report = dx12::RequestFrameReport();
	if (!report.available || !report.passes.submission)
		return;
	coop::gpu_passes::Tally tally;
	for (u32 i = 0; i < u32(dx12::native::Pass::Count); ++i)
		tally.add(dx12::native::pass_names[i], report.passes.us[i]);
	tally.frame(report.passes.markedUs);
	tally.report(out);
}
#endif
} // namespace coop_render
