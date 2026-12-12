// The radio in this player's hands: the Lua of the radio (coop_voice_radio.script) names the set he holds and its frequency, this
// file says it to the decider of his level (VoiceRadioState) until it confirms (VoiceRadioSync), and tells the listener and the
// capture what the decider took: its kind, the frequency it is on now, the revision of that tuning, and the radio's keys.
#include "stdafx.h"
#include "coop_voice.h"
#include "coop_voice_parts.h"
#include "xrCoop/coop_mode.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_net.h"
#include "coop_world.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_input.h"
#include "Level.h"
#include "Actor.h"
#include "CustomDetector.h"
#include "inventory.h"
#include "inventory_item.h"
#include <utility>
#include "MainMenu.h"
#include "xr_level_controller.h"

namespace coop
{
namespace voice
{
namespace
{
using voice_radio::Kind;
u16 g_held_device = kNoId; // the set in his hands, local numbering; kNoId: none
u16 g_held_frequency = 0;
Kind g_held_kind = Kind::None; // what its section says
u32 g_intent_revision = 0; // of what he holds and its frequency
voice_radio::TuningReporter g_reporter;
voice_radio::TuningSync g_sync; // the decider's last word
int g_radio_steps = 0;
u16 g_radio_steps_item = kNoId;
bool g_panel_down = false, g_panel_requested = false;
Kind kind_of(u16 local)
{
	CObject* item = local == kNoId || !g_pGameLevel ? nullptr : Level().Objects.net_Find(local);
	if (!item)
	{
		return Kind::None;
	}
	const int kind = READ_IF_EXISTS(pSettings, r_s32, "coop_voice_radios", item->cNameSect().c_str(), 0);
	return kind == int(Kind::Rf) || kind == int(Kind::Walkie) ? Kind(kind) : Kind::None;
}
bool key_down(EGameActions action)
{
	if (!pInput || GetForegroundWindow() != Device.m_hWnd || (Console && Console->bVisible) || (MainMenu() && MainMenu()->IsActive()))
	{
		return false;
	}
	bool bound = false;
	for (int i = 0; i < 2; ++i)
	{
		const int key = get_action_dik(action, i);
		bound = bound || key > 0;
		if (key > 0 && pInput->iGetAsyncKeyState(key))
		{
			return true;
		}
	}
	return !bound && ((action == kCOOP_RADIO_TALK && pInput->iGetAsyncKeyState(DIK_INSERT)) ||
		(action == kCOOP_RADIO_PANEL && pInput->iGetAsyncKeyState(DIK_HOME)));
}
CCustomDevice* held_detector()
{
	auto* actor = world_up() ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
	auto* item = actor && actor->g_Alive() ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
	auto* device = item ? item->cast_custom_device() : nullptr;
	if (!device || !device->IsAttachedToHUD())
	{
		return nullptr;
	}
	const auto state = device->GetState();
	return state == CHUDState::eIdle || state == CCustomDevice::eIdleZoom ? device : nullptr;
}

void forget()
{
	g_radio_steps = 0;
	g_radio_steps_item = kNoId;
	g_panel_down = g_panel_requested = false;
	clear_radio_signal();
	g_held_device = kNoId;
	g_held_frequency = 0;
	g_held_kind = Kind::None;
	g_reporter.invalidate();
	g_sync = voice_radio::TuningSync();
}
} // namespace

// The Lua of the radio, each time it looks at his hands: the set (local id, kNoId: none) and its frequency.
bool tune_radio(u16 local, u16 frequency)
{
	const Kind kind = kind_of(local);
	if (local != kNoId && (kind == Kind::None || !voice_radio::frequency_valid(frequency)))
	{
		return false;
	}
	if (local == kNoId)
	{
		frequency = 0;
	}
	if (local != g_held_device || frequency != g_held_frequency || g_intent_revision == 0)
	{
		clear_radio_signal();
		g_held_device = local;
		g_held_frequency = frequency;
		g_held_kind = kind;
		voice_radio::bump_revision(g_intent_revision);
	}
	return true;
}
void radio_on_sync(PeerId from, Reader& r)
{
	voice_radio::TuningSync sync;
	if (from != kHostPeer || !sync.read(r) || sync.intent_revision != g_intent_revision)
	{
		return; // an answer to an older word of his: the next heartbeat brings the current one
	}
	if (sync.device != kNoId && (sync.device != join::to_host(g_held_device) || sync.tuned_frequency != g_held_frequency))
	{
		return;
	}
	if (sync.routing_revision != g_sync.routing_revision || sync.device != g_sync.device)
	{
		clear_radio_signal();
	}
	g_sync = sync;
	g_reporter.acknowledge(sync.intent_revision, mgr().now_ms());
}
void radio_frame(u64 now)
{
	if (!mgr().active() || !net::live() || !world_up() || !mode().actor_is_player())
	{
		if (g_intent_revision != 0 && (g_held_device != kNoId || g_sync.intent_revision != 0))
		{
			forget();
		}
		return;
	}
	const bool panel = key_down(kCOOP_RADIO_PANEL);
	g_panel_requested = g_panel_requested || (panel && !g_panel_down);
	g_panel_down = panel;
	if (g_reporter.due(g_intent_revision, now))
	{
		voice_radio::Tuning tuning;
		tuning.device = g_held_device == kNoId ? kNoId : join::to_host(g_held_device);
		if (g_held_device != kNoId && tuning.device == kNoId)
		{
			return;
		}
		tuning.frequency = g_held_frequency;
		tuning.revision = g_intent_revision;
		Writer w;
		tuning.write(w);
		net::client_send(Msg::VoiceRadioState, w, Lane::Reliable);
		g_reporter.sent(g_intent_revision, now);
	}
}
void radio_forget_world()
{
	forget();
	voice_radio::bump_revision(g_intent_revision);
}
void radio_reset()
{
	forget();
	g_intent_revision = 0;
}
voice_radio::Radio local_radio()
{
	if (g_held_device == kNoId || g_sync.device == kNoId || g_sync.intent_revision != g_intent_revision)
	{
		return {};
	}
	return {g_held_kind, g_sync.effective_frequency, g_sync.routing_revision, 0};
}
bool radio_key_down()
{
	if (local_radio().kind == Kind::None || !key_down(kCOOP_RADIO_TALK))
	{
		return false;
	}
	auto* device = held_detector();
	return device && device->ID() == g_held_device && device->IsWorking();
}
bool radio_wheel(int direction)
{
	if (!direction || !radio_input_enabled())
	{
		return false;
	}
	const auto* device = held_detector();
	if (!device || kind_of(device->ID()) != Kind::Walkie)
	{
		return false;
	}
	if (g_radio_steps_item != device->ID())
	{
		g_radio_steps = 0;
		g_radio_steps_item = device->ID();
	}
	const bool shift = pInput->iGetAsyncKeyState(DIK_LSHIFT) || pInput->iGetAsyncKeyState(DIK_RSHIFT);
	const int step = shift ? 10 : 1;
	g_radio_steps = std::clamp(g_radio_steps + (direction > 0 ? step : -step), -999, 999);
	return true;
}

int take_radio_steps()
{
	const int steps = std::exchange(g_radio_steps, 0);
	if (!steps)
	{
		return 0;
	}
	const u16 item = std::exchange(g_radio_steps_item, kNoId);
	const auto* device = held_detector();
	return device && device->ID() == item ? steps : 0;
}

bool radio_panel_requested()
{
	const bool requested = g_panel_requested;
	g_panel_requested = false;
	return requested;
}
RadioStatus radio_status()
{
	RadioStatus s;
	s.kind = int(g_held_kind);
	s.held = g_held_device != kNoId;
	s.confirmed = local_radio().kind != Kind::None;
	s.tuned = g_held_frequency;
	s.effective = s.confirmed ? g_sync.effective_frequency : 0;
	s.event = int(g_sync.event);
	s.transmitting = s.confirmed && radio_key_down() && is_local_speaking();
	return s;
}
} // namespace voice
} // namespace coop
