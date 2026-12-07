// Proximity voice uses one capture, validation and playback path for every player.
#include "stdafx.h"
#include "coop_voice.h"
#include "xrCoop/coop_voice_rules.h"
#include "xrCoop/coop_hash.h"
#include "xrCoop/coop_mode.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_players.h"
#include "coop_net.h"
#include "coop_world.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/xr_input.h"
#include "Level.h"
#include "Actor.h"
#include "MainMenu.h"
#include "xr_level_controller.h"
#include <mmsystem.h>
#include <array>
#include <cstring>

namespace coop
{
namespace voice
{
namespace
{
constexpr u64 kDeviceRetryMs = 3000;
constexpr u64 kPositionFreshMs = 500;
int g_enabled = 1, g_muted = 0, g_volume = 100, g_mode = 0, g_threshold = 650;
int g_input_index = -1, g_output_index = -1, g_self_loopback = 0;
int g_open_input_index = -2, g_open_output_index = -2;
u64 g_input_retry_at = 0, g_output_retry_at = 0, g_last_tx = 0, g_last_audio_at = 0;
u64 g_tx_frames = 0, g_rx_frames = 0, g_bad_frames = 0;
u32 g_tx_sequence = 0, g_revision = 0;
int g_previous_mode = 0, g_previous_input = -1, g_previous_output = -1, g_previous_volume = 100,
	g_previous_loopback = 0;
bool g_input_error = false, g_output_error = false;
const char* g_status = "off";
std::array<u16, kMaxPeerSlots + 1> g_active_speakers = []
{
	std::array<u16, kMaxPeerSlots + 1> ids;
	ids.fill(kNoId);
	return ids;
}();
u32 g_input_count = 0, g_output_count = 0;
u64 g_devices_checked = 0;
bool g_devices_known = false;
Vad g_vad;
Mixer g_mixer;
size_t g_capture_next = 0;
struct CaptureBuffer
{
	WAVEHDR header{};
	Pcm samples{};
	bool prepared = false;
};
struct OutputBuffer
{
	WAVEHDR header{};
	Pcm samples{};
	bool prepared = false;
};
HWAVEIN g_capture_device = nullptr;
HWAVEOUT g_output_device = nullptr;
CaptureBuffer g_capture[3];
OutputBuffer g_output[4];
UINT input_device_id()
{
	return g_input_index < 0 ? WAVE_MAPPER : UINT(g_input_index);
}
UINT output_device_id()
{
	return g_output_index < 0 ? WAVE_MAPPER : UINT(g_output_index);
}
void close_capture()
{
	if (!g_capture_device)
	{
		return;
	}
	waveInStop(g_capture_device);
	waveInReset(g_capture_device);
	for (CaptureBuffer& b : g_capture)
	{
		if (b.prepared)
		{
			waveInUnprepareHeader(g_capture_device, &b.header, sizeof(b.header));
			b.prepared = false;
		}
		b.header = WAVEHDR{};
	}
	waveInClose(g_capture_device);
	g_capture_device = nullptr;
	g_open_input_index = -2;
}

bool open_capture()
{
	if (g_capture_device && g_open_input_index == g_input_index)
	{
		return true;
	}
	const u64 now = mgr().now_ms();
	if (now < g_input_retry_at)
	{
		g_input_error = true;
		return false;
	}
	if (g_capture_device)
	{
		close_capture();
	}
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = 1;
	format.nSamplesPerSec = kRate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
	format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
	if (g_input_index >= 0 && UINT(g_input_index) >= waveInGetNumDevs())
	{
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: selected microphone index %d is unavailable", g_input_index);
		g_input_error = true;
		return false;
	}
	MMRESULT result = waveInOpen(&g_capture_device, input_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR)
	{
		g_capture_device = nullptr;
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open microphone device %d (MMRESULT %u)", g_input_index, u32(result));
		g_input_error = true;
		return false;
	}
	g_open_input_index = g_input_index;
	for (CaptureBuffer& b : g_capture)
	{
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		b.header.dwBufferLength = DWORD(sizeof(b.samples));
		result = waveInPrepareHeader(g_capture_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot prepare microphone buffer (MMRESULT %u)", u32(result));
			close_capture();
			g_input_error = true;
			return false;
		}
		b.prepared = true;
		result = waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot queue microphone buffer (MMRESULT %u)", u32(result));
			close_capture();
			g_input_error = true;
			return false;
		}
	}
	result = waveInStart(g_capture_device);
	if (result != MMSYSERR_NOERROR)
	{
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot start microphone capture (MMRESULT %u)", u32(result));
		close_capture();
		g_input_error = true;
		return false;
	}
	g_input_retry_at = 0;
	g_input_error = false;
	g_capture_next = 0;
	return true;
}

void close_output()
{
	if (!g_output_device)
	{
		return;
	}
	waveOutReset(g_output_device);
	for (OutputBuffer& b : g_output)
	{
		if (b.prepared)
		{
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
		}
		b.header = WAVEHDR{};
	}
	waveOutClose(g_output_device);
	g_output_device = nullptr;
	g_open_output_index = -2;
}

bool open_output()
{
	if (g_output_device && g_open_output_index == g_output_index)
	{
		return true;
	}
	const u64 now = mgr().now_ms();
	if (now < g_output_retry_at)
	{
		g_output_error = true;
		return false;
	}
	if (g_output_device)
	{
		close_output();
	}
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = 1;
	format.nSamplesPerSec = kRate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
	format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
	if (g_output_index >= 0 && UINT(g_output_index) >= waveOutGetNumDevs())
	{
		g_output_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: selected playback device index %d is unavailable", g_output_index);
		g_output_error = true;
		return false;
	}
	const MMRESULT result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR)
	{
		g_output_device = nullptr;
		g_output_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open playback device %d (MMRESULT %u)", g_output_index, u32(result));
		g_output_error = true;
		return false;
	}
	g_open_output_index = g_output_index;
	g_output_retry_at = 0;
	g_output_error = false;
	return true;
}

u32 map_stamp()
{
	return g_pGameLevel ? fnv1a32(Level().name().c_str()) : 0;
}
bool focused()
{
	return pInput && GetForegroundWindow() == Device.m_hWnd && !(Console && Console->bVisible) &&
		   !(MainMenu() && MainMenu()->IsActive());
}
bool bound_key_down()
{
	if (!pInput)
	{
		return false;
	}
	for (int i = 0; i < 2; ++i)
	{
		const int key = get_action_dik(kCOOP_VOICE, i);
		if (key > 0 && pInput->iGetAsyncKeyState(key))
		{
			return true;
		}
	}
	return false;
}
bool has_ptt_binding()
{
	return get_action_dik(kCOOP_VOICE, 0) > 0 || get_action_dik(kCOOP_VOICE, 1) > 0;
}
bool local_actor_position(Fvector& pos)
{
	if (!world_up() || !mode().actor_is_player())
	{
		return false;
	}
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor)
	{
		return false;
	}
	pos = actor->Position();
	return _valid(pos);
}
u16 character_of(PeerId peer)
{
	if (peer == mgr().self() && mode().actor_is_player())
	{
		return join::to_host(0);
	}
	return join::proxy_of_peer(peer);
}
bool position_of(PeerId peer, Fvector& pos)
{
	if (peer == mgr().self() && mode().actor_is_player())
	{
		return local_actor_position(pos);
	}
	const u16 id = character_of(peer);
	u64 age = 0;
	return id != kNoId && players::reported_position(id, pos, age) && age <= kPositionFreshMs && _valid(pos);
}
void on_frame_from_player(PeerId from, Reader& r)
{
	// Relay does not inherit the decider machine's personal enable/mute/device settings.
	if (!mode().leads_level() || !world_up() || mode().where(from) != Where::Here)
	{
		return;
	}
	const PeerInfo* sender = mgr().session().peer(from);
	const bool own = from == mgr().self() && mode().actor_is_player();
	if (!own && (!sender || !sender->plays || sender->state != PeerState::Joined))
	{
		return;
	}
	Frame frame;
	if (!frame.read(r) || frame.map != map_stamp())
	{
		++g_bad_frames;
		return;
	}
	Audio audio;
	audio.frame = frame;
	audio.speaker = character_of(from);
	Fvector source;
	if (audio.speaker == kNoId || !position_of(from, source))
	{
		return;
	}
	audio.pos[0] = source.x;
	audio.pos[1] = source.y;
	audio.pos[2] = source.z;
	Writer out;
	audio.write(out);
	mode().deliver_filtered(Msg::VoiceAudio, out, Lane::Unreliable, kInvalidPeer,
							[&](PeerId to)
							{
								if (mode().where(to) != Where::Here)
								{
									return false;
								}
								Fvector listener;
								return position_of(to, listener) && nearby(audio.pos, &listener.x);
							});
}
void on_audio(PeerId from, Reader& r)
{
	if (from != kHostPeer || !g_enabled || !net::live() || !world_up() || !mode().actor_is_player())
	{
		return;
	}
	Audio audio;
	if (!audio.read(r))
	{
		++g_bad_frames;
		return;
	}
	const u16 local = join::to_local(audio.speaker);
	const bool self = local == 0;
	const PeerId peer = self ? mgr().self() : world::avatar_peer(local);
	if (peer == kInvalidPeer || mode().where(peer) != Where::Here || (!self && !world::is_player_proxy(local)))
	{
		return;
	}
	Fvector listener;
	if (!local_actor_position(listener))
	{
		return;
	}
	if (g_mixer.enqueue(audio, local, map_stamp(), mgr().now_ms(), gain_at(audio.pos, &listener.x, g_volume), self,
						g_self_loopback != 0))
	{
		++g_rx_frames;
		g_last_audio_at = mgr().now_ms();
	}
}
void clear_capture_state()
{
	close_capture();
	g_vad.reset();
	g_last_tx = 0;
}
void capture_frame()
{
	const bool allowed = capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(),
										 mode().actor_is_player(), focused(), g_mode == 1, bound_key_down());
	if (!allowed)
	{
		clear_capture_state();
		return;
	}
	if (!open_capture())
	{
		return;
	}
	for (size_t count = 0; count < 3; ++count)
	{
		CaptureBuffer& b = g_capture[g_capture_next];
		if (!(b.header.dwFlags & WHDR_DONE))
		{
			break;
		}
		if (b.header.dwBytesRecorded == sizeof(b.samples) &&
			(g_mode == 0 || g_vad.accepts(b.samples, mgr().now_ms(), g_threshold)))
		{
			Frame frame;
			frame.map = map_stamp();
			frame.sequence = ++g_tx_sequence;
			for (size_t i = 0; i < kSamples; ++i)
			{
				frame.audio[i] = encode_mulaw(b.samples[i]);
			}
			Writer payload;
			frame.write(payload);
			net::client_send(Msg::VoiceFrame, payload, Lane::Unreliable);
			++g_tx_frames;
			g_last_tx = mgr().now_ms();
		}
		b.header.dwBytesRecorded = 0;
		if (waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header)) != MMSYSERR_NOERROR)
		{
			g_input_error = true;
			g_input_retry_at = mgr().now_ms() + kDeviceRetryMs;
			clear_capture_state();
			return;
		}
		g_capture_next = (g_capture_next + 1) % 3;
	}
}
void playback_frame()
{
	if (g_last_audio_at == 0 || mgr().now_ms() - g_last_audio_at > kStreamIdleMs)
	{
		close_output();
		return;
	}
	if (!open_output())
	{
		return;
	}
	for (OutputBuffer& b : g_output)
	{
		if (b.prepared && !(b.header.dwFlags & WHDR_DONE))
		{
			continue;
		}
		if (b.prepared)
		{
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
		}
		if (!g_mixer.mix(b.samples, mgr().now_ms()))
		{
			break;
		}
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		b.header.dwBufferLength = DWORD(sizeof(b.samples));
		MMRESULT result = waveOutPrepareHeader(g_output_device, &b.header, sizeof(b.header));
		if (result == MMSYSERR_NOERROR)
		{
			b.prepared = true;
			result = waveOutWrite(g_output_device, &b.header, sizeof(b.header));
		}
		if (result != MMSYSERR_NOERROR)
		{
			g_output_error = true;
			g_output_retry_at = mgr().now_ms() + kDeviceRetryMs;
			close_output();
			g_mixer.clear_audio();
			return;
		}
	}
}
const char* current_status()
{
	if (!g_enabled || !mgr().active() || !mode().actor_is_player())
	{
		return "off";
	}
	if (g_muted)
	{
		return "muted";
	}
	if (!world_up())
	{
		return "idle";
	}
	if (!net::live())
	{
		return "transport_error";
	}
	if (g_mode == 0 && !has_ptt_binding())
	{
		return "missing_key";
	}
	if (g_input_error ||
		(g_devices_known && (g_input_count == 0 || (g_input_index >= 0 && UINT(g_input_index) >= g_input_count))))
	{
		return "input_error";
	}
	if (g_output_error ||
		(g_devices_known && (g_output_count == 0 || (g_output_index >= 0 && UINT(g_output_index) >= g_output_count))))
	{
		return "output_error";
	}
	return is_local_speaking() ? "transmitting" : "idle";
}
void refresh_revision()
{
	const char* next = current_status();
	std::array<u16, kMaxPeerSlots + 1> active;
	active.fill(kNoId);
	size_t index = 0;
	if (is_local_speaking())
	{
		active[index++] = 0;
	}
	g_mixer.for_each_speaking(mgr().now_ms(),
							  [&](u16 local)
							  {
								  if (local != 0 && index < active.size() && is_speaking(local))
								  {
									  active[index++] = local;
								  }
							  });
	if (std::strcmp(next, g_status) != 0 || active != g_active_speakers)
	{
		++g_revision;
		g_status = next;
		g_active_speakers = active;
	}
}
} // namespace
void install_server(Session& s)
{
	s.on(Msg::VoiceFrame, &on_frame_from_player);
}
void install_client(Endpoint& e)
{
	e.on(Msg::VoiceAudio, &on_audio);
}
void register_console()
{
	CMD4(CCC_Integer, "coop_voice", &g_enabled, 0, 1);
	CMD4(CCC_Integer, "coop_voice_mute", &g_muted, 0, 1);
	CMD4(CCC_Integer, "coop_voice_volume", &g_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_mode", &g_mode, 0, 1);
	CMD4(CCC_Integer, "coop_voice_threshold", &g_threshold, 1, 10000);
	CMD4(CCC_Integer, "coop_voice_input", &g_input_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_output", &g_output_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_loopback", &g_self_loopback, 0, 1);
}
void frame()
{
	const u64 now = mgr().now_ms();
	if (g_enabled && mgr().active() && mode().actor_is_player() &&
		(!g_devices_known || now < g_devices_checked || now - g_devices_checked >= 1000))
	{
		g_input_count = waveInGetNumDevs();
		g_output_count = waveOutGetNumDevs();
		g_devices_checked = now;
		g_devices_known = true;
	}
	if (g_previous_mode != g_mode || g_previous_input != g_input_index)
	{
		clear_capture_state();
		g_input_retry_at = 0;
		g_input_error = false;
		g_previous_mode = g_mode;
		g_previous_input = g_input_index;
	}
	if (g_previous_output != g_output_index || g_previous_volume != g_volume || g_previous_loopback != g_self_loopback)
	{
		close_output();
		g_mixer.clear_audio();
		g_output_retry_at = 0;
		g_output_error = false;
		g_previous_output = g_output_index;
		g_previous_volume = g_volume;
		g_previous_loopback = g_self_loopback;
	}
	if (!g_enabled || !net::live() || !world_up() || !mode().actor_is_player())
	{
		clear_capture_state();
		close_output();
		g_mixer.clear_audio();
	}
	else
	{
		capture_frame();
		g_mixer.expire(mgr().now_ms());
		playback_frame();
	}
	refresh_revision();
}
bool is_local_speaking()
{
	return g_last_tx != 0 && mgr().now_ms() - g_last_tx < 100 &&
		   capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(), mode().actor_is_player(), focused(),
						   g_mode == 1, bound_key_down());
}
bool is_speaking(u16 local)
{
	if (local == 0)
	{
		return is_local_speaking();
	}
	if (!g_enabled || !world_up() || !net::live() || !mode().actor_is_player())
	{
		return false;
	}
	const PeerId peer = world::avatar_peer(local);
	return peer != kInvalidPeer && mode().where(peer) == Where::Here && g_mixer.speaking(local, mgr().now_ms());
}
// public API: the Lua binding reads status without depending on the internal capture state.
const char* status()
{
	return current_status();
}
u32 revision()
{
	return g_revision;
}
std::vector<u16> speakers()
{
	std::vector<u16> out;
	for (const u16 local : g_active_speakers)
	{
		if (local != kNoId)
		{
			out.push_back(local);
		}
	}
	return out;
}
void mute(u16 local, bool on)
{
	g_mixer.mute(local, on);
	close_output();
	refresh_revision();
}
bool muted(u16 local)
{
	return g_mixer.muted(local);
}
// public API: device enumeration keeps WinMM details out of the Lua binding.
u32 input_device_count()
{
	return waveInGetNumDevs();
}
// public API: device enumeration keeps WinMM details out of the Lua binding.
u32 output_device_count()
{
	return waveOutGetNumDevs();
}
bool input_device_name(u32 index, char* out, size_t capacity)
{
	if (!out || !capacity || index >= waveInGetNumDevs())
	{
		return false;
	}
	WAVEINCAPSW caps{};
	if (waveInGetDevCapsW(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
	{
		return false;
	}
	return WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, out, int(capacity), nullptr, nullptr) > 0;
}
bool output_device_name(u32 index, char* out, size_t capacity)
{
	if (!out || !capacity || index >= waveOutGetNumDevs())
	{
		return false;
	}
	WAVEOUTCAPSW caps{};
	if (waveOutGetDevCapsW(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
	{
		return false;
	}
	return WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, out, int(capacity), nullptr, nullptr) > 0;
}
void reset()
{
	clear_capture_state();
	close_output();
	g_mixer.reset();
	g_tx_sequence = 0;
	g_input_retry_at = g_output_retry_at = g_last_audio_at = 0;
	g_input_error = g_output_error = false;
	g_tx_frames = g_rx_frames = g_bad_frames = 0;
	g_status = "off";
	g_active_speakers.fill(kNoId);
	g_devices_known = false;
	++g_revision;
}
void print_status()
{
	::Msg("[coop]   voice: %s, input %d, output %d, tx %llu rx %llu malformed %llu", status(), g_input_index,
		  g_output_index, g_tx_frames, g_rx_frames, g_bad_frames);
}
} // namespace voice
} // namespace coop
