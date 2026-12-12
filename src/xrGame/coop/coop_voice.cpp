// Proximity voice uses one capture, validation and playback path for every player: the microphone, the listener (where a voice
// stands between the ears, the walls between, the room it is heard in, a radio's colour) and the stereo playback. The relay of a
// level is coop_voice_relay.cpp, the radio in the hands coop_voice_radio.cpp.
#include "stdafx.h"
#include "coop_voice.h"
#include "../../xrSound/coop/coop_sound_environment.h"
#include "coop_voice_denoise.h"
#include "coop_voice_parts.h"
#include "xrCoop/coop_voice_acoustic_rules.h"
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
#include <cstdlib>
#include <cstring>

namespace coop
{
namespace voice
{
namespace
{
constexpr u64 kDeviceRetryMs = 3000;
constexpr const char* kSection = "coop_voice";
int g_enabled = 1, g_muted = 0, g_volume = 100, g_mic_volume = 100, g_mode = 0, g_threshold = 650, g_trace = 0;
int g_input_index = -1, g_output_index = -1, g_self_loopback = 0, g_denoise = 0;
// The listener's choices: the walls muffle a voice (occlusion), the room it is heard in echoes (reverb), a radio's volume and its
// noise (percent); the speaker's calibration: the loudness of his normal speech, dB of full scale (coop_voice_rules.h Settings).
int g_occlusion = 1, g_reverb = 1, g_radio_volume = 100, g_radio_noise = 100, g_normal_db = -30;
constexpr u64 kAcousticSampleMs = 125; // the walls and the room are looked at this often
constexpr float kVoiceSendScale = 0.75f, kRadioSendScale = 0.65f; // how much of a voice and of a radio goes into the room
float g_mic_db = -100.f;
int g_open_input_index = -2, g_open_output_index = -2;
u64 g_input_retry_at = 0, g_output_retry_at = 0, g_last_tx = 0, g_last_audio_at = 0;
u64 g_tx_frames = 0, g_world_changes = 0, g_trace_next = 0, g_tx_traced = 0, g_trimmed_traced = 0;
u32 g_tx_sequence = 0, g_revision = 0;
Settings g_settings;
bool g_settings_loaded = false;
WorldWatch g_world;
Drops g_listen; // the listener's refusals (the relay's: coop_voice_relay.cpp)
Drops g_relay_traced, g_listen_traced; // the counts at the last trace
int g_previous_mode = 0, g_previous_input = -1, g_previous_output = -1, g_previous_volume = 100,
	g_previous_loopback = 0, g_previous_denoise = 0;
bool g_input_error = false, g_output_error = false;
bool g_denoising = false; // the open capture runs at 48 kHz through the noise suppressor
bool g_denoise_refused = false; // the suppressor or the 48 kHz capture failed once: the capture stays at kRate until it is asked again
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
Choices g_choices; // this listener's mute and volume of each speaker, by his peer
// The walls between this listener and each speaker, by his peer: sampled every kAcousticSampleMs, the change glides.
struct Walls
{
	float occlusion = 1.f, target = 1.f;
	u64 due = 0;
};
std::map<PeerId, Walls> g_walls;
voice_acoustic::EnvironmentGate g_room_gate;
voice_acoustic::Parameters g_room;
voice_acoustic::Processor g_room_echo;
u64 g_room_due = 0;
float g_room_send = 0.f;
bool g_keep_choices = false; // the next reset is of a world replaced inside the session (keep_choices_through_next_reset)
size_t g_capture_next = 0;
struct CaptureBuffer
{
	WAVEHDR header{};
	std::array<int16_t, kDenoiseCapture> samples{}; // kSamples of them at kRate, all at 48 kHz
	bool prepared = false;
};
struct OutputBuffer
{
	WAVEHDR header{};
	Stereo mix;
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
	denoise::close();
	g_denoising = false;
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
	g_denoising = g_denoise != 0 && !g_denoise_refused;
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = 1;
	format.nSamplesPerSec = g_denoising ? kDenoiseRate : kRate;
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
	if (g_denoising && (result != MMSYSERR_NOERROR || !denoise::open()))
	{
		if (result == MMSYSERR_NOERROR)
		{
			waveInClose(g_capture_device);
		}
		::Msg("! [coop] voice: the microphone at 48 kHz with noise suppression is not available (MMRESULT %u): it goes on at "
			  "%u Hz without it",
			  u32(result), kRate);
		g_denoise_refused = true;
		g_denoising = false;
		format.nSamplesPerSec = kRate;
		format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
		result = waveInOpen(&g_capture_device, input_device_id(), &format, 0, 0, CALLBACK_NULL);
	}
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
		b.header.dwBufferLength = DWORD((g_denoising ? kDenoiseCapture : kSamples) * sizeof(int16_t));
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
	format.nChannels = 2; // a voice stands between the ears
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

} // namespace
u32 map_stamp()
{
	return g_pGameLevel ? fnv1a32(Level().name().c_str()) : 0;
}
namespace
{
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
} // namespace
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
	return id != kNoId && players::reported_position(id, pos, age) && age <= g_settings.position_fresh_ms && _valid(pos);
}
const Settings& settings()
{
	return g_settings;
}
namespace
{
// How much of a voice comes through the level's geometry between the ears and the speaker's mouth (1: nothing between).
float walls_between(PeerId peer, const Fvector& ears, const Fvector& source, u64 now)
{
	Walls& w = g_walls[peer];
	if (!g_occlusion)
	{
		w = Walls();
		return 1.f;
	}
	if (now >= w.due && ::Sound && ::Sound->is_ready())
	{
		w.target = clampr(::Sound->get_occlusion_to(ears, source), 0.15f, 1.f);
		w.due = now + kAcousticSampleMs;
	}
	w.occlusion += (w.target - w.occlusion) * 0.3f;
	return w.occlusion;
}
// The room this listener stands in (the sound geometry's EAX environment at his ears): how much of each voice it echoes.
void sample_room(u64 now)
{
	if (now < g_room_due)
	{
		return;
	}
	g_room_due = now + kAcousticSampleMs;
	SoundEnvironmentSample env;
	const bool known = g_reverb && ::Sound && sound_environment_at(Device.vCameraPosition, env);
	const bool indoor = known && voice_acoustic::is_indoor_environment(env.environment);
	g_room_send = g_reverb ? g_room_gate.update(indoor, known, now) : 0.f;
	if (indoor)
	{
		// the environment holds gains already (SoundRender_Environment.cpp loads them from mB)
		const voice_acoustic::Parameters here = voice_acoustic::parameters(env.environment, env.room, env.reverb, env.decay_time,
																		   env.room_hf, env.decay_hf_ratio, env.density,
																		   env.diffusion, env.reflections,
																		   env.reflections_delay, env.reverb_delay);
		g_room = voice_acoustic::blend(g_room, here, g_room.wet > 0.f ? 0.2f : 1.f);
	}
}
Drop listen_frame(PeerId from, Reader& r)
{
	if (from != kHostPeer)
	{
		return Drop::NotFromHost;
	}
	if (!g_enabled || !net::live() || !world_up() || !mode().actor_is_player())
	{
		return Drop::Off;
	}
	Audio audio;
	if (!audio.read(r))
	{
		return Drop::Malformed;
	}
	const u16 local = join::to_local(audio.speaker);
	const bool self = local == 0;
	const bool by_air = (audio.paths & voice_radio::Acoustic) != 0;
	const PeerId peer = self ? mgr().self() : world::avatar_peer(local);
	// A walkie of another map speaks with a character that is no object here; his peer is still known to this world.
	if (peer == kInvalidPeer || (by_air && !self && !world::is_player_proxy(local)))
	{
		return Drop::UnknownSpeaker;
	}
	if (by_air && mode().where(peer) != Where::Here)
	{
		return Drop::SpeakerAway;
	}
	if (!self && g_choices.muted(peer))
	{
		return Drop::Muted;
	}
	Fvector listener;
	if (!local_actor_position(listener))
	{
		return Drop::NoListener;
	}
	const voice_radio::Radio mine = local_radio();
	const bool by_radio = (audio.paths & voice_radio::RadioPath) && mine.kind != voice_radio::Kind::None &&
						  mine.frequency == audio.frequency && mine.revision == audio.revision;
	if (!by_air && !by_radio)
	{
		return Drop::Detuned;
	}
	const u64 now = mgr().now_ms();
	const float volume = float(g_volume) / 100.f * float(g_choices.volume(peer)) / 100.f;
	Shape shape;
	float voice_gain = 0.f;
	if (by_air)
	{
		const Fvector source{audio.pos[0], audio.pos[1], audio.pos[2]};
		const Fvector ears = Device.vCameraPosition;
		const float distance = source.distance_to(ears);
		voice_gain = (audio.paths & voice_radio::Legacy) ? gain_at(audio.pos, &listener.x, 100, float(audio.reach))
														 : voice_radio::attenuation(distance, float(audio.reach));
		const voice_radio::LocalSpeaker place = voice_radio::local_speaker(source.x - ears.x, source.z - ears.z,
																		   Device.vCameraRight.x, Device.vCameraRight.z, distance);
		const float walls = self ? 1.f : walls_between(peer, ears, source, now);
		const float gain = voice_gain * volume * place.distance_gain * (0.35f + 0.65f * walls);
		shape.left = gain * place.left * 1.41421356f;
		shape.right = gain * place.right * 1.41421356f;
		shape.lowpass = 0.08f + 0.82f * walls; // the walls take the high voice first
		shape.send = gain * kVoiceSendScale * g_room_send;
	}
	if (by_radio)
	{
		shape.kind = audio.kind;
		shape.radio_quality = float(audio.quality) / 255.f;
		shape.radio_noise = float(g_radio_noise) / 100.f;
		shape.radio = voice_radio::radio_gain(shape.radio_quality, voice_gain) * volume * float(g_radio_volume) / 100.f;
		shape.radio_send = shape.radio * kRadioSendScale * g_room_send;
	}
	const Drop d = g_mixer.enqueue(audio, local, map_stamp(), now, shape, self, g_self_loopback != 0);
	if (d == Drop::None)
	{
		g_last_audio_at = now;
	}
	return d;
}
void on_audio(PeerId from, Reader& r)
{
	g_listen.add(listen_frame(from, r));
}
void clear_capture_state()
{
	close_capture();
	g_vad.reset();
	g_last_tx = 0;
}
// The voice of a world that is gone, or of no world: the capture, the queued audio and the order of every stream. The session's
// end (reset), each change of the world and each frame without a world or without voice come here, and nowhere else.
void clear_world()
{
	clear_capture_state();
	close_output();
	g_mixer.clear_audio();
	g_last_audio_at = 0;
	g_walls.clear();
	g_room_gate.clear();
	g_room = voice_acoustic::Parameters();
	g_room_echo.clear();
	g_room_due = 0;
	g_room_send = 0.f;
}
// configs\coop_voice.ltx, once per process.
void load_settings()
{
	if (g_settings_loaded)
	{
		return;
	}
	g_settings_loaded = true;
	string_path path;
	FS.update_path(path, "$game_config$", "coop_voice.ltx");
	if (!FS.exist(path))
	{
		::Msg("! [coop] configs\\coop_voice.ltx not found: voice settings are the defaults");
	}
	else
	{
		CInifile ini(path, TRUE, TRUE, FALSE);
		if (!ini.section_exist(kSection))
		{
			::Msg("! [coop] configs\\coop_voice.ltx has no [%s]: voice settings are the defaults", kSection);
		}
		else
		{
			for (const CInifile::Item& line : ini.r_section(kSection).Data)
			{
				const char* value = line.second.c_str();
				char* end = nullptr;
				const double number = value ? std::strtod(value, &end) : 0.0;
				if (!value || end == value || !g_settings.set(line.first.c_str(), number))
				{
					::Msg("! [coop] configs\\coop_voice.ltx: [%s] %s = %s is unknown or out of bounds: the default stays", kSection,
						  line.first.c_str(), value ? value : "");
				}
			}
		}
	}
	g_mixer.configure(g_settings.prebuffer_frames, g_settings.prebuffer_wait_ms);
}
void capture_frame()
{
	const bool talk = radio_key_down();
	const bool allowed = capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(),
										 mode().actor_is_player(), focused(), g_mode == 1, bound_key_down() || talk);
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
		Pcm pcm;
		const bool whole = b.header.dwBytesRecorded == b.header.dwBufferLength;
		if (whole && !(g_denoising && denoise::run(b.samples.data(), pcm)))
		{
			std::copy_n(b.samples.begin(), kSamples, pcm.begin());
		}
		if (whole)
		{
			apply_gain(pcm, g_mic_volume, g_settings.capture_gain);
			// His normal speech is brought to the file's normal, so the relay's reach by loudness is the same for every microphone.
			apply_gain(pcm, 100, u32(std::lround(100.f * std::pow(10.f, (g_settings.speech_normal_db - float(g_normal_db)) / 20.f))));
			double sum = 0.0;
			for (const int16_t v : pcm)
			{
				sum += double(v) * double(v);
			}
			const double rms = std::sqrt(sum / double(kSamples));
			g_mic_db = rms > 0.0 ? float(20.0 * std::log10(rms / 32768.0)) : -100.f;
		}
		if (whole && (g_mode == 0 || talk || g_vad.accepts(pcm, mgr().now_ms(), g_threshold)))
		{
			Frame frame;
			frame.map = map_stamp();
			frame.sequence = ++g_tx_sequence;
			frame.talk = talk ? 1 : 0;
			for (size_t i = 0; i < kSamples; ++i)
			{
				frame.audio[i] = encode_mulaw(pcm[i]);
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
	const u64 now = mgr().now_ms();
	const bool echo = g_room_echo.has_tail();
	if ((g_last_audio_at == 0 || now - g_last_audio_at > kStreamIdleMs) && !echo)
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
		const bool voices = g_mixer.mix(b.mix, now);
		if (!voices && !g_room_echo.has_tail())
		{
			break;
		}
		if (g_reverb)
		{
			std::array<int32_t, kSamples * 2> wet{};
			g_room_echo.process(b.mix.send.data(), wet.data(), kSamples, g_room);
			for (size_t i = 0; i < wet.size(); ++i)
			{
				b.mix.pcm[i] = int16_t(std::clamp(int32_t(b.mix.pcm[i]) + wet[i], -32768, 32767));
			}
		}
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.mix.pcm.data());
		b.header.dwBufferLength = DWORD(sizeof(b.mix.pcm));
		MMRESULT result = waveOutPrepareHeader(g_output_device, &b.header, sizeof(b.header));
		if (result == MMSYSERR_NOERROR)
		{
			b.prepared = true;
			result = waveOutWrite(g_output_device, &b.header, sizeof(b.header));
		}
		if (result != MMSYSERR_NOERROR)
		{
			g_output_error = true;
			g_output_retry_at = now + kDeviceRetryMs;
			close_output();
			g_mixer.clear_audio();
			g_room_echo.clear();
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
void trace(u64 now)
{
	if (!g_trace || now < g_trace_next)
	{
		return;
	}
	g_trace_next = now + g_settings.trace_interval_ms;
	const Drops relay_new = relay_drops().since(g_relay_traced), listen_new = g_listen.since(g_listen_traced);
	char relay[320], listen[320];
	relay_new.describe(relay, sizeof(relay));
	listen_new.describe(listen, sizeof(listen));
	::Msg("[coop] voice trace: %s, tx %llu; relayed %llu, refused%s; heard %llu, refused%s; trimmed %llu samples; "
		  "world %u/%u (%llu changes); microphone %s, playback %s",
		  current_status(), g_tx_frames - g_tx_traced, relay_new.passed(), relay_new.refused() ? relay : " 0",
		  listen_new.passed(), listen_new.refused() ? listen : " 0", g_mixer.trimmed() - g_trimmed_traced,
		  mgr().session().world_epoch(), join::world_generation(), g_world_changes, g_capture_device ? "open" : "closed",
		  g_output_device ? "open" : "closed");
	g_relay_traced = relay_drops();
	g_listen_traced = g_listen;
	g_tx_traced = g_tx_frames;
	g_trimmed_traced = g_mixer.trimmed();
}
} // namespace
void install_server(Session& s)
{
	s.on(Msg::VoiceFrame, &relay_on_frame);
	s.on(Msg::VoiceRadioState, &relay_on_radio_state);
}
void install_client(Endpoint& e)
{
	e.on(Msg::VoiceAudio, &on_audio);
	e.on(Msg::VoiceRadioSync, &radio_on_sync);
	e.on(Msg::VoiceRadioDown, &relay_on_radio_down); // a map server, a client of its world server
}
void register_console()
{
	CMD4(CCC_Integer, "coop_voice", &g_enabled, 0, 1);
	CMD4(CCC_Integer, "coop_voice_mute", &g_muted, 0, 1);
	CMD4(CCC_Integer, "coop_voice_volume", &g_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_mic_volume", &g_mic_volume, 0, 200);
	CMD4(CCC_Integer, "coop_voice_mode", &g_mode, 0, 1);
	CMD4(CCC_Integer, "coop_voice_threshold", &g_threshold, 1, 10000);
	CMD4(CCC_Integer, "coop_voice_input", &g_input_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_output", &g_output_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_loopback", &g_self_loopback, 0, 1);
	CMD4(CCC_Integer, "coop_voice_trace", &g_trace, 0, 1);
	CMD4(CCC_Integer, "coop_voice_rnnoise", &g_denoise, 0, 1);
	CMD4(CCC_Integer, "coop_voice_occlusion", &g_occlusion, 0, 1);
	CMD4(CCC_Integer, "coop_voice_reverb", &g_reverb, 0, 1);
	CMD4(CCC_Integer, "coop_voice_radio_volume", &g_radio_volume, 0, 200);
	CMD4(CCC_Integer, "coop_voice_radio_noise", &g_radio_noise, 0, 100);
	CMD4(CCC_Integer, "coop_voice_normal_db", &g_normal_db, -55, -5);
}
void frame()
{
	load_settings();
	const u64 now = mgr().now_ms();
	// The frames of the game skip the window a level is built in, so the world is watched, not the window: a level change, a
	// load or a rejoin since the last frame is seen here whether or not a frame ran without a level.
	if (g_world.changed(mgr().session().world_epoch(), join::world_generation()))
	{
		++g_world_changes;
		clear_world();
		relay_forget_world();
		::Msg("[coop] voice: a new world (epoch %u, generation %u): microphone, playback and the order of every stream start "
			  "again",
			  mgr().session().world_epoch(), join::world_generation());
	}
	if (g_enabled && mgr().active() && mode().actor_is_player() &&
		(!g_devices_known || now < g_devices_checked || now - g_devices_checked >= 1000))
	{
		g_input_count = waveInGetNumDevs();
		g_output_count = waveOutGetNumDevs();
		g_devices_checked = now;
		g_devices_known = true;
	}
	if (g_previous_mode != g_mode || g_previous_input != g_input_index || g_previous_denoise != g_denoise)
	{
		clear_capture_state();
		g_input_retry_at = 0;
		g_input_error = false;
		g_denoise_refused = false; // a choice of the player or another microphone: the suppressor is tried again
		g_previous_mode = g_mode;
		g_previous_input = g_input_index;
		g_previous_denoise = g_denoise;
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
		clear_world();
	}
	else
	{
		sample_room(now);
		capture_frame();
		g_mixer.expire(now);
		playback_frame();
	}
	relay_frame(now);
	radio_frame(now);
	refresh_revision();
	trace(now);
}
bool is_local_speaking()
{
	return g_last_tx != 0 && mgr().now_ms() - g_last_tx < 100 &&
		   capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(), mode().actor_is_player(), focused(),
						   g_mode == 1, bound_key_down() || radio_key_down());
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
bool mute(u16 local, bool on)
{
	const PeerId peer = local == 0 ? kInvalidPeer : world::avatar_peer(local);
	if (!g_choices.mute(peer, on))
	{
		return false;
	}
	if (on)
	{
		g_mixer.forget(local);
	}
	refresh_revision();
	return true;
}
bool muted(u16 local)
{
	return local != 0 && g_choices.muted(world::avatar_peer(local));
}
bool set_player_volume(PeerId peer, u32 percent)
{
	return peer != mgr().self() && g_choices.set_volume(peer, percent);
}
u32 player_volume(PeerId peer)
{
	return g_choices.volume(peer);
}
void keep_choices_through_next_reset()
{
	g_keep_choices = true;
}
void on_peer_left(PeerId peer)
{
	g_choices.forget(peer);
	g_walls.erase(peer);
	relay_peer_left(peer);
}
float microphone_db()
{
	return g_mic_db;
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
	clear_world();
	g_mixer.reset();
	// The choices of a listener are of the session's peers: a world replaced inside the session keeps them, any other reset is
	// the session's end.
	if (!g_keep_choices)
	{
		g_choices.clear();
	}
	g_keep_choices = false;
	g_world.clear();
	g_tx_sequence = 0;
	g_input_retry_at = g_output_retry_at = 0;
	g_input_error = g_output_error = false;
	g_tx_frames = g_world_changes = g_trace_next = g_tx_traced = g_trimmed_traced = 0;
	relay_reset();
	radio_reset();
	g_mic_db = -100.f;
	g_listen.clear();
	g_relay_traced.clear();
	g_listen_traced.clear();
	g_status = "off";
	g_active_speakers.fill(kNoId);
	g_devices_known = false;
	++g_revision;
}
void print_status()
{
	char relay[320], listen[320], radios[512];
	const Drops& relayed = relay_drops();
	relayed.describe(relay, sizeof(relay));
	g_listen.describe(listen, sizeof(listen));
	relay_status(radios, sizeof(radios));
	::Msg("[coop]   voice: %s, input %d, output %d, tx %llu; relayed %llu, refused%s; heard %llu, refused%s; trimmed %llu "
		  "samples; %llu world changes; %u speakers with a mute or a volume of their own; noise suppression %s; %s",
		  status(), g_input_index, g_output_index, g_tx_frames, relayed.passed(), relayed.refused() ? relay : " 0",
		  g_listen.passed(), g_listen.refused() ? listen : " 0", g_mixer.trimmed(), g_world_changes, u32(g_choices.size()),
		  g_denoising ? "on" : (g_denoise ? "refused" : "off"), radios);
}
} // namespace voice
} // namespace coop
