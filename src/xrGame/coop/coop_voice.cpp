// RayLink — first local-voice slice: push-to-talk, μ-law frames, host range filtering.
#include "stdafx.h"
#include "coop_voice.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_players.h"
#include "coop_net.h"
#include "coop_world.h"
#include "xrCoop/coop_mode.h"

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/xr_input.h"
#include "Level.h"
#include "Actor.h"
#include "MainMenu.h"
#include "xr_level_controller.h"

#include <mmsystem.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>

namespace coop
{
namespace voice
{
namespace
{
constexpr u32 kRate = 16000;
constexpr u32 kSamples = 320; // 20 ms mono
constexpr size_t kMuLawBytes = kSamples;
constexpr size_t kRelayedPayloadBytes = 4 + 3 * sizeof(float) + kMuLawBytes;
constexpr float kRadius = 28.f;
constexpr u64 kPositionFreshMs = 500;
constexpr size_t kMaxQueuedSamples = kSamples * 8; // 160 ms per speaker
constexpr u64 kOutputIdleMs = 1500;
constexpr u64 kDeviceRetryMs = 3000;
// The party panel refreshes at 2 Hz; keep the remote mic marker alive long enough to cross one refresh.
constexpr u64 kSpeakingHoldMs = 1000;
// VAD hangover: word endings are not clipped. The cap is a safety net for a noisy microphone whose level never
// falls below the threshold: without it the channel would stay "open" for the whole session.
constexpr u64 kVadHangoverMs = 300;
constexpr u64 kVadMaxMs = 30000;
constexpr u16 kNoAvatar = 0xffff;

int g_enabled = 1;
int g_ptt_key = DIK_V;
int g_volume = 100;
int g_mode = 0; // 0: push to talk, 1: voice activation
int g_last_mode = 0;
int g_threshold = 650;
int g_input_index = -1; // -1: Windows default, otherwise WinMM device index
int g_output_index = -1;
int g_self_loopback = 0;
u64 g_vad_speech_until = 0;
u64 g_vad_started = 0;
bool g_vad_blocked = false; // after the VAD cap: wait for a real pause before the next phrase
u16 g_tx_sequence = 0;
u64 g_rx_frames = 0;
u64 g_tx_frames = 0;
u64 g_range_drops = 0;
u64 g_bad_frames = 0;
u64 g_last_audio_at = 0;
u64 g_input_retry_at = 0;
u64 g_output_retry_at = 0;

struct CaptureBuffer
{
	WAVEHDR header{};
	std::array<int16_t, kSamples> samples{};
	bool prepared = false;
};

struct OutputBuffer
{
	WAVEHDR header{};
	std::array<int16_t, kSamples> samples{};
	bool prepared = false;
};

HWAVEIN g_capture_device = nullptr;
int g_open_input_index = -2;
CaptureBuffer g_capture[3];
HWAVEOUT g_output_device = nullptr;
int g_open_output_index = -2;
OutputBuffer g_output[4];
std::map<u16, std::deque<int16_t>> g_audio_by_avatar;
std::map<u16, u16> g_last_sequence;
std::map<u16, u64> g_speaking_until;

UINT input_device_id() { return g_input_index < 0 ? WAVE_MAPPER : UINT(g_input_index); }
UINT output_device_id() { return g_output_index < 0 ? WAVE_MAPPER : UINT(g_output_index); }

// The key bound to "Co-op: voice transmission" (engine action custom25) wins over the console value: the binding
// exists from the first frame, so PTT works even if the Lua options page has not synced coop_voice_key yet.
int effective_ptt_key()
{
	const int bound = get_action_dik(kCUSTOM25, -1);
	return bound > 0 ? bound : g_ptt_key;
}

u8 encode_mulaw(int16_t sample)
{
	int value = sample;
	const int sign = value < 0 ? 0x80 : 0;
	if (value < 0)
		value = -value;
	value = _min(value, 32635) + 0x84;
	int exponent = 7;
	for (int mask = 0x4000; exponent > 0 && !(value & mask); mask >>= 1)
		--exponent;
	const int mantissa = (value >> (exponent + 3)) & 0x0f;
	return u8(~(sign | (exponent << 4) | mantissa));
}

int16_t decode_mulaw(u8 value)
{
	value = u8(~value);
	int sample = ((int(value) & 0x0f) << 3) + 0x84;
	sample <<= (int(value) & 0x70) >> 4;
	sample -= 0x84;
	return int16_t((value & 0x80) ? -sample : sample);
}

void close_capture()
{
	if (!g_capture_device)
		return;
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
		return true;
	const u64 now = mgr().now_ms();
	if (now < g_input_retry_at)
		return false;
	if (g_capture_device) close_capture();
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
		return false;
	}
	MMRESULT result = waveInOpen(&g_capture_device, input_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR)
	{
		g_capture_device = nullptr;
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open microphone device %d (MMRESULT %u)", g_input_index, unsigned(result));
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
			::Msg("! [coop] voice: cannot prepare microphone buffer (MMRESULT %u)", unsigned(result));
			close_capture();
			return false;
		}
		b.prepared = true;
		result = waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot queue microphone buffer (MMRESULT %u)", unsigned(result));
			close_capture();
			return false;
		}
	}
	result = waveInStart(g_capture_device);
	if (result != MMSYSERR_NOERROR)
	{
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot start microphone capture (MMRESULT %u)", unsigned(result));
		close_capture();
		return false;
	}
	g_input_retry_at = 0;
	return true;
}

void close_output()
{
	if (!g_output_device)
		return;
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
		return true;
	const u64 now = mgr().now_ms();
	if (now < g_output_retry_at)
		return false;
	if (g_output_device) close_output();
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
		return false;
	}
	const MMRESULT result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR)
	{
		g_output_device = nullptr;
		g_output_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open playback device %d (MMRESULT %u)", g_output_index, unsigned(result));
		return false;
	}
	g_open_output_index = g_output_index;
	return true;
}

bool local_actor_position(Fvector& pos)
{
	if (!g_pGameLevel || !mode().actor_is_player())
		return false;
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor)
		return false;
	pos = actor->Position();
	return true;
}

bool position_of_peer(PeerId peer, u16 avatar, Fvector& pos)
{
	if (peer == kHostPeer && mode().actor_is_player())
		return local_actor_position(pos);
	u64 age = 0;
	return avatar != kNoAvatar && players::reported_position(avatar, pos, age) && age <= kPositionFreshMs;
}

float distance_squared(const Fvector& a, const Fvector& b)
{
	const float x = a.x - b.x;
	const float y = a.y - b.y;
	const float z = a.z - b.z;
	return x * x + y * y + z * z;
}

// A client sends only its sequence and audio. The authority assigns identity and position, then sends only to peers nearby.
void host_on_frame(PeerId from, Reader& r)
{
	if (!g_enabled || (!mode().decides_world() && !mode().leads_level()) || !world_up())
		return;
	const u16 sequence = r.u16();
	std::array<u8, kMuLawBytes> encoded{};
	if (!r.bytes(encoded.data(), encoded.size()) || !r.ok() || r.remaining() != 0)
	{
		++g_bad_frames;
		return;
	}
	const u16 speaker = from == kHostPeer && mode().actor_is_player() ? u16(0) : join::proxy_of_peer(from);
	if (speaker == kNoAvatar)
		return;
	Fvector source;
	if (!position_of_peer(from, speaker, source))
		return;
	const float max_dist2 = kRadius * kRadius;
	for (const PeerInfo& receiver : mgr().session().players())
	{
		// The host player is carried by the LocalLink, not by Session::players() on every mode/session.
		// Relay his copy explicitly below so the checkbox works for the host as well as remote clients.
		if (receiver.id == kHostPeer && mode().actor_is_player())
			continue;
		if (!receiver.plays || receiver.state != PeerState::Joined || mode().where(receiver.id) != Where::Here)
			continue;
		const u16 avatar = receiver.id == kHostPeer && mode().actor_is_player() ? u16(0) : join::proxy_of_peer(receiver.id);
		Fvector listener;
		if (!position_of_peer(receiver.id, avatar, listener) || distance_squared(source, listener) > max_dist2)
		{
			++g_range_drops;
			continue;
		}
		Writer out(kRelayedPayloadBytes);
		out.u16(speaker);
		out.u16(sequence);
		const float xyz[3] = {source.x, source.y, source.z};
		out.vec3(xyz);
		out.bytes(encoded.data(), encoded.size());
		net::host_send(receiver.id, Msg::VoiceFrame, out, Lane::Unreliable);
	}
	// In host-play, the speaking host is a client of the same process. Its uplink traverses the LocalLink into
	// host_on_frame, but the LocalLink is not guaranteed to appear in Session::players(). Send the normal relayed
	// packet back across that link, so playback still uses client_on_frame + the regular output queue.
	if (mode().actor_is_player() && mgr().session().local() && from == kHostPeer)
	{
		Writer out(kRelayedPayloadBytes);
		out.u16(speaker);
		out.u16(sequence);
		const float xyz[3] = {source.x, source.y, source.z};
		out.vec3(xyz);
		out.bytes(encoded.data(), encoded.size());
		net::host_send(kHostPeer, Msg::VoiceFrame, out, Lane::Unreliable);
	}
}

void client_on_frame(PeerId, Reader& r)
{
	if (!g_enabled)
		return;
	const u16 speaker = r.u16();
	const u16 sequence = r.u16();
	float xyz[3]{};
	r.vec3(xyz);
	std::array<u8, kMuLawBytes> encoded{};
	if (!r.bytes(encoded.data(), encoded.size()) || !r.ok() || r.remaining() != 0 || !std::isfinite(xyz[0]) ||
	    !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]))
	{
		++g_bad_frames;
		return;
	}
	const u16 local = join::to_local(speaker);
	const u16 own = mode().decides_world() ? u16(0) : join::my_proxy();
	const bool self_echo = speaker == own;
	if ((local == 0 && !self_echo) || local == kNoAvatar || (!world::is_player_proxy(local) && local != 0) ||
	    (self_echo && !g_self_loopback))
		return;
	Fvector listener;
	if (!local_actor_position(listener))
		return;
	Fvector source;
	source.set(xyz[0], xyz[1], xyz[2]);
	const float dist2 = distance_squared(source, listener);
	if (dist2 > kRadius * kRadius)
		return; // secondary client-side cull; host is authoritative
	auto it = g_last_sequence.find(speaker);
	if (it != g_last_sequence.end() && s16(sequence - it->second) <= 0)
		return;
	g_last_sequence[speaker] = sequence;
	g_speaking_until[local] = mgr().now_ms() + kSpeakingHoldMs;
	const float dist = std::sqrt(dist2);
	const float gain = (float(g_volume) / 100.f) * _max(0.f, 1.f - dist / kRadius);
	std::deque<int16_t>& queue = g_audio_by_avatar[speaker];
	for (u8 byte : encoded)
	{
		const int16_t pcm = decode_mulaw(byte);
		queue.push_back(int16_t(float(pcm) * gain));
	}
	while (queue.size() > kMaxQueuedSamples)
		queue.pop_front();
	++g_rx_frames;
	g_last_audio_at = mgr().now_ms();
}

bool send_frame(const int16_t* samples)
{
	uint64_t energy = 0;
	for (u32 i = 0; i < kSamples; ++i)
		energy += uint64_t(samples[i] < 0 ? -int(samples[i]) : samples[i]);
	const u64 now = mgr().now_ms();
	const u64 level = energy / kSamples;
	// Hysteresis: start at the configured threshold, keep the channel open at 60 % of it. A noisy microphone
	// that never drops below the threshold is cut by kVadMaxMs and stays closed until it hears a real pause.
	if (g_mode == 1)
	{
		const u64 start_threshold = u64(_max(0, g_threshold));
		const u64 stop_threshold = start_threshold * 6 / 10;
		if (g_vad_blocked)
		{
			if (level >= stop_threshold)
				return true; // still the same noise: do not reopen the channel
			g_vad_blocked = false; // a pause: the next phrase may start
		}
		const bool speaking = now <= g_vad_speech_until;
		if (!speaking && now > g_vad_speech_until + kVadHangoverMs)
			g_vad_started = 0; // a real pause: the next phrase gets its own 30 s
		if (level >= (speaking ? stop_threshold : start_threshold))
		{
			if (!speaking)
				g_vad_started = now;
			g_vad_speech_until = now + kVadHangoverMs;
		}
		if (g_vad_started != 0 && now - g_vad_started >= kVadMaxMs)
		{
			g_vad_speech_until = 0;
			g_vad_started = 0;
			g_vad_blocked = true;
			::Msg("[coop] voice: VAD held the channel for %llu ms, closed it until the microphone level drops", kVadMaxMs);
			return true;
		}
	}
	if ((g_mode == 1 && now > g_vad_speech_until) || (g_mode == 0 && level < 120))
		return true;
	std::array<u8, kMuLawBytes> encoded{};
	for (u32 i = 0; i < kSamples; ++i)
		encoded[i] = encode_mulaw(samples[i]);
	if (!net::live() || !world_up() || !mode().actor_is_player())
		return false;
	Writer payload(4 + kSamples);
	payload.u16(++g_tx_sequence);
	payload.bytes(encoded.data(), encoded.size());
	net::client_send(Msg::VoiceFrame, payload, Lane::Unreliable);
	const u16 local_avatar = mode().decides_world() ? u16(0) : join::my_proxy();
	if (local_avatar != kNoAvatar)
		g_speaking_until[local_avatar] = now + kSpeakingHoldMs;
	++g_tx_frames;
	return true;
}

void capture_frame()
{
	const bool in_world = net::live() && world_up() && mode().actor_is_player();
	const bool focused = pInput && !(Console && Console->bVisible) && !(MainMenu() && MainMenu()->IsActive());
	const int ptt_key = effective_ptt_key();
	const bool key_down = pInput && ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
	// Switching the mode must not carry the other mode's state over: a VAD cap left blocked would silence the first
	// phrase in PTT, and a PTT release would clear a VAD hangover.
	if (g_mode != g_last_mode)
	{
		g_last_mode = g_mode;
		g_vad_speech_until = 0;
		g_vad_started = 0;
		g_vad_blocked = false;
	}
	// PTT is hold-to-talk: the key state is read every frame. Switching from VAD to PTT must not leave the old
	// hangover (or the cap) holding the channel open.
	if (g_mode == 0 && !key_down)
	{
		g_vad_speech_until = 0;
		g_vad_started = 0;
		g_vad_blocked = false;
	}
	const bool talk = g_enabled && focused && in_world && (g_mode == 1 || key_down);
	if (!talk)
	{
		const u16 local_avatar = mode().decides_world() ? u16(0) : join::my_proxy();
		if (local_avatar != kNoAvatar)
			g_speaking_until.erase(local_avatar);
		close_capture();
		return;
	}
	if (!open_capture())
		return;
	for (CaptureBuffer& b : g_capture)
	{
		if (!(b.header.dwFlags & WHDR_DONE))
			continue;
		if (b.header.dwBytesRecorded == sizeof(b.samples))
			send_frame(b.samples.data());
		b.header.dwBytesRecorded = 0;
		if (waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header)) != MMSYSERR_NOERROR)
		{
			close_capture();
			return;
		}
	}
}

void playback_frame()
{
	if (g_audio_by_avatar.empty())
		return;
	bool has_audio = false;
	for (const auto& entry : g_audio_by_avatar)
		has_audio = has_audio || !entry.second.empty();
	if (!has_audio)
		return;
	if (!open_output())
		return;
	for (OutputBuffer& b : g_output)
	{
		if (b.prepared && !(b.header.dwFlags & WHDR_DONE))
			continue;
		if (b.prepared)
		{
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
		}
		std::array<int32_t, kSamples> mix{};
		bool any = false;
		for (auto& entry : g_audio_by_avatar)
		{
			std::deque<int16_t>& queue = entry.second;
			for (u32 i = 0; i < kSamples && !queue.empty(); ++i)
			{
				mix[i] += queue.front();
				queue.pop_front();
				any = true;
			}
		}
		if (!any)
			break;
		for (u32 i = 0; i < kSamples; ++i)
			b.samples[i] = int16_t(clampr(mix[i], -32768, 32767));
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		b.header.dwBufferLength = DWORD(sizeof(b.samples));
		MMRESULT result = waveOutPrepareHeader(g_output_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			g_output_retry_at = mgr().now_ms() + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot prepare playback buffer (MMRESULT %u)", unsigned(result));
			close_output();
			return;
		}
		b.prepared = true;
		result = waveOutWrite(g_output_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
			g_output_retry_at = mgr().now_ms() + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot play audio buffer (MMRESULT %u)", unsigned(result));
			close_output();
			return;
		}
	}
}

void list_devices()
{
	::Msg("[coop] voice input devices (%u):", waveInGetNumDevs());
	::Msg("  -1: Windows default%s", g_input_index < 0 ? " (selected)" : "");
	if (waveInGetNumDevs() == 0) ::Msg("  no enumerated microphone devices");
	for (UINT i = 0; i < waveInGetNumDevs(); ++i)
	{
		WAVEINCAPS caps{};
		if (waveInGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			::Msg("  %u: %s%s", i, caps.szPname, int(i) == g_input_index ? " (selected)" : "");
	}
	::Msg("[coop] voice output devices (%u):", waveOutGetNumDevs());
	::Msg("  -1: Windows default%s", g_output_index < 0 ? " (selected)" : "");
	if (waveOutGetNumDevs() == 0) ::Msg("  no enumerated playback devices");
	for (UINT i = 0; i < waveOutGetNumDevs(); ++i)
	{
		WAVEOUTCAPS caps{};
		if (waveOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
			::Msg("  %u: %s%s", i, caps.szPname, int(i) == g_output_index ? " (selected)" : "");
	}
}

u16 local_avatar_id()
{
	return mode().decides_world() ? u16(0) : join::my_proxy();
}

bool local_transmit_active()
{
	if (!g_enabled)
		return false;
	if (!pInput || (Console && Console->bVisible) || (MainMenu() && MainMenu()->IsActive()))
		return false;
	if (g_mode == 1)
		return !g_vad_blocked && mgr().now_ms() <= g_vad_speech_until;
	const int ptt_key = effective_ptt_key();
	return ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
}

class CCC_VoiceDevices : public IConsole_Command
{
public:
	CCC_VoiceDevices(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { list_devices(); }
	void Info(TInfo& info) override { xr_strcpy(info, "list microphone and playback device indexes for coop_voice_input/output"); }
};
} // namespace

void install_server(Session& session) { session.on(Msg::VoiceFrame, &host_on_frame); }
void install_client(Endpoint& endpoint) { endpoint.on(Msg::VoiceFrame, &client_on_frame); }

void register_console()
{
	CMD4(CCC_Integer, "coop_voice", &g_enabled, 0, 1);
	CMD4(CCC_Integer, "coop_voice_key", &g_ptt_key, 1, 255);
	CMD4(CCC_Integer, "coop_voice_volume", &g_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_mode", &g_mode, 0, 1);
	CMD4(CCC_Integer, "coop_voice_threshold", &g_threshold, 0, 10000);
	CMD4(CCC_Integer, "coop_voice_input", &g_input_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_output", &g_output_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_loopback", &g_self_loopback, 0, 1);
	// Keep the old saved console variable as an alias; the options page now uses coop_voice_loopback.
	CMD4(CCC_Integer, "coop_voice_test", &g_self_loopback, 0, 1);
	static CCC_VoiceDevices devices("coop_voice_devices");
	Console->AddCommand(&devices);
}

void frame()
{
	if (!net::live() || !world_up())
	{
		close_capture();
		g_audio_by_avatar.clear();
		g_last_sequence.clear();
		close_output();
		return;
	}
	capture_frame();
	playback_frame();
	if (g_output_device && mgr().now_ms() - g_last_audio_at > kOutputIdleMs)
		close_output();
}

bool is_speaking(u16 avatar)
{
	if (avatar == local_avatar_id() && local_transmit_active())
		return true;
	const auto it = g_speaking_until.find(avatar);
	return it != g_speaking_until.end() && it->second >= mgr().now_ms();
}

bool is_local_speaking()
{
	// This is the live local HUD state: clear it as soon as PTT is released. Remote rows use the buffered hold above.
	return local_transmit_active();
}

u32 input_device_count() { return waveInGetNumDevs(); }
u32 output_device_count() { return waveOutGetNumDevs(); }

bool input_device_name(u32 index, char* out, size_t capacity)
{
	if (!out || capacity == 0 || index >= waveInGetNumDevs()) return false;
	WAVEINCAPS caps{};
	if (waveInGetDevCaps(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR) return false;
	xr_strcpy(out, capacity, caps.szPname);
	return true;
}

bool output_device_name(u32 index, char* out, size_t capacity)
{
	if (!out || capacity == 0 || index >= waveOutGetNumDevs()) return false;
	WAVEOUTCAPS caps{};
	if (waveOutGetDevCaps(index, &caps, sizeof(caps)) != MMSYSERR_NOERROR) return false;
	xr_strcpy(out, capacity, caps.szPname);
	return true;
}

void reset()
{
	close_capture();
	close_output();
	g_audio_by_avatar.clear();
	g_last_sequence.clear();
	g_tx_sequence = 0;
	g_rx_frames = g_tx_frames = g_range_drops = g_bad_frames = 0;
	g_last_audio_at = 0;
	g_input_retry_at = g_output_retry_at = 0;
	g_last_mode = g_mode;
	g_vad_speech_until = 0;
	g_vad_started = 0;
	g_vad_blocked = false;
	g_speaking_until.clear();
}

void print_status()
{
	const int ptt_key = effective_ptt_key();
	const bool key_down = pInput && ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
	::Msg("[coop]   voice: %s, mode %s, PTT key %d (%s), indicator %s, self loopback %s%s, tx %llu frames, rx %llu frames, nearby drops %llu, malformed %llu",
	    g_enabled ? "enabled" : "disabled", g_mode == 1 ? "VAD" : "PTT", ptt_key, key_down ? "down" : "up",
	    local_transmit_active() ? "on" : "off", g_self_loopback ? "on" : "off", g_vad_blocked ? " (VAD blocked)" : "",
	    g_tx_frames, g_rx_frames, g_range_drops, g_bad_frames);
}
} // namespace voice
} // namespace coop
