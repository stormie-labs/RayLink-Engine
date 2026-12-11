// RayLink — proximity voice: push-to-talk, μ-law frames, host range filtering.
#include "stdafx.h"
#include "coop_voice.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_players.h"
#include "coop_net.h"
#include "coop_sync.h"
#include "coop_world.h"
#include "xrCoop/coop_mode.h"
#include "xrCoop/coop_voice_jitter.h"
#include "xrCoop/coop_voice_lifecycle.h"
#include "xrCoop/coop_voice_position.h"
#include "xrCoop/coop_voice_reverb.h"

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/xr_input.h"
#include "../../xrSound/SoundRender_Core.h"
#include "Level.h"
#include "Actor.h"
#include "CustomZone.h"
#include "CustomDevice.h"
#include "inventory_item.h"
#include "xrServer_Objects_ALife_Items.h"
#include "player_hud.h"
#include "../../xrEngine/CameraBase.h"
#include "../../xrEngine/GameMtlLib.h"
#include "MainMenu.h"
#include "xr_level_controller.h"
#include "../../3rd party/rnnoise/include/rnnoise.h"

#include <mmsystem.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <utility>

namespace coop
{
namespace voice
{
namespace rf = voice_radio;
namespace
{
constexpr u32 kRate = rf::kSampleRate;
constexpr u32 kSamples = rf::kFrameSamples;
constexpr u32 kRnnoiseRate = 48000;
constexpr u32 kRnnoiseFrameSamples = 480;
constexpr u32 kNoiseCaptureSamples = kRnnoiseFrameSamples * 2;
constexpr int kVoiceGlobalGain = 2;
static_assert(kNoiseCaptureSamples == kSamples * 3, "RNNoise capture must downsample to one wire frame");
constexpr u32 kOutputChannels = 2;
constexpr size_t kMuLawBytes = kSamples;
constexpr u64 kAcousticSampleMs = 125;
constexpr u64 kOutdoorSampleMs = 750;
constexpr float kOutdoorResampleDistance = 1.25f;
constexpr float kMouthHeight = 1.55f;
constexpr float kVoiceWetSendScale = 0.72f;
constexpr float kRadioWetSendScale = 0.52f;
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

int g_enabled = 1;
int g_ptt_key = DIK_V;
int g_volume = 100;
int g_mic_volume = 100;
int g_rnnoise = 0;
int g_mode = 0; // 0: push to talk, 1: voice activation
int g_last_mode = 0;
int g_threshold = 650;
int g_input_index = -1; // -1: Windows default, otherwise WinMM device index
int g_output_index = -1;
int g_self_loopback = 0;
int g_immersive = 1;
int g_occlusion = 1;
int g_radio_volume = 100;
int g_radio_noise = 65;
int g_normal_db = -30;
int g_noise_floor_db = -58;
int g_mic_db = -96;
float g_speech_envelope = 0.f;
bool g_calibration_capture = false;
bool g_radio_key_live = false;
int g_radio_steps = 0;
u16 g_radio_steps_item = kNoId;
bool g_radio_key_blocked = false;
bool g_ptt_blocked = false;
bool g_panel_key_was_down = false;
bool g_radio_panel_request = false;
int g_voice_trace = 0;
rf::Tuning g_local_tuning{};
u16 g_local_effective_frequency = 0;
u32 g_local_routing_revision = 0;
u32 g_local_event_epoch = 0;
rf::Event g_local_radio_event = rf::Event::None;
u16 g_local_radio_item = kNoId;
u32 g_tuning_sequence = 0;
rf::TuningReporter g_tuning_reporter;
u64 g_radio_rx_until = 0;
int g_radio_rx_quality = -1;

struct TuningRecord
{
	rf::Tuning tuning;
	rf::HopState hop;
	u64 seen = 0;
	u64 environment_due = 0;
	u8 interference = 0;
};
std::array<TuningRecord, kMaxPeerSlots> g_tuning_by_peer;
rf::Event g_radio_event = rf::Event::None;
xr_vector<CObject*> g_nearby_zones;
struct VoiceTracePeer
{
	u64 received = 0;
	u64 accepted = 0;
	u64 sequence_dropped = 0;
	u64 decode_ok = 0;
	u64 route_dropped = 0;
	u64 queued_samples = 0;
	u64 processed_samples = 0;
	u64 mapped_position_age_ms = 0;
	u64 received_position_age_ms = 0;
	u32 remote_level = 0;
	u32 source_environment = 0;
	u16 sequence = 0;
	u16 previous_sequence = 0;
	float distance = -1.f;
	float gain = 0.f;
	float source_reverb_send = 0.f;
	bool source_environment_valid = false;
	bool has_previous_sequence = false;
	const char* reason = "idle";
};
struct VoiceTraceCounters
{
	u64 capture_frames = 0;
	u64 encoded_frames = 0;
	u64 sent_frames = 0;
	u64 received_frames = 0;
	u64 accepted_frames = 0;
	u64 sequence_dropped = 0;
	u64 decoded_frames = 0;
	u64 malformed_frames = 0;
	u64 route_dropped = 0;
	u64 input_errors = 0;
	u64 output_errors = 0;
	u64 output_writes = 0;
	u64 output_completions = 0;
	u64 client_receive_entries = 0;
	u64 client_disabled_drops = 0;
	u64 client_world_drops = 0;
	u64 client_role_drops = 0;
	u64 client_sender_drops = 0;
	u64 client_loopback_drops = 0;
	u64 host_receive_entries = 0;
	u64 host_disabled_drops = 0;
	u64 host_invalid_peer_drops = 0;
	u64 host_authority_drops = 0;
	u64 host_world_drops = 0;
	u64 host_sender_joining = 0;
	u64 host_where_drops = 0;
	u64 host_position_drops = 0;
	u64 host_owner_drops = 0;
	u64 host_receiver_joining = 0;
	u64 host_local_relay_attempts = 0;
	u64 host_local_relay_sends = 0;
};
std::array<VoiceTracePeer, kMaxPeerSlots> g_voice_trace_peers;
VoiceTraceCounters g_voice_trace_counters;
u64 g_voice_trace_next = 0;
u64 g_voice_trace_epoch_drops = 0;
u64 g_voice_trace_radio_rate_drops = 0;
u32 g_voice_stream_generation = 1;
u32 g_voice_audio_generation = 0;
voice_lifecycle::Tracker g_voice_lifecycle;
bool g_voice_world_ready = false;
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
	std::array<int16_t, kNoiseCaptureSamples> samples{};
	bool prepared = false;
};

struct OutputBuffer
{
	WAVEHDR header{};
	std::array<int16_t, kSamples * kOutputChannels> samples{};
	bool prepared = false;
};

struct StereoSample
{
	int32_t left;
	int32_t right;
	int32_t radio_left;
	int32_t radio_right;
	int32_t acoustic_reverb_left;
	int32_t acoustic_reverb_right;
	int32_t radio_reverb_left;
	int32_t radio_reverb_right;
};

struct Playback
{
	std::deque<StereoSample> queued;
	rf::Dsp radio;
	voice_reverb::EnvironmentGate reverb_gate;
	float occlusion = 1.f;
	float target_occlusion = 1.f;
	float acoustic_low = 0.f;
	float radio_gain = 0.f;
	float radio_pan_left = 0.70710678f;
	float radio_pan_right = 0.70710678f;
	u64 occlusion_due = 0;
	u64 radio_at = 0;
	u64 reverb_environment_sampled_at = 0;
	u32 reverb_environment_id = 0;
	bool reverb_environment_sampled = false;
	bool reverb_environment_valid = false;
	bool reverb_source_indoor = false;
};

HWAVEIN g_capture_device = nullptr;
int g_open_input_index = -2;
int g_open_noise_reduction = -1;
u32 g_capture_rate = 0;
bool g_rnnoise_fallback_logged = false;
DenoiseState* g_denoiser = nullptr;
float g_resampler_z1 = 0.f;
float g_resampler_z2 = 0.f;
std::array<CaptureBuffer, 6> g_capture;
size_t g_capture_head = 0;
HWAVEOUT g_output_device = nullptr;
int g_open_output_index = -2;
bool g_output_stereo = true;
OutputBuffer g_output[4];
std::map<PeerId, Playback> g_audio_by_peer;
std::map<PeerId, u16> g_last_sequence;
std::map<PeerId, u16> g_input_sequences;
std::map<PeerId, u64> g_speaking_until;
std::map<PeerId, u8> g_player_volumes;
u64 g_audio_queue_started_at = 0;
bool g_audio_queue_timing = false;
u64 g_reverb_environment_sampled_at = 0;
bool g_reverb_environment_sampled = false;
voice_reverb::Parameters g_reverb_parameters{};
voice_reverb::Parameters g_last_indoor_reverb_parameters{};
bool g_have_indoor_reverb_parameters = false;
voice_reverb::EnvironmentGate g_listener_reverb_gate;
float g_listener_reverb_send = 0.f;
u32 g_listener_environment_id = 0;
bool g_listener_environment_valid = false;
const voice_reverb::AcousticProfile* g_voice_acoustic_profile = nullptr;
struct OutdoorReflections
{
	voice_reverb::Parameters parameters{};
	Fvector position{};
	u64 sampled_at = 0;
	float nearest = voice_reverb::kOutdoorReflectionRange;
	bool sampled = false;
};
OutdoorReflections g_outdoor_reflections{};
float g_voice_dry_rms = 0.f;
float g_voice_wet_rms = 0.f;
voice_reverb::Processor g_reverb_processor;

bool local_transmit_active();

UINT input_device_id() { return g_input_index < 0 ? WAVE_MAPPER : UINT(g_input_index); }
UINT output_device_id() { return g_output_index < 0 ? WAVE_MAPPER : UINT(g_output_index); }

void advance_audio_generation()
{
	if (++g_voice_audio_generation == 0)
		++g_voice_audio_generation;
}

VoiceTracePeer* trace_peer(PeerId peer)
{
	return peer < kMaxPeerSlots ? &g_voice_trace_peers[peer] : nullptr;
}

size_t queued_sample_count()
{
	size_t samples = 0;
	for (const auto& entry : g_audio_by_peer)
		samples = std::max(samples, entry.second.queued.size());
	return samples;
}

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
	if (g_capture_device)
	{
		advance_audio_generation();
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
	}
	g_open_input_index = -2;
	g_open_noise_reduction = -1;
	g_capture_rate = 0;
	g_capture_head = 0;
	if (g_denoiser)
	{
		rnnoise_destroy(g_denoiser);
		g_denoiser = nullptr;
	}
	g_resampler_z1 = 0.f;
	g_resampler_z2 = 0.f;
}

bool open_capture()
{
	const bool noise_reduction_requested = g_rnnoise != 0;
	if (g_capture_device && g_open_input_index == g_input_index &&
	    g_open_noise_reduction == int(noise_reduction_requested))
		return true;
	const u64 now = mgr().now_ms();
	if (now < g_input_retry_at)
		return false;
	if (g_capture_device) close_capture();
	WAVEFORMATEX format{};
	format.wFormatTag = WAVE_FORMAT_PCM;
	format.nChannels = 1;
	format.nSamplesPerSec = noise_reduction_requested ? kRnnoiseRate : kRate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
	format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
	if (g_input_index >= 0 && UINT(g_input_index) >= waveInGetNumDevs())
	{
		++g_voice_trace_counters.input_errors;
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: selected microphone index %d is unavailable", g_input_index);
		return false;
	}
	MMRESULT result = waveInOpen(&g_capture_device, input_device_id(), &format, 0, 0, CALLBACK_NULL);
	u32 capture_rate = format.nSamplesPerSec;
	if (result != MMSYSERR_NOERROR && noise_reduction_requested)
	{
		g_capture_device = nullptr;
		if (!g_rnnoise_fallback_logged)
		{
			::Msg("! [coop] voice: microphone does not support 48 kHz capture; using 16 kHz without RNNoise");
			g_rnnoise_fallback_logged = true;
		}
		format.nSamplesPerSec = kRate;
		format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
		format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
		result = waveInOpen(&g_capture_device, input_device_id(), &format, 0, 0, CALLBACK_NULL);
		capture_rate = kRate;
	}
	if (result != MMSYSERR_NOERROR)
	{
		++g_voice_trace_counters.input_errors;
		g_capture_device = nullptr;
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open microphone device %d at %u Hz (MMRESULT %u)", g_input_index,
		    unsigned(capture_rate), unsigned(result));
		return false;
	}
	g_open_input_index = g_input_index;
	g_open_noise_reduction = int(noise_reduction_requested);
	g_capture_rate = capture_rate;
	if (g_capture_rate == kRnnoiseRate)
	{
		if (rnnoise_get_frame_size() != int(kRnnoiseFrameSamples))
		{
			++g_voice_trace_counters.input_errors;
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: RNNoise frame size %d does not match the capture pipeline",
			    rnnoise_get_frame_size());
			close_capture();
			return false;
		}
		g_denoiser = rnnoise_create(nullptr);
		if (!g_denoiser)
		{
			++g_voice_trace_counters.input_errors;
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot create RNNoise state");
			close_capture();
			return false;
		}
		g_rnnoise_fallback_logged = false;
	}
	else if (!noise_reduction_requested)
		g_rnnoise_fallback_logged = false;
	for (CaptureBuffer& b : g_capture)
	{
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		b.header.dwBufferLength = g_capture_rate == kRnnoiseRate ? DWORD(sizeof(b.samples))
		                                                            : DWORD(kSamples * sizeof(int16_t));
		result = waveInPrepareHeader(g_capture_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.input_errors;
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot prepare microphone buffer (MMRESULT %u)", unsigned(result));
			close_capture();
			return false;
		}
		b.prepared = true;
		result = waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.input_errors;
			g_input_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot queue microphone buffer (MMRESULT %u)", unsigned(result));
			close_capture();
			return false;
		}
	}
	result = waveInStart(g_capture_device);
	if (result != MMSYSERR_NOERROR)
	{
		++g_voice_trace_counters.input_errors;
		g_input_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot start microphone capture (MMRESULT %u)", unsigned(result));
		close_capture();
		return false;
	}
	g_input_retry_at = 0;
	advance_audio_generation();
	return true;
}

void denoise_and_downsample(const int16_t* input, int16_t* output)
{
	R_ASSERT(g_denoiser);
	// 2nd-order Butterworth low-pass at 7.5 kHz before 3:1 decimation.
	constexpr float b0 = 0.13994f;
	constexpr float b1 = 0.27988f;
	constexpr float b2 = 0.13994f;
	constexpr float a1 = -0.699995f;
	constexpr float a2 = 0.25950f;
	size_t output_index = 0;
	for (u32 frame = 0; frame < 2; ++frame)
	{
		std::array<float, kRnnoiseFrameSamples> source{};
		std::array<float, kRnnoiseFrameSamples> denoised{};
		const size_t input_offset = size_t(frame) * kRnnoiseFrameSamples;
		for (u32 i = 0; i < kRnnoiseFrameSamples; ++i)
			source[i] = float(input[input_offset + i]);
		rnnoise_process_frame(g_denoiser, denoised.data(), source.data());
		for (u32 i = 0; i < kRnnoiseFrameSamples; ++i)
		{
			const float sample = denoised[i];
			const float filtered = b0 * sample + g_resampler_z1;
			g_resampler_z1 = b1 * sample - a1 * filtered + g_resampler_z2;
			g_resampler_z2 = b2 * sample - a2 * filtered;
			if (i % 3 == 2)
			{
				R_ASSERT(output_index < kSamples);
				const int resampled = int(std::lrint(filtered));
				output[output_index++] = int16_t(clampr(resampled, -32768, 32767));
			}
		}
	}
	R_ASSERT(output_index == kSamples);
}

void close_output()
{
	if (!g_output_device)
		return;
	advance_audio_generation();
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
	g_output_stereo = true;
}

void flush_output()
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
	format.nChannels = WORD(kOutputChannels);
	format.nSamplesPerSec = kRate;
	format.wBitsPerSample = 16;
	format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
	format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
	if (g_output_index >= 0 && UINT(g_output_index) >= waveOutGetNumDevs())
	{
		++g_voice_trace_counters.output_errors;
		g_output_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: selected playback device index %d is unavailable", g_output_index);
		return false;
	}
	MMRESULT result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR)
	{
		++g_voice_trace_counters.output_errors;
		::Msg("! [coop] voice: stereo playback device %d unavailable (MMRESULT %u); retrying mono", g_output_index,
		    unsigned(result));
		g_output_device = nullptr;
		format.nChannels = 1;
		format.nBlockAlign = format.nChannels * format.wBitsPerSample / 8;
		format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
		result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
		if (result != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.output_errors;
			g_output_device = nullptr;
			g_output_retry_at = now + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot open playback device %d (MMRESULT %u)", g_output_index, unsigned(result));
			return false;
		}
		g_output_stereo = false;
	}
	else
		g_output_stereo = true;
	g_open_output_index = g_output_index;
	advance_audio_generation();
	return true;
}

bool local_actor_position(Fvector& pos)
{
	if (!g_pGameLevel || !mode().actor_is_player())
		return false;
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor || !actor->g_Alive())
		return false;
	pos = actor->Position();
	return true;
}

bool local_listener_basis(Fvector& pos, Fvector& right)
{
	if (!g_pGameLevel || !mode().actor_is_player())
		return false;
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor || !actor->g_Alive())
		return false;
	pos = actor->Position();
	right.set(1.f, 0.f, 0.f);
	CCameraBase* camera = actor->cam_Active();
	if (!camera)
		return true;
	Fvector camera_pos, direction, normal;
	camera->Get(camera_pos, direction, normal);
	direction.y = 0.f;
	if (direction.square_magnitude() <= 1e-6f)
		return true;
	direction.normalize_safe();
	const Fvector up = Fvector().set(0.f, 1.f, 0.f);
	right.crossproduct(up, direction);
	if (right.square_magnitude() > 1e-6f)
		right.normalize_safe();
	else
		right.set(1.f, 0.f, 0.f);
	return true;
}

bool position_of_peer(PeerId peer, u16 avatar, Fvector& pos, u64* mapped_age_ms = nullptr,
	u64* received_age_ms = nullptr)
{
	if (mapped_age_ms)
		*mapped_age_ms = 0;
	if (received_age_ms)
		*received_age_ms = 0;
	if (peer == kHostPeer && mode().actor_is_player())
		return local_actor_position(pos);
	if (avatar == kNoId)
		return false;
	u64 mapped_age = 0;
	u64 received_age = 0;
	if (!players::reported_position_for_voice(avatar, pos, mapped_age, received_age))
		return false;
	if (mapped_age_ms)
		*mapped_age_ms = mapped_age;
	if (received_age_ms)
		*received_age_ms = received_age;
	return voice_position::is_fresh(mapped_age, kPositionFreshMs);
}

float distance_squared(const Fvector& a, const Fvector& b)
{
	const float x = a.x - b.x;
	const float y = a.y - b.y;
	const float z = a.z - b.z;
	return x * x + y * y + z * z;
}

float distance_attenuation(float distance)
{
	const float t = std::min(1.f, std::max(0.f, distance / rf::kLegacyRange));
	return 1.f - t * t * (3.f - 2.f * t);
}

void stereo_pan(const Fvector& source, const Fvector& listener, const Fvector& listener_right, float& left, float& right)
{
	const float dx = source.x - listener.x;
	const float dz = source.z - listener.z;
	const float horizontal_distance = std::sqrt(dx * dx + dz * dz);
	float pan = 0.f;
	if (horizontal_distance > 1e-4f)
		pan = std::min(1.f, std::max(-1.f, (dx * listener_right.x + dz * listener_right.z) / horizontal_distance));
	const float angle = (pan + 1.f) * 0.78539816339f;
	left = std::cos(angle);
	right = std::sin(angle);
}

bool accept_sequence(std::map<PeerId, u16>& history, PeerId peer, u16 sequence)
{
	const auto previous = history.find(peer);
	if (previous != history.end() && s16(sequence - previous->second) <= 0)
		return false;
	history[peer] = sequence;
	return true;
}

CActor* active_actor()
{
	CActor* actor = g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
	return actor && actor->g_Alive() ? actor : nullptr;
}

CCustomDevice* held_detector()
{
	auto* actor = active_actor();
	auto* item = actor ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
	auto* device = item ? item->cast_custom_device() : nullptr;
	if (!device || !device->IsAttachedToHUD())
		return nullptr;
	const auto state = device->GetState();
	return state == CHUDState::eIdle || state == CCustomDevice::eIdleZoom ? device : nullptr;
}

bool local_radio_emitter_position(Fvector& position)
{
	CActor* actor = active_actor();
	if (!actor)
		return false;

	CCustomDevice* device = held_detector();
	if (device && device->ID() == g_local_radio_item)
	{
		attachable_hud_item* hud_item = device->HudItemData();
		if (hud_item)
		{
			position = hud_item->m_item_transform.c;
			return true;
		}
	}

	const Fmatrix& body = actor->XFORM();
	position = actor->Position();
	position.mad(body.i, 0.28f);
	position.y += 1.15f;
	position.mad(body.k, 0.12f);
	return true;
}

bool held_radio()
{
	auto* device = held_detector();
	return device && device->ID() == g_local_radio_item && device->IsWorking();
}

bool input_focused()
{
	return pInput && ::GetForegroundWindow() == Device.m_hWnd && !(Console && Console->bVisible) &&
		!(MainMenu() && MainMenu()->IsActive());
}

bool action_down(EGameActions action, int fallback)
{
	const int bound = get_action_dik(action, -1);
	return pInput && pInput->iGetAsyncKeyState(bound > 0 ? bound : fallback);
}

bool radio_panel_key_down()
{
	return pInput && pInput->iGetAsyncKeyState(DIK_HOME);
}

rf::Kind device_kind(LPCSTR section)
{
	const int kind = READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_radio", 0);
	if (kind == int(rf::Kind::Rf))
		return rf::Kind::Rf;
	if (kind == int(rf::Kind::Walkie))
		return rf::Kind::Walkie;
	return rf::Kind::None;
}

bool device_frequency_valid(LPCSTR section, rf::Kind kind, u16 frequency)
{
	if (!rf::frequency_valid(frequency) || kind == rf::Kind::None)
		return false;
	if (kind == rf::Kind::Walkie)
		return true;
	const int minimum = READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_rf_min", rf::kMinFrequency);
	const int maximum = READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_rf_max", rf::kMaxFrequency);
	return frequency >= minimum && frequency <= maximum;
}

rf::Kind owned_radio(u16 owner, const rf::Tuning& tuning)
{
	const CSE_Abstract* item = world::server_entity(tuning.device);
	if (!item || item->ID_Parent != owner)
		return rf::Kind::None;
	const LPCSTR section = item->s_name.c_str();
	const rf::Kind kind = device_kind(section);
	if (!device_frequency_valid(section, kind, tuning.frequency))
		return rf::Kind::None;
	if (kind == rf::Kind::Rf)
	{
		const auto* detector = smart_cast<const CSE_ALifeInventoryItem*>(item);
		const float minimum = READ_IF_EXISTS(pSettings, r_float, section, "power_critical", 0.f);
		if (!detector || detector->m_fCondition < minimum)
			return rf::Kind::None;
	}
	return kind;
}

u8 radio_interference(const Fvector& point)
{
	Level().ObjectSpace.GetNearest(g_nearby_zones, point, rf::kElectroRange, nullptr);
	float quality = 1.f;
	for (CObject* object : g_nearby_zones)
	{
		auto* zone = smart_cast<CCustomZone*>(object);
		if (!zone || !zone->IsEnabled() || zone->GetHitType() != ALife::eHitTypeShock)
			continue;
		const float interference = rf::electro(point.distance_to(zone->Position()));
		const float pulse = zone->ZoneState() == CCustomZone::eZoneStateBlowout ? 1.3f : 1.f;
		quality *= 1.f - std::min(1.f, interference * pulse);
	}
	return rf::quantize(1.f - quality);
}

rf::Radio radio_of(PeerId peer, u16 owner, const Fvector& pos)
{
	const u64 now = mgr().now_ms();
	TuningRecord& state = g_tuning_by_peer[peer];
	if (!g_immersive || state.tuning.device == kNoId || now - state.seen > rf::kStateLifeMs ||
		!world::alive(world::find_owner(owner)))
		return {};
	const auto kind = owned_radio(owner, state.tuning);
	if (kind == rf::Kind::None)
		return {};
	if (now >= state.environment_due)
	{
		state.interference = radio_interference(pos);
		state.environment_due = now + kAcousticSampleMs;
	}
	const u8 interference = rf::combine_interference(state.interference, state.hop.event);
	return {kind, state.hop.effective_frequency, state.hop.routing_revision, interference};
}

// Map servers publish only radio facts validated against objects on their own level.
void report_radio_to_world(PeerId peer, const rf::Radio& radio)
{
	if (mode().decides_world())
		return;
	Writer packet(16);
	packet.u8(0);
	packet.u32(peer);
	radio.write(packet);
	net::client_send(Msg::VoiceRadioTrunk, packet, Lane::Reliable);
}

u16 speaker_avatar(PeerId peer)
{
	return peer == kHostPeer && mode().actor_is_player() ? u16(0) : join::proxy_of_peer(peer);
}

u32 radio_hop_seed(PeerId peer, u16 device, u32 event_epoch)
{
	u32 seed = 0x9e3779b9u ^ ((u32(peer) + 1u) * 0x85ebca6bu) ^
		((u32(device) + 1u) * 0xc2b2ae35u) ^ event_epoch;
	return seed ? seed : 1u;
}

void publish_radio_state(PeerId peer, const TuningRecord& record)
{
	if (peer >= kMaxPeerSlots)
		return;
	rf::TuningSync snapshot;
	snapshot.device = record.tuning.device;
	snapshot.tuned_frequency = record.tuning.frequency;
	snapshot.effective_frequency = record.hop.effective_frequency;
	snapshot.intent_revision = record.tuning.revision;
	snapshot.routing_revision = record.hop.routing_revision;
	snapshot.event_epoch = record.hop.event_epoch;
	snapshot.event = record.hop.event;
	Writer packet(24);
	snapshot.write(packet);
	net::host_send(peer, Msg::VoiceRadioSync, packet, Lane::Reliable);

	Fvector pos;
	const u16 owner = speaker_avatar(peer);
	const rf::Radio radio = position_of_peer(peer, owner, pos) ? radio_of(peer, owner, pos) : rf::Radio{};
	report_radio_to_world(peer, radio);
}

void host_on_tuning(PeerId from, Reader& r)
{
	rf::Tuning intent;
	if (from >= kMaxPeerSlots || !world_up() || mode().where(from) != Where::Here || !intent.read(r))
		return;
	const u16 owner = speaker_avatar(from);
	if (intent.device != kNoId && owned_radio(owner, intent) == rf::Kind::None)
		return;
	TuningRecord& record = g_tuning_by_peer[from];
	if (record.tuning.revision != 0)
	{
		const s32 age = s32(intent.revision - record.tuning.revision);
		if (age < 0 || (age == 0 && (intent.device != record.tuning.device || intent.frequency != record.tuning.frequency)))
			return;
	}
	const bool new_device = record.tuning.device != intent.device;
	if (new_device)
	{
		rf::reset_device(record.hop);
		record.environment_due = 0;
	}
	record.tuning = intent;
	record.seen = mgr().now_ms();
	if (intent.device != kNoId)
	{
		rf::set_tuned(record.hop, intent.frequency);
		if (record.hop.event != g_radio_event)
			rf::set_event(record.hop, g_radio_event, record.seen,
				radio_hop_seed(from, intent.device, record.hop.event_epoch + 1));
		if (new_device && g_radio_event != rf::Event::None &&
			owned_radio(owner, intent) == rf::Kind::Walkie)
			rf::advance(record.hop, record.seen);
	}
	publish_radio_state(from, record);
}

void advance_radio_hops()
{
	if ((!mode().decides_world() && !mode().leads_level()) || !world_up() ||
		g_radio_event == rf::Event::None)
		return;
	const u64 now = mgr().now_ms();
	for (PeerId peer = 0; peer < kMaxPeerSlots; ++peer)
	{
		TuningRecord& record = g_tuning_by_peer[peer];
		if (record.tuning.device == kNoId || now < record.seen || now - record.seen > rf::kStateLifeMs)
			continue;
		const u16 owner = speaker_avatar(peer);
		if (owned_radio(owner, record.tuning) != rf::Kind::Walkie)
			continue;
		if (rf::advance(record.hop, now))
			publish_radio_state(peer, record);
	}
}

void host_on_frame(PeerId from, Reader& r)
{
	++g_voice_trace_counters.host_receive_entries;
	if (!g_enabled)
	{
		++g_voice_trace_counters.host_disabled_drops;
		return;
	}
	if (from >= kMaxPeerSlots)
	{
		++g_voice_trace_counters.host_invalid_peer_drops;
		return;
	}
	if (!mode().decides_world() && !mode().leads_level())
	{
		++g_voice_trace_counters.host_authority_drops;
		return;
	}
	if (!world_up())
	{
		++g_voice_trace_counters.host_world_drops;
		return;
	}
	if (sync::host_peer_joining(from))
		++g_voice_trace_counters.host_sender_joining;
	if (mode().where(from) != Where::Here)
	{
		++g_voice_trace_counters.host_where_drops;
		return;
	}
	++g_voice_trace_counters.received_frames;
	VoiceTracePeer* incoming_trace = trace_peer(from);
	if (incoming_trace)
		++incoming_trace->received;
	rf::Input input;
	if (!input.read(r))
	{
		++g_bad_frames;
		++g_voice_trace_counters.malformed_frames;
		return;
	}
	const u16 speaker = speaker_avatar(from);
	if (incoming_trace)
	{
		incoming_trace->sequence = input.sequence;
		const auto previous = g_input_sequences.find(from);
		if (previous != g_input_sequences.end())
		{
			incoming_trace->previous_sequence = previous->second;
			incoming_trace->has_previous_sequence = true;
		}
	}
	Fvector source;
	u64 mapped_position_age = 0;
	u64 received_position_age = 0;
	if (!position_of_peer(from, speaker, source, &mapped_position_age, &received_position_age))
	{
		++g_voice_trace_counters.host_position_drops;
		if (incoming_trace)
		{
			++incoming_trace->route_dropped;
			incoming_trace->mapped_position_age_ms = mapped_position_age;
			incoming_trace->received_position_age_ms = received_position_age;
			incoming_trace->reason = received_position_age > kPositionFreshMs ? "position-stale" : "no-current-position";
		}
		++g_voice_trace_counters.route_dropped;
		return;
	}
	if (incoming_trace)
	{
		incoming_trace->mapped_position_age_ms = mapped_position_age;
		incoming_trace->received_position_age_ms = received_position_age;
	}
	if (!world::alive(world::find_owner(speaker)))
	{
		++g_voice_trace_counters.host_owner_drops;
		if (incoming_trace)
			incoming_trace->reason = "owner-not-alive";
		++g_voice_trace_counters.route_dropped;
		return;
	}
	if (!accept_sequence(g_input_sequences, from, input.sequence))
	{
		if (incoming_trace)
			++incoming_trace->sequence_dropped;
		++g_voice_trace_counters.sequence_dropped;
		return;
	}
	++g_voice_trace_counters.accepted_frames;
	if (incoming_trace)
	{
		++incoming_trace->accepted;
		incoming_trace->remote_level = input.speech;
	}

	const float radius = g_immersive ? rf::range(input.speech) : rf::kLegacyRange;
	rf::Radio tx;
	if ((input.paths & rf::RadioPath) && g_tuning_by_peer[from].hop.routing_revision == input.revision)
		tx = radio_of(from, speaker, source);
	source.y += kMouthHeight;

	rf::Output frame;
	frame.speaker = from;
	frame.sequence = input.sequence;
	frame.speech = input.speech;
	frame.samples = input.samples;
	const auto relay = [&](PeerId peer, u16 avatar) {
		Fvector listener;
		if (peer == from || peer >= kMaxPeerSlots || !position_of_peer(peer, avatar, listener))
			return;
		if (sync::host_peer_joining(peer))
		{
			++g_voice_trace_counters.host_receiver_joining;
			if (VoiceTracePeer* trace = trace_peer(peer))
			{
				++trace->route_dropped;
				trace->reason = "receiver-joining";
			}
			return;
		}
		const rf::Radio rx = tx.kind != rf::Kind::None ? radio_of(peer, avatar, listener) : rf::Radio{};
		listener.y += kMouthHeight;
		const float distance = source.distance_to(listener);
		frame.paths = rf::paths(distance, radius, true, tx, rx);
		frame.quality = frame.paths & rf::RadioPath ? rf::quantize(rf::signal(distance, tx, rx, true)) : 0;
		if (!frame.quality)
			frame.paths &= ~rf::RadioPath;
		if (!frame.paths)
		{
			++g_range_drops;
			if (VoiceTracePeer* trace = trace_peer(peer))
			{
				++trace->route_dropped;
				trace->distance = distance;
				trace->reason = "host-no-route";
			}
			++g_voice_trace_counters.route_dropped;
			return;
		}
		if (!g_immersive)
			frame.paths |= rf::Legacy;
		const bool radio = (frame.paths & rf::RadioPath) != 0;
		const bool acoustic = (frame.paths & rf::Acoustic) != 0;
		frame.position[0] = acoustic ? source.x : 0.f;
		frame.position[1] = acoustic ? source.y : 0.f;
		frame.position[2] = acoustic ? source.z : 0.f;
		frame.kind = radio ? (tx.kind == rf::Kind::Rf ? tx.kind : rx.kind) : rf::Kind::None;
		frame.frequency = radio ? rx.frequency : 0;
		frame.revision = radio ? rx.revision : 0;
		Writer packet(28 + kMuLawBytes);
		frame.write(packet);
		net::host_send(peer, Msg::VoiceFrame, packet, Lane::Unreliable);
		if (peer == kHostPeer)
			++g_voice_trace_counters.host_local_relay_sends;
		if (VoiceTracePeer* trace = trace_peer(peer))
		{
			trace->remote_level = input.speech;
			trace->distance = distance;
			trace->reason = "host-relay";
		}
		++g_voice_trace_counters.sent_frames;
	};
	mgr().session().for_each_joined([&](const PeerInfo& receiver) {
		if (receiver.id != kHostPeer && receiver.plays && mode().where(receiver.id) == Where::Here)
			relay(receiver.id, speaker_avatar(receiver.id));
	});
	if (mode().actor_is_player() && mgr().session().local())
	{
		++g_voice_trace_counters.host_local_relay_attempts;
		relay(kHostPeer, 0);
	}

	if (tx.kind == rf::Kind::Walkie && !mode().decides_world())
	{
		Writer packet(24 + kMuLawBytes);
		packet.u8(1);
		packet.u32(from);
		tx.write(packet);
		packet.u16(input.sequence);
		packet.bytes(input.samples.data(), input.samples.size());
		net::client_send(Msg::VoiceRadioTrunk, packet, Lane::Unreliable);
	}
}

void invalidate_radio_playout()
{
	for (auto& entry : g_audio_by_peer)
	{
		Playback& audio = entry.second;
		audio.radio_gain = 0.f;
		audio.radio = {};
		audio.radio_at = 0;
		audio.radio_pan_left = 0.70710678f;
		audio.radio_pan_right = 0.70710678f;
		for (StereoSample& sample : audio.queued)
		{
			sample.radio_left = 0;
			sample.radio_right = 0;
			sample.radio_reverb_left = 0;
			sample.radio_reverb_right = 0;
		}
	}
}

void clear_reverb()
{
	g_reverb_environment_sampled = false;
	g_reverb_environment_sampled_at = 0;
	g_reverb_parameters = {};
	g_last_indoor_reverb_parameters = {};
	g_have_indoor_reverb_parameters = false;
	g_listener_reverb_gate.clear();
	g_listener_reverb_send = 0.f;
	g_listener_environment_id = 0;
	g_listener_environment_valid = false;
	g_voice_acoustic_profile = nullptr;
	g_outdoor_reflections = {};
	g_voice_dry_rms = 0.f;
	g_voice_wet_rms = 0.f;
	g_reverb_processor.clear();
}

void clear_world_playback()
{
	close_capture();
	flush_output();
	g_audio_by_peer.clear();
	g_speaking_until.clear();
	g_nearby_zones.clear();
	g_audio_queue_timing = false;
	clear_reverb();
	g_tuning_by_peer.fill({});
	g_radio_event = rf::Event::None;
	g_local_effective_frequency = 0;
	g_local_routing_revision = 0;
	g_local_event_epoch = 0;
	g_local_radio_event = rf::Event::None;
	g_radio_rx_until = 0;
	g_radio_rx_quality = -1;
	g_radio_key_live = false;
	g_vad_speech_until = 0;
	g_vad_started = 0;
	g_vad_blocked = false;
	g_voice_trace_peers.fill({});
	g_tuning_reporter.invalidate();
}

void observe_world_lifecycle()
{
	const u32 world_generation = join::world_generation();
	const u32 epoch = mgr().session().world_epoch();
	const bool ready = world_up();
	const voice_lifecycle::Update update = g_voice_lifecycle.observe(epoch, world_generation, ready);
	g_voice_world_ready = g_voice_lifecycle.ready();
	if (update.invalidate_world)
		clear_world_playback();
	if (update.phase == voice_lifecycle::Phase::None)
		return;

	const char* phase = "WAIT_READY";
	const char* reason = update.initial ? "initial" : "world-not-ready";
	if (update.phase == voice_lifecycle::Phase::Rebind)
	{
		phase = "REBIND";
		reason = "world-replaced";
	}
	else if (update.phase == voice_lifecycle::Phase::Live)
	{
		phase = "LIVE";
		reason = update.initial ? "initial" : "world-ready";
		if (!update.initial)
			g_tuning_reporter.invalidate();
	}
	else if (update.invalidate_world)
		reason = "world-replaced";

	::Msg("[voice-life] phase=%s session=%u epoch=%u peer=%u stream_gen=%u world_gen=%u audio_gen=%u reason=%s",
		phase, net::live() ? 1u : 0u, epoch, mgr().self(), g_voice_stream_generation, world_generation,
		g_voice_audio_generation, reason);
}

u64 counter_delta(u64 current, u64 previous)
{
	return current >= previous ? current - previous : current;
}

void log_voice_trace(u64 now)
{
	if (!g_voice_trace || now < g_voice_trace_next)
		return;
	g_voice_trace_next = now + 1000;

	const auto& frame_stats = mgr().session().stats(u16(Msg::VoiceFrame));
	const auto& radio_stats = mgr().session().stats(u16(Msg::VoiceRadioState));
	const u64 epoch_drops = counter_delta(frame_stats.world_dropped, g_voice_trace_epoch_drops);
	const u64 radio_rate_drops = counter_delta(radio_stats.rate_dropped, g_voice_trace_radio_rate_drops);
	g_voice_trace_epoch_drops = frame_stats.world_dropped;
	g_voice_trace_radio_rate_drops = radio_stats.rate_dropped;
	Fvector listener, right;
	const bool listener_valid = local_listener_basis(listener, right);
	::Msg("[voice-life] phase=%s session=%u epoch=%u peer=%u stream_gen=%u world_gen=%u audio_gen=%u actor_valid=%u listener_valid=%u waveIn=%u waveOut=%u epoch_drop=%llu",
		g_voice_lifecycle.phase() == voice_lifecycle::Phase::Rebind ? "REBIND" :
			(g_voice_world_ready ? "LIVE" : "WAIT_READY"), net::live() ? 1u : 0u,
		mgr().session().world_epoch(), mgr().self(), g_voice_stream_generation, join::world_generation(),
		g_voice_audio_generation, active_actor() ? 1u : 0u, listener_valid ? 1u : 0u,
		g_capture_device ? 1u : 0u, g_output_device ? 1u : 0u, epoch_drops);
	::Msg("[voice-tx] peer=%u capture_frames=%llu encoded=%llu sent=%llu ptt=%u epoch=%u seq=%u stream_gen=%u input_err=%llu output_err=%llu",
		mgr().self(), g_voice_trace_counters.capture_frames, g_voice_trace_counters.encoded_frames,
		g_voice_trace_counters.sent_frames, local_transmit_active() ? 1u : 0u, mgr().session().world_epoch(),
		g_tx_sequence, g_voice_stream_generation, g_voice_trace_counters.input_errors, g_voice_trace_counters.output_errors);
	::Msg("[voice-rx] peer=all received=%llu accepted=%llu epoch_drop=%llu seq_drop=%llu decode_ok=%llu decode_err=0 frame_parse_err=%llu",
		g_voice_trace_counters.received_frames, g_voice_trace_counters.accepted_frames, epoch_drops,
		g_voice_trace_counters.sequence_dropped, g_voice_trace_counters.decoded_frames,
		g_voice_trace_counters.malformed_frames);
	::Msg("[voice-host] rx_enter=%llu disabled=%llu invalid_peer=%llu authority=%llu world_down=%llu sender_joining=%llu where=%llu no_position=%llu owner_invalid=%llu receiver_joining=%llu local_relay_attempt=%llu local_relay_send=%llu",
		g_voice_trace_counters.host_receive_entries, g_voice_trace_counters.host_disabled_drops,
		g_voice_trace_counters.host_invalid_peer_drops, g_voice_trace_counters.host_authority_drops,
		g_voice_trace_counters.host_world_drops, g_voice_trace_counters.host_sender_joining,
		g_voice_trace_counters.host_where_drops, g_voice_trace_counters.host_position_drops,
		g_voice_trace_counters.host_owner_drops, g_voice_trace_counters.host_receiver_joining,
		g_voice_trace_counters.host_local_relay_attempts, g_voice_trace_counters.host_local_relay_sends);
	::Msg("[voice-client] rx_enter=%llu disabled=%llu world_down=%llu role_mismatch=%llu wrong_sender=%llu loopback=%llu wave_writes=%llu wave_done=%llu output_errors=%llu",
		g_voice_trace_counters.client_receive_entries, g_voice_trace_counters.client_disabled_drops,
		g_voice_trace_counters.client_world_drops, g_voice_trace_counters.client_role_drops,
		g_voice_trace_counters.client_sender_drops, g_voice_trace_counters.client_loopback_drops,
		g_voice_trace_counters.output_writes, g_voice_trace_counters.output_completions,
		g_voice_trace_counters.output_errors);
	::Msg("[voice-radio] peer=%u state_rev=%u desired_freq=%u effective_freq=%u route_rev=%u event_epoch=%u tx=%u rx=%d rate_drops=%llu",
		mgr().self(), g_local_tuning.revision, g_local_tuning.frequency, g_local_effective_frequency,
		g_local_routing_revision, g_local_event_epoch, radio_transmitting() ? 1u : 0u, radio_signal(), radio_rate_drops);
	::Msg("[voice-acoustic] backend=winmm efx=not-used provider=soundrender-get_environment map=%s sample_available=%u env=%u listener_send=%.3f wet=%.3f decay=%.3f predelay_ms=%.1f diffusion=%.3f density=%.3f outdoor_surface_m=%.1f dry_rms=%.1f wet_rms=%.1f tail=%u",
		g_pGameLevel ? Level().name().c_str() : "-",
		g_listener_environment_valid ? 1u : 0u, g_listener_environment_id, g_listener_reverb_send,
		g_reverb_parameters.wet, g_reverb_parameters.decay_seconds,
		g_reverb_parameters.predelay_samples * (1000.f / kRate), g_reverb_parameters.diffusion,
		g_reverb_parameters.density, g_outdoor_reflections.nearest, g_voice_dry_rms, g_voice_wet_rms,
		g_reverb_processor.has_tail() ? 1u : 0u);

	for (PeerId peer = 0; peer < kMaxPeerSlots; ++peer)
	{
		VoiceTracePeer& stats = g_voice_trace_peers[peer];
		if (!stats.received && !stats.accepted && !stats.sequence_dropped && !stats.decode_ok && !stats.route_dropped &&
			!stats.queued_samples && !stats.processed_samples)
			continue;
		::Msg("[voice-rx] peer=%u received=%llu accepted=%llu seq=%u previous_seq=%u have_previous=%u seq_drop=%llu decode_ok=%llu",
			peer, stats.received, stats.accepted, stats.sequence, stats.previous_sequence,
			stats.has_previous_sequence ? 1u : 0u, stats.sequence_dropped, stats.decode_ok);
		::Msg("[voice-route] peer=%u local_level=%u remote_level=%u actor_valid=%u listener_valid=%u distance=%.1f gain=%.3f route_drop=%llu reason=%s",
			peer, rf::quantize(g_speech_envelope), stats.remote_level, active_actor() ? 1u : 0u,
			listener_valid ? 1u : 0u, stats.distance, stats.gain, stats.route_dropped, stats.reason);
		::Msg("[voice-acoustic] peer=%u source_sample_available=%u source_env=%u source_send=%.3f mapped_age_ms=%llu received_age_ms=%llu",
			peer, stats.source_environment_valid ? 1u : 0u, stats.source_environment, stats.source_reverb_send,
			stats.mapped_position_age_ms, stats.received_position_age_ms);
		const bool decoded_locally = stats.decode_ok != 0;
		::Msg("[voice-play] peer=%u source_valid=%s queued=%llu processed=%llu underruns=not-reported-by-winmm state=%s al_error=not-used-winmm",
			peer, decoded_locally ? (g_output_device ? "1" : "0") : "n/a", stats.queued_samples,
			stats.processed_samples, decoded_locally ? (g_output_device ? "open" : "closed") : "not-local");
		stats = {};
	}
	::Msg("[voice-route] peer=all dropped=%llu malformed=%llu buffered_samples=%u",
		g_voice_trace_counters.route_dropped, g_voice_trace_counters.malformed_frames,
		u32(queued_sample_count()));
	g_voice_trace_counters = {};
}

void update_reverb_environment(u64 now);

bool update_outdoor_reflections(const Fvector& listener, u64 now)
{
	if (!g_listener_environment_valid || g_listener_reverb_send > 0.f ||
		voice_reverb::is_indoor_environment(g_listener_environment_id) || !g_voice_acoustic_profile)
		return false;

	auto& outdoor = g_outdoor_reflections;
	const bool moved = !outdoor.sampled ||
		distance_squared(listener, outdoor.position) >= kOutdoorResampleDistance * kOutdoorResampleDistance;
	if (!outdoor.sampled || now < outdoor.sampled_at || (moved && now - outdoor.sampled_at >= kOutdoorSampleMs))
	{
		const Fvector directions[] = {{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, -1.f}};
		auto& space = Level().ObjectSpace;
		float nearest = voice_reverb::kOutdoorReflectionRange;
		for (const Fvector& direction : directions)
		{
			collide::rq_result hit;
			if (!space.RayPick(listener, direction, voice_reverb::kOutdoorReflectionRange, collide::rqtStatic, hit, nullptr) ||
				hit.O || hit.element < 0)
				continue;
			const CDB::TRI& triangle = space.GetStaticTris()[hit.element];
			const SGameMtl* material = GMLib.GetMaterialByIdx(u16(triangle.material));
			// Stock brick and concrete may be visibility-transparent while still absorbing direct sound.
			if (material && voice_reverb::outdoor_reflective_surface(
				material->Flags.test(SGameMtl::flPassable), material->fSndOcclusionFactor))
				nearest = std::min(nearest, hit.range);
		}
		outdoor.parameters = voice_reverb::outdoor_parameters(nearest, *g_voice_acoustic_profile);
		outdoor.position = listener;
		outdoor.sampled_at = now;
		outdoor.nearest = nearest;
		outdoor.sampled = true;
	}

	if (outdoor.parameters.wet <= 0.f)
		return false;
	g_reverb_parameters = outdoor.parameters;
	return true;
}

void queue_audio(const rf::Output& frame, bool loopback)
{
	VoiceTracePeer* trace = trace_peer(frame.speaker);
	Fvector listener, listener_right, ears;
	if (loopback)
		ears.set(0.f, 0.f, 0.f);
	else
	{
		if (!local_listener_basis(listener, listener_right))
		{
			if (trace)
			{
				++trace->route_dropped;
				trace->reason = "no-listener";
			}
			++g_voice_trace_counters.route_dropped;
			return;
		}
		ears = listener;
		ears.y += kMouthHeight;
	}
	const bool legacy = (frame.paths & rf::Legacy) != 0;
	const bool acoustic = (frame.paths & rf::Acoustic) != 0;
	const bool radio = (frame.paths & rf::RadioPath) && g_local_effective_frequency == frame.frequency &&
		g_local_routing_revision == frame.revision;
	if (!acoustic && !radio)
	{
		if (trace)
		{
			++trace->route_dropped;
			trace->reason = "stale-route";
		}
		++g_voice_trace_counters.route_dropped;
		return;
	}
	float spatial = 0.f;
	float left = 0.7071f, right = 0.7071f;
	const u64 now = mgr().now_ms();
	Playback& audio = g_audio_by_peer[frame.speaker];
	Fvector source;
	float distance = -1.f;
	if (loopback)
		spatial = 1.f;
	else if (acoustic)
	{
		source.set(frame.position[0], frame.position[1], frame.position[2]);
		distance = std::sqrt(distance_squared(source, ears));
		const float radius = legacy ? rf::kLegacyRange : rf::range(frame.speech);
		if (distance >= radius && !radio)
		{
			if (trace)
			{
				++trace->route_dropped;
				trace->distance = distance;
				trace->reason = "out-of-range";
			}
			++g_voice_trace_counters.route_dropped;
			return;
		}
		spatial = legacy ? distance_attenuation(distance) : rf::attenuation(distance, radius);
		stereo_pan(source, ears, listener_right, left, right);
		if (g_occlusion && !legacy)
		{
			if (now >= audio.occlusion_due && SoundRender && SoundRender->is_ready())
			{
				audio.target_occlusion = clampr(SoundRender->get_occlusion_to(ears, source), 0.15f, 1.f);
				audio.occlusion_due = now + kAcousticSampleMs;
			}
			audio.occlusion += (audio.target_occlusion - audio.occlusion) * 0.3f;
			spatial *= audio.occlusion;
		}
	}
	float radio_distance_gain = 1.f;
	if (radio && !loopback)
	{
		Fvector emitter;
		if (local_radio_emitter_position(emitter))
		{
			Fvector relative;
			relative.sub(emitter, ears);
			distance = std::sqrt(distance_squared(emitter, ears));
			if (trace)
				trace->distance = distance;
			const rf::LocalSpeaker pan =
				rf::local_speaker(relative.x, relative.z, listener_right.x, listener_right.z, distance);
			audio.radio_pan_left += (pan.left - audio.radio_pan_left) * 0.25f;
			audio.radio_pan_right += (pan.right - audio.radio_pan_right) * 0.25f;
			radio_distance_gain = pan.distance_gain;
		}
	}
	bool outdoor = false;
	if (!legacy && !loopback && ((acoustic && spatial > 0.f) || radio))
	{
		update_reverb_environment(now);
		outdoor = update_outdoor_reflections(ears, now);
	}
	float room_send = 0.f;
	if (acoustic && !legacy && !loopback)
	{
		if (!audio.reverb_environment_sampled || now < audio.reverb_environment_sampled_at ||
			now - audio.reverb_environment_sampled_at >= kAcousticSampleMs)
		{
			audio.reverb_environment_sampled = true;
			audio.reverb_environment_sampled_at = now;
			audio.reverb_environment_valid = false;
			audio.reverb_source_indoor = false;
			audio.reverb_environment_id = 0;
			if (SoundRender && SoundRender->is_ready())
			{
				CSoundRender_Environment* environment = SoundRender->get_environment(source);
				if (environment)
				{
					audio.reverb_environment_valid = true;
					audio.reverb_environment_id = voice_reverb::environment_id(environment->Environment, *environment->name);
					audio.reverb_source_indoor = voice_reverb::is_indoor_environment(audio.reverb_environment_id);
				}
			}
		}
		const float source_indoor = audio.reverb_gate.update(audio.reverb_source_indoor, audio.reverb_environment_valid, now);
		room_send = source_indoor * g_listener_reverb_send;
		if (outdoor && audio.reverb_environment_valid && !audio.reverb_source_indoor)
			room_send = 1.f - source_indoor;
	}
	if (trace)
	{
		trace->source_environment = audio.reverb_environment_id;
		trace->source_environment_valid = audio.reverb_environment_valid;
		trace->source_reverb_send = room_send;
	}
	const float quality = float(frame.quality) / 255.f;
	const float radio_target =
		radio ? rf::radio_gain(quality, spatial) * float(g_radio_volume) / 100.f * radio_distance_gain : 0.f;
	if (radio)
	{
		g_radio_rx_until = now + kSpeakingHoldMs;
		g_radio_rx_quality = int(std::lround(quality * 100));
	}
	if (radio)
		audio.radio_at = now;
	const bool dropout = radio && audio.radio.noise() < -1.f + (1.f - quality) * (1.f - quality);
	const float gain = float(g_volume) * kVoiceGlobalGain / 100.f;
	if (trace)
	{
		trace->remote_level = frame.speech;
		trace->distance = distance;
		trace->gain = std::max(gain * spatial, radio_target);
		trace->reason = radio ? "radio" : "acoustic";
		++trace->decode_ok;
	}
	++g_voice_trace_counters.decoded_frames;
	if (queued_sample_count() == 0)
	{
		g_audio_queue_started_at = now;
		g_audio_queue_timing = true;
	}
	const float filter = !legacy && !loopback && g_occlusion ? 0.08f + 0.82f * audio.occlusion : 1.f;
	const float radio_room_send = outdoor ? 1.f : g_listener_reverb_send;
	for (size_t i = 0; i < frame.samples.size(); ++i)
	{
		const float pcm = float(decode_mulaw(frame.samples[i]));
		audio.acoustic_low += (pcm - audio.acoustic_low) * filter;
		const float natural = audio.acoustic_low * spatial * gain;
		audio.radio_gain += (radio_target - audio.radio_gain) * 0.006f;
		const float colored = radio ? audio.radio.process(pcm, frame.kind, quality, float(g_radio_noise) / 100.f, dropout) :
			0.f;
		const float radio_sample = colored * audio.radio_gain;
		const float acoustic_reverb = natural * room_send * kVoiceWetSendScale;
		const float radio_reverb = radio ? radio_sample * radio_room_send * kRadioWetSendScale : 0.f;
		audio.queued.push_back({int(natural * left), int(natural * right),
			int(radio_sample * audio.radio_pan_left), int(radio_sample * audio.radio_pan_right),
			int(acoustic_reverb * left), int(acoustic_reverb * right),
			int(radio_reverb * audio.radio_pan_left), int(radio_reverb * audio.radio_pan_right)});
	}
	while (audio.queued.size() > kMaxQueuedSamples)
		audio.queued.pop_front();
	if (trace)
		trace->queued_samples += frame.samples.size();
	if (!loopback)
	{
		++g_rx_frames;
		g_speaking_until[frame.speaker] = now + kSpeakingHoldMs;
	}
	g_last_audio_at = now;
}

void client_on_frame(PeerId from, Reader& r)
{
	++g_voice_trace_counters.client_receive_entries;
	if (!g_enabled)
	{
		++g_voice_trace_counters.client_disabled_drops;
		return;
	}
	if (!world_up())
	{
		++g_voice_trace_counters.client_world_drops;
		return;
	}
	if (!mode().actor_is_player())
	{
		++g_voice_trace_counters.client_role_drops;
		return;
	}
	if (from != kHostPeer)
	{
		++g_voice_trace_counters.client_sender_drops;
		return;
	}
	if (g_self_loopback)
	{
		++g_voice_trace_counters.client_loopback_drops;
		return;
	}
	++g_voice_trace_counters.received_frames;
	VoiceTracePeer* incoming_trace = nullptr;
	rf::Output frame;
	if (!frame.read(r))
	{
		++g_bad_frames;
		++g_voice_trace_counters.malformed_frames;
		return;
	}
	incoming_trace = trace_peer(frame.speaker);
	if (incoming_trace)
	{
		++incoming_trace->received;
		incoming_trace->sequence = frame.sequence;
		const auto previous = g_last_sequence.find(frame.speaker);
		if (previous != g_last_sequence.end())
		{
			incoming_trace->previous_sequence = previous->second;
			incoming_trace->has_previous_sequence = true;
		}
	}
	if (frame.speaker == mgr().self() || player_volume(frame.speaker) == 0)
	{
		if (incoming_trace)
		{
			++incoming_trace->route_dropped;
			incoming_trace->reason = frame.speaker == mgr().self() ? "self-frame" : "muted";
		}
		++g_voice_trace_counters.route_dropped;
		return;
	}
	if (!accept_sequence(g_last_sequence, frame.speaker, frame.sequence))
	{
		if (incoming_trace)
			++incoming_trace->sequence_dropped;
		++g_voice_trace_counters.sequence_dropped;
		return;
	}
	++g_voice_trace_counters.accepted_frames;
	if (incoming_trace)
	{
		++incoming_trace->accepted;
		incoming_trace->remote_level = frame.speech;
	}
	queue_audio(frame, false);
}

void client_on_tuning_sync(PeerId from, Reader& r)
{
	if (from != kHostPeer || !world_up() || !mode().actor_is_player())
		return;
	rf::TuningSync snapshot;
	if (!snapshot.read(r))
	{
		++g_bad_frames;
		return;
	}
	if (snapshot.device != g_local_tuning.device || snapshot.intent_revision != g_local_tuning.revision ||
		snapshot.tuned_frequency != g_local_tuning.frequency)
		return;
	const s32 age = s32(snapshot.routing_revision - g_local_routing_revision);
	if (g_local_routing_revision != 0 && age < 0)
		return;
	if (age == 0 && (snapshot.effective_frequency != g_local_effective_frequency ||
		snapshot.event_epoch != g_local_event_epoch || snapshot.event != g_local_radio_event))
		return;
	if (snapshot.routing_revision != g_local_routing_revision ||
		snapshot.effective_frequency != g_local_effective_frequency || snapshot.event != g_local_radio_event)
		invalidate_radio_playout();
	g_local_effective_frequency = snapshot.effective_frequency;
	g_local_routing_revision = snapshot.routing_revision;
	g_local_event_epoch = snapshot.event_epoch;
	g_local_radio_event = snapshot.event;
	g_tuning_reporter.acknowledge(snapshot.intent_revision, mgr().now_ms());
}

bool send_frame(const int16_t* samples, bool radio_key)
{
	uint64_t absolute = 0;
	uint64_t squares = 0;
	for (u32 i = 0; i < kSamples; ++i)
	{
		const int sample = samples[i];
		absolute += uint64_t(std::abs(sample));
		squares += uint64_t(sample * sample);
	}
	const float rms = std::sqrt(float(squares) / float(kSamples));
	g_mic_db = int(clampr(20.f * std::log10(std::max(1.f, rms) / 32768.f), -96.f, 0.f));
	const float normalized = g_mic_db > g_noise_floor_db ? float(rf::level(rms, float(g_normal_db))) / 255.f : 0.f;
	g_speech_envelope = rf::smooth(g_speech_envelope, normalized);
	if (g_calibration_capture && !g_self_loopback)
		return true;
	const u64 now = mgr().now_ms();
	const u64 level = absolute / kSamples;
	// Hysteresis: start at the configured threshold, keep the channel open at 60 % of it. A noisy microphone
	// that never drops below the threshold is cut by kVadMaxMs and stays closed until it hears a real pause.
	if (g_mode == 1 && !radio_key && !g_self_loopback)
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
	if (g_mode == 1 && !radio_key && !g_self_loopback && now > g_vad_speech_until)
		return true;
	rf::Input frame;
	frame.speech = rf::quantize(g_speech_envelope);
	frame.sequence = ++g_tx_sequence;
	for (u32 i = 0; i < kSamples; ++i)
	{
		const int gained = int(samples[i]) * g_mic_volume * kVoiceGlobalGain / 100;
		frame.samples[i] = encode_mulaw(int16_t(clampr(gained, -32768, 32767)));
	}
	++g_voice_trace_counters.encoded_frames;
	const PeerId local_peer = mgr().self();
	if (g_self_loopback)
	{
		rf::Output output;
		output.speaker = local_peer;
		output.paths = rf::Acoustic;
		output.samples = frame.samples;
		queue_audio(output, true);
		return true;
	}
	if (!net::live() || !world_up() || !mode().actor_is_player())
		return false;
	if (radio_key && g_local_effective_frequency != 0 && g_local_routing_revision != 0)
	{
		frame.paths |= rf::RadioPath;
		frame.revision = g_local_routing_revision;
	}
	Writer payload(8 + kSamples);
	frame.write(payload);
	net::client_send(Msg::VoiceFrame, payload, Lane::Unreliable);
	++g_voice_trace_counters.sent_frames;
	if (local_peer != kInvalidPeer)
		g_speaking_until[local_peer] = now + kSpeakingHoldMs;
	++g_tx_frames;
	return true;
}

void update_local_tuning(bool in_world)
{
	if (!in_world)
		return;
	const auto* actor = active_actor();
	const auto* device = actor ? world::object_here(g_local_radio_item) : nullptr;
	const auto* equipped = actor ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
	const bool keep = in_world && g_enabled && g_immersive && device && device->H_Parent() == actor &&
		equipped && equipped->object_id() == g_local_radio_item;
	if (!keep && g_local_tuning.device != kNoId)
		tune_radio(kNoId, 0);
	if (g_local_tuning.revision == 0 || g_self_loopback)
		return;
	const u64 now = mgr().now_ms();
	if (g_local_tuning.device == kNoId &&
		g_tuning_reporter.acknowledged_revision == g_local_tuning.revision)
		return;
	if (!g_tuning_reporter.due(g_local_tuning.revision, now))
		return;
	Writer packet(8);
	g_local_tuning.write(packet);
	net::client_send(Msg::VoiceRadioState, packet, Lane::Reliable);
	g_tuning_reporter.sent(g_local_tuning.revision, now);
}

void capture_frame()
{
	const bool alive = active_actor() != nullptr;
	const bool in_world = alive && net::live() && world_up() && mode().actor_is_player();
	const bool focused = input_focused();
	const int ptt_key = effective_ptt_key();
	const bool ptt_down = pInput && ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
	const bool radio_down = action_down(kCOOP_RADIO_TALK, DIK_INSERT);
	const bool panel_down = radio_panel_key_down();
	const bool can_talk = focused && g_enabled && (in_world || g_self_loopback || g_calibration_capture);
	if (!can_talk || !ptt_down)
		g_ptt_blocked = ptt_down;
	const bool radio_ready = in_world && g_immersive && held_radio();
	if (!can_talk || !radio_down || !radio_ready)
		g_radio_key_blocked = radio_down;
	const bool key_down = ptt_down && !g_ptt_blocked;
	const bool radio_key = can_talk && radio_ready && radio_down && !g_radio_key_blocked;
	if (can_talk && in_world && panel_down && !g_panel_key_was_down)
		g_radio_panel_request = true;
	g_panel_key_was_down = panel_down;
	update_local_tuning(in_world);
	g_radio_key_live = radio_key && g_local_effective_frequency != 0 && g_local_routing_revision != 0 &&
		!g_self_loopback;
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
	const bool talk = can_talk && (g_mode == 1 || key_down || radio_key || g_self_loopback || g_calibration_capture);
	if (!talk)
	{
		const PeerId local_peer = mgr().self();
		if (local_peer != kInvalidPeer)
			g_speaking_until.erase(local_peer);
		g_speech_envelope = 0.f;
		g_mic_db = -96;
		g_vad_speech_until = g_vad_started = 0;
		g_vad_blocked = false;
		close_capture();
		return;
	}
	if (!open_capture())
		return;
	// WinMM completes buffers in submission order, including when several frames
	// are ready after a slow game frame.
	for (size_t consumed = 0; consumed < g_capture.size(); ++consumed)
	{
		CaptureBuffer& b = g_capture[g_capture_head];
		if (!(b.header.dwFlags & WHDR_DONE))
			break;
		const DWORD expected_bytes =
		    g_capture_rate == kRnnoiseRate ? DWORD(sizeof(b.samples)) : DWORD(kSamples * sizeof(int16_t));
		if (b.header.dwBytesRecorded == expected_bytes)
		{
			++g_voice_trace_counters.capture_frames;
			if (g_capture_rate == kRnnoiseRate)
			{
				std::array<int16_t, kSamples> processed{};
				denoise_and_downsample(b.samples.data(), processed.data());
				send_frame(processed.data(), radio_key);
			}
			else
				send_frame(b.samples.data(), radio_key);
		}
		b.header.dwBytesRecorded = 0;
		if (waveInAddBuffer(g_capture_device, &b.header, sizeof(b.header)) != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.input_errors;
			close_capture();
			return;
		}
		g_capture_head = (g_capture_head + 1) % g_capture.size();
	}
}

bool output_has_audio()
{
	if (!g_output_device)
		return false;
	for (const OutputBuffer& buffer : g_output)
		if (buffer.prepared && !(buffer.header.dwFlags & WHDR_DONE))
			return true;
	return false;
}

void update_reverb_environment(u64 now)
{
	if (g_reverb_environment_sampled && now >= g_reverb_environment_sampled_at &&
		now - g_reverb_environment_sampled_at < kAcousticSampleMs)
		return;

	g_reverb_environment_sampled = true;
	g_reverb_environment_sampled_at = now;
	g_listener_environment_id = 0;
	g_listener_environment_valid = false;
	Fvector listener, listener_right;
	bool valid = false;
	bool indoor = false;
	CSoundRender_Environment* environment = nullptr;
	if (SoundRender && SoundRender->is_ready() && local_listener_basis(listener, listener_right))
	{
		listener.y += kMouthHeight;
		environment = SoundRender->get_environment(listener);
		if (environment)
		{
			if (!g_voice_acoustic_profile)
				g_voice_acoustic_profile = &voice_reverb::acoustic_profile(Level().name().c_str());
			valid = true;
			g_listener_environment_valid = true;
			g_listener_environment_id = voice_reverb::environment_id(environment->Environment, *environment->name);
			indoor = voice_reverb::is_indoor_environment(g_listener_environment_id);
		}
	}

	g_listener_reverb_send = g_listener_reverb_gate.update(indoor, valid, now);
	if (valid && indoor)
	{
		if (g_outdoor_reflections.sampled)
			g_outdoor_reflections = {};
		const voice_reverb::Parameters target =
			voice_reverb::parameters(g_listener_environment_id, environment->Room, environment->Reverb,
				environment->DecayTime, environment->RoomHF, environment->DecayHFRatio,
				environment->Density, environment->EnvironmentDiffusion, environment->Reflections,
				environment->ReflectionsDelay, environment->ReverbDelay, *g_voice_acoustic_profile);
		const float blend = g_have_indoor_reverb_parameters ? 0.2f : 1.f;
		g_last_indoor_reverb_parameters = voice_reverb::blend(
			g_last_indoor_reverb_parameters, target, blend);
		g_have_indoor_reverb_parameters = true;
		g_reverb_parameters = g_last_indoor_reverb_parameters;
	}
	else if (g_listener_reverb_send <= 0.f && !g_reverb_processor.has_tail())
	{
		g_last_indoor_reverb_parameters = {};
		g_have_indoor_reverb_parameters = false;
		g_reverb_parameters = g_outdoor_reflections.parameters;
	}
}

void playback_frame()
{
	const size_t queued_samples = queued_sample_count();
	const voice_reverb::PlaybackWork work =
		voice_reverb::playback_work(queued_samples, g_reverb_processor.has_tail());
	const u64 now = mgr().now_ms();
	if (work.sample_environment)
		update_reverb_environment(now);
	if (!work.process_audio)
	{
		g_audio_queue_timing = false;
		g_voice_dry_rms = 0.f;
		g_voice_wet_rms = 0.f;
		return;
	}

	if (queued_samples != 0)
	{
		if (!g_audio_queue_timing)
		{
			g_audio_queue_started_at = now;
			g_audio_queue_timing = true;
		}
		const size_t queued_frames = (queued_samples + kSamples - 1) / kSamples;
		if (!voice_jitter::ready(queued_frames, output_has_audio(), g_audio_queue_started_at, now))
			return;
	}

	if (!open_output())
		return;
	for (OutputBuffer& b : g_output)
	{
		if (b.prepared && !(b.header.dwFlags & WHDR_DONE))
			continue;
		if (b.prepared)
		{
			++g_voice_trace_counters.output_completions;
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
		}
		std::array<int32_t, kSamples * kOutputChannels> mix{};
		std::array<int32_t, kSamples * kOutputChannels> radio_mix{};
		std::array<int32_t, kSamples * kOutputChannels> reverb_send{};
		std::array<int32_t, kSamples * kOutputChannels> reverb_wet{};
		bool any = false;
		for (auto& entry : g_audio_by_peer)
		{
			std::deque<StereoSample>& queue = entry.second.queued;
			const int player_gain = player_volume(entry.first);
			for (u32 i = 0; i < kSamples && !queue.empty(); ++i)
			{
				mix[i * kOutputChannels] += (int32_t(queue.front().left) * player_gain) / 100;
				mix[i * kOutputChannels + 1] += (int32_t(queue.front().right) * player_gain) / 100;
				radio_mix[i * kOutputChannels] += (queue.front().radio_left * player_gain) / 100;
				radio_mix[i * kOutputChannels + 1] += (queue.front().radio_right * player_gain) / 100;
				reverb_send[i * kOutputChannels] +=
					((queue.front().acoustic_reverb_left + queue.front().radio_reverb_left) * player_gain) / 100;
				reverb_send[i * kOutputChannels + 1] +=
					((queue.front().acoustic_reverb_right + queue.front().radio_reverb_right) * player_gain) / 100;
				queue.pop_front();
				any = true;
				if (VoiceTracePeer* trace = trace_peer(entry.first))
					++trace->processed_samples;
			}
		}
		if (!any && !g_reverb_processor.has_tail())
			break;
		g_reverb_processor.process(reverb_send.data(), reverb_wet.data(), kSamples, g_reverb_parameters);
		if (g_voice_trace)
		{
			double dry_energy = 0.0;
			double wet_energy = 0.0;
			for (size_t i = 0; i < mix.size(); ++i)
			{
				const double dry = double(mix[i] + radio_mix[i]);
				const double wet = double(reverb_wet[i]);
				dry_energy += dry * dry;
				wet_energy += wet * wet;
			}
			g_voice_dry_rms = float(std::sqrt(dry_energy / double(mix.size())));
			g_voice_wet_rms = float(std::sqrt(wet_energy / double(reverb_wet.size())));
		}
		for (size_t i = 0; i < mix.size(); ++i)
			mix[i] += reverb_wet[i] + radio_mix[i];
		if (g_output_stereo)
		{
			int32_t peak = 32767;
			for (const int32_t sample : mix)
				peak = std::max(peak, std::abs(sample));
			for (size_t i = 0; i < mix.size(); ++i)
				b.samples[i] = int16_t(int64_t(mix[i]) * 32767 / peak);
		}
		else
		{
			std::array<int32_t, kSamples> mono{};
			int32_t peak = 32767;
			for (u32 i = 0; i < kSamples; ++i)
			{
				mono[i] = int32_t(float(mix[i * kOutputChannels] + mix[i * kOutputChannels + 1]) * 0.70710678f);
				peak = std::max(peak, std::abs(mono[i]));
			}
			for (size_t i = 0; i < mono.size(); ++i)
				b.samples[i] = int16_t(int64_t(mono[i]) * 32767 / peak);
		}
		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		if (g_output_stereo)
			b.header.dwBufferLength = DWORD(sizeof(b.samples));
		else
			b.header.dwBufferLength = DWORD(kSamples * sizeof(int16_t));
		MMRESULT result = waveOutPrepareHeader(g_output_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.output_errors;
			g_output_retry_at = mgr().now_ms() + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot prepare playback buffer (MMRESULT %u)", unsigned(result));
			close_output();
			return;
		}
		b.prepared = true;
		result = waveOutWrite(g_output_device, &b.header, sizeof(b.header));
		if (result != MMSYSERR_NOERROR)
		{
			++g_voice_trace_counters.output_errors;
			waveOutUnprepareHeader(g_output_device, &b.header, sizeof(b.header));
			b.prepared = false;
			g_output_retry_at = mgr().now_ms() + kDeviceRetryMs;
			::Msg("! [coop] voice: cannot play audio buffer (MMRESULT %u)", unsigned(result));
			close_output();
			return;
		}
		++g_voice_trace_counters.output_writes;
	}
	if (queued_sample_count() == 0)
		g_audio_queue_timing = false;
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
	return 0;
}

bool local_transmit_active()
{
	if (!g_enabled || !net::live() || !world_up() || !active_actor() || g_calibration_capture || g_self_loopback)
		return false;
	if (!input_focused())
		return false;
	if (g_immersive && !g_radio_key_blocked && held_radio() && action_down(kCOOP_RADIO_TALK, DIK_INSERT))
		return true;
	if (g_mode == 1)
		return !g_vad_blocked && mgr().now_ms() <= g_vad_speech_until;
	const int ptt_key = effective_ptt_key();
	return !g_ptt_blocked && ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
}

class CCC_VoiceDevices : public IConsole_Command
{
public:
	CCC_VoiceDevices(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { list_devices(); }
	void Info(TInfo& info) override { xr_strcpy(info, "list microphone and playback device indexes for coop_voice_input/output"); }
};
} // namespace

bool set_radio_events(bool emission, bool psi_storm)
{
	if (!mode().decides_world() && !mode().leads_level())
		return false;
	const rf::Event event = world_up() ? rf::strongest_event(emission, psi_storm) : rf::Event::None;
	if (event == g_radio_event)
		return true;
	g_radio_event = event;
	const u64 now = mgr().now_ms();
	for (PeerId peer = 0; peer < kMaxPeerSlots; ++peer)
	{
		TuningRecord& record = g_tuning_by_peer[peer];
		if (record.tuning.device == kNoId || now < record.seen || now - record.seen > rf::kStateLifeMs)
			continue;
		const u16 owner = speaker_avatar(peer);
		const rf::Kind kind = owned_radio(owner, record.tuning);
		if (kind == rf::Kind::None)
			continue;
		if (!rf::set_event(record.hop, event, now,
				radio_hop_seed(peer, record.tuning.device, record.hop.event_epoch + 1)))
			continue;
		if (event != rf::Event::None && kind == rf::Kind::Walkie)
			rf::advance(record.hop, now);
		publish_radio_state(peer, record);
	}
	return true;
}

u16 radio_tuned_frequency() { return g_local_tuning.frequency; }
u16 radio_effective_frequency() { return g_local_effective_frequency; }
int radio_event() { return int(g_local_radio_event); }

void install_server(Session& session)
{
	session.on(Msg::VoiceFrame, &host_on_frame);
	session.on(Msg::VoiceRadioState, &host_on_tuning);
}

void install_client(Endpoint& endpoint)
{
	endpoint.on(Msg::VoiceFrame, &client_on_frame);
	endpoint.on(Msg::VoiceRadioDelivery, &client_on_frame);
	endpoint.on(Msg::VoiceRadioSync, &client_on_tuning_sync);
}

void register_console()
{
	CMD4(CCC_Integer, "coop_voice", &g_enabled, 0, 1);
	CMD4(CCC_Integer, "coop_voice_key", &g_ptt_key, 1, 255);
	CMD4(CCC_Integer, "coop_voice_volume", &g_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_mic_volume", &g_mic_volume, 0, 200);
	CMD4(CCC_Integer, "coop_voice_rnnoise", &g_rnnoise, 0, 1);
	CMD4(CCC_Integer, "coop_voice_immersive", &g_immersive, 0, 1);
	CMD4(CCC_Integer, "coop_voice_occlusion", &g_occlusion, 0, 1);
	CMD4(CCC_Integer, "coop_voice_radio_volume", &g_radio_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_radio_noise", &g_radio_noise, 0, 100);
	CMD4(CCC_Integer, "coop_voice_normal_db", &g_normal_db, -55, -5);
	CMD4(CCC_Integer, "coop_voice_noise_floor_db", &g_noise_floor_db, -90, -30);
	CMD4(CCC_Integer, "coop_voice_mode", &g_mode, 0, 1);
	CMD4(CCC_Integer, "coop_voice_threshold", &g_threshold, 0, 10000);
	CMD4(CCC_Integer, "coop_voice_input", &g_input_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_output", &g_output_index, -1, 255);
	CMD4(CCC_Integer, "coop_voice_loopback", &g_self_loopback, 0, 1);
	// Keep the old saved console variable as an alias; the options page now uses coop_voice_loopback.
	CMD4(CCC_Integer, "coop_voice_test", &g_self_loopback, 0, 1);
	CMD4(CCC_Integer, "coop_voice_trace", &g_voice_trace, 0, 1);
	static CCC_VoiceDevices devices("coop_voice_devices");
	Console->AddCommand(&devices);
}

void frame()
{
	observe_world_lifecycle();
	log_voice_trace(mgr().now_ms());
	advance_radio_hops();
	if (!g_enabled || (mode().actor_is_player() && !active_actor()) ||
		((!net::live() || !world_up()) && !g_self_loopback && !g_calibration_capture) ||
		(!mode().actor_is_player() && !g_self_loopback && !g_calibration_capture))
	{
		update_local_tuning(net::live() && world_up() && mode().actor_is_player());
		close_capture();
		g_audio_by_peer.clear();
		g_radio_key_live = false;
		g_radio_panel_request = false;
		g_radio_key_blocked = action_down(kCOOP_RADIO_TALK, DIK_INSERT);
		g_ptt_blocked = pInput && pInput->iGetAsyncKeyState(effective_ptt_key());
		g_panel_key_was_down = radio_panel_key_down();
		g_speaking_until.clear();
		g_audio_queue_timing = false;
		clear_reverb();
		if (g_voice_world_ready)
			close_output();
		return;
	}
	capture_frame();
	playback_frame();
	if (g_output_device && mgr().now_ms() - g_last_audio_at > kOutputIdleMs && !g_reverb_processor.has_tail())
		close_output();
}

bool is_peer_speaking(PeerId peer)
{
	if (peer == kInvalidPeer)
		return false;
	if (peer == mgr().self() && local_transmit_active())
		return true;
	const auto it = g_speaking_until.find(peer);
	return it != g_speaking_until.end() && it->second >= mgr().now_ms();
}

bool is_peer_radio_speaking(PeerId peer)
{
	const auto it = g_audio_by_peer.find(peer);
	return it != g_audio_by_peer.end() && it->second.radio_at != 0 &&
		mgr().now_ms() - it->second.radio_at <= kSpeakingHoldMs;
}

bool is_speaking(u16 avatar)
{
	if (avatar == local_avatar_id())
		return is_peer_speaking(mgr().self());
	PeerId peer = world::avatar_peer(avatar);
	if (peer == kInvalidPeer && avatar == 0 && mode().decides_world())
		peer = mgr().self();
	return is_peer_speaking(peer);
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

void reset_world()
{
	g_radio_steps = 0;
	g_radio_steps_item = kNoId;
	close_capture();
	close_output();
	g_audio_by_peer.clear();
	g_tuning_by_peer.fill({});
	g_radio_event = rf::Event::None;
	g_local_tuning = {};
	g_local_effective_frequency = 0;
	g_local_routing_revision = 0;
	g_local_event_epoch = 0;
	g_local_radio_event = rf::Event::None;
	g_local_radio_item = kNoId;
	g_tuning_reporter.invalidate();
	g_radio_rx_until = 0;
	g_radio_rx_quality = -1;
	g_radio_key_live = false;
	g_radio_panel_request = false;
	g_radio_key_blocked = action_down(kCOOP_RADIO_TALK, DIK_INSERT);
	g_ptt_blocked = pInput && pInput->iGetAsyncKeyState(effective_ptt_key());
	g_panel_key_was_down = radio_panel_key_down();
	g_calibration_capture = false;
	g_speech_envelope = 0.f;
	g_mic_db = -96;
	g_player_volumes.clear();
	g_audio_queue_timing = false;
	clear_reverb();
	g_voice_lifecycle.clear();
	g_voice_world_ready = false;
	g_voice_trace_peers.fill({});
	g_voice_trace_counters = {};
	g_voice_trace_next = 0;
	g_voice_trace_epoch_drops = 0;
	g_voice_trace_radio_rate_drops = 0;
	g_rx_frames = g_tx_frames = g_range_drops = g_bad_frames = 0;
	g_last_audio_at = 0;
	g_input_retry_at = g_output_retry_at = 0;
	g_rnnoise_fallback_logged = false;
	g_last_mode = g_mode;
	g_vad_speech_until = 0;
	g_vad_started = 0;
	g_vad_blocked = false;
	g_speaking_until.clear();
}

void reset()
{
	reset_world();
	// Other players keep their receive history for this stream until the connection ends.
	g_last_sequence.clear();
	g_input_sequences.clear();
	g_tx_sequence = 0;
	if (++g_voice_stream_generation == 0)
		++g_voice_stream_generation;
}

int player_volume(PeerId peer)
{
	const auto it = g_player_volumes.find(peer);
	return it == g_player_volumes.end() ? 100 : it->second;
}

bool set_player_volume(PeerId peer, int volume)
{
	if (peer >= kMaxPeerSlots || volume < 0 || volume > 200)
		return false;
	g_player_volumes[peer] = u8(volume);
	return true;
}

void on_peer_left(PeerId peer)
{
	if (peer < kMaxPeerSlots)
		g_tuning_by_peer[peer] = {};
	g_audio_by_peer.erase(peer);
	g_last_sequence.erase(peer);
	g_input_sequences.erase(peer);
	g_player_volumes.erase(peer);
	g_speaking_until.erase(peer);
}

bool tune_radio(u16 item, u16 frequency)
{
	if (item != kNoId)
	{
		const auto* actor = active_actor();
		const auto* device = actor ? world::object_here(item) : nullptr;
		const auto* equipped = actor ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
		if (!g_enabled || !g_immersive || !device || device->H_Parent() != actor ||
			!equipped || equipped->object_id() != item)
			return false;
		const LPCSTR section = device->cNameSect().c_str();
		if (!device_frequency_valid(section, device_kind(section), frequency))
			return false;
	}
	else if (frequency != 0)
		return false;
	const u16 host_item = item == kNoId ? kNoId : join::to_host(item);
	if (item != kNoId && host_item == kNoId)
		return false;
	if (host_item == g_local_tuning.device && frequency == g_local_tuning.frequency)
		return true;
	if (++g_tuning_sequence == 0)
		++g_tuning_sequence;
	g_local_tuning = {host_item, frequency, g_tuning_sequence};
	g_local_radio_item = item;
	g_local_effective_frequency = 0;
	g_local_routing_revision = 0;
	g_local_event_epoch = 0;
	g_local_radio_event = rf::Event::None;
	g_radio_rx_until = 0;
	g_radio_rx_quality = -1;
	invalidate_radio_playout();
	return true;
}

bool take_radio_panel_request()
{
	return std::exchange(g_radio_panel_request, false);
}

bool radio_wheel(int direction)
{
	if (!direction || !g_enabled || !g_immersive || !net::live() || !world_up() || !input_focused())
		return false;
	const auto* device = held_detector();
	if (!device ||
		device_kind(device->cNameSect().c_str()) != rf::Kind::Walkie)
		return false;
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
		return 0;
	const auto item = std::exchange(g_radio_steps_item, kNoId);
	const auto* device = held_detector();
	return device && device->ID() == item ? steps : 0;
}

bool radio_transmitting() { return g_radio_key_live && local_transmit_active(); }
int radio_signal() { return g_radio_rx_until > mgr().now_ms() ? g_radio_rx_quality : -1; }
int microphone_db() { return g_mic_db; }
int speech_range() { return int(std::lround(g_immersive ? rf::range(rf::quantize(g_speech_envelope)) : rf::kLegacyRange)); }
void set_calibration_capture(bool active) { g_calibration_capture = active; }

void print_status()
{
	const int ptt_key = effective_ptt_key();
	const bool key_down = pInput && ptt_key > 0 && pInput->iGetAsyncKeyState(ptt_key);
	::Msg("[coop]   voice: %s, mode %s, PTT key %d (%s), indicator %s, mic gain %d%%, self loopback %s%s, tx %llu frames, rx %llu frames, nearby drops %llu, malformed %llu",
	    g_enabled ? "enabled" : "disabled", g_mode == 1 ? "VAD" : "PTT", ptt_key, key_down ? "down" : "up",
	    local_transmit_active() ? "on" : "off", g_mic_volume, g_self_loopback ? "on" : "off",
	    g_vad_blocked ? " (VAD blocked)" : "",
	    g_tx_frames, g_rx_frames, g_range_drops, g_bad_frames);
	::Msg("[coop]   voice processing: global gain %dx, RNNoise %s%s", kVoiceGlobalGain, g_rnnoise ? "on" : "off",
	    g_rnnoise && g_capture_rate != kRnnoiseRate ? " (not active for current capture device)" : "");
}
} // namespace voice
} // namespace coop
