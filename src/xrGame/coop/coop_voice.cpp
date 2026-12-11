// Proximity voice uses one capture, validation and playback path for every player.
#include "stdafx.h"
#include "coop_voice.h"
#include "xrCoop/coop_voice_rules.h"
#include "xrCoop/coop_voice_reverb.h"
#include "xrCoop/coop_hash.h"
#include "xrCoop/coop_mode.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_players.h"
#include "coop_net.h"
#include "coop_world.h"
#include "CustomDetector.h"
#include "CustomZone.h"
#include "inventory.h"
#include "inventory_item.h"
#include "xrServerEntities/xrServer_Objects_ALife_Items.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/xr_input.h"
#include "../../xrEngine/GameMtlLib.h"
#include "../../xrSound/Sound.h"
#include "Level.h"
#include "Actor.h"
#include "MainMenu.h"
#include "xr_level_controller.h"
#include <mmsystem.h>
#include <array>
#include <cstring>
#include <utility>

namespace coop
{
namespace voice
{
namespace
{
constexpr u64 kDeviceRetryMs = 3000;
constexpr u64 kPositionFreshMs = 500;
constexpr u64 kAcousticSampleMs = 125;
constexpr u64 kOutdoorSampleMs = 750;
constexpr float kOutdoorMovement = 1.25f;
constexpr float kVoiceHeight = 1.55f;
constexpr float kReverbSendScale = 0.72f;
constexpr size_t kStereoChannels = 2;
static_assert(kRate == voice_reverb::kSampleRate && kSamples == voice_reverb::kFrameSamples);
int g_enabled = 1, g_muted = 0, g_volume = 100, g_mode = 0, g_threshold = 650;
int g_input_index = -1, g_output_index = -1, g_self_loopback = 0;
int g_open_input_index = -2, g_open_output_index = -2;
int g_reverb_enabled = 1, g_previous_reverb = 1;
int g_occlusion = 1, g_radio_volume = 100, g_radio_noise = 65;
int g_normal_db = -30, g_noise_floor_db = -58, g_whisper_db = -96, g_shout_db = -96;
int g_mic_db = -96;
u64 g_mic_sample_at = 0;
float g_speech_envelope = 0.f;
bool g_calibrating = false;
bool g_radio_key_live = false, g_panel_key_down = false, g_radio_panel_request = false;
int g_radio_steps = 0;
u16 g_radio_steps_item = kNoId;
int g_radio_rx_quality = -1;
u64 g_radio_rx_until = 0;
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

struct RadioRecord
{
	rf::Tuning tuning;
	rf::HopState hop;
	u16 owner = kNoId;
	u64 seen = 0;
	u64 environment_due = 0;
	u8 interference = 0;
	u8 radiation = 0;
	rf::RfTier tier = rf::RfTier::Stock;
};

std::array<RadioRecord, kMaxPeerSlots> g_radio_by_peer;
xr_vector<CObject*> g_nearby_zones;
rf::Event g_radio_event = rf::Event::None;
rf::Tuning g_radio_tuning;
rf::TuningReporter g_tuning_reporter;
rf::TuningSync g_radio_route;
u16 g_local_radio_item = kNoId;
u32 g_tuning_sequence = 0;

struct AcousticSample
{
	u64 sampled_at = 0;
	u32 id = 0;
	bool sampled = false;
	bool valid = false;
	voice_reverb::EnvironmentGate gate;

	bool due(u64 now) const { return !sampled || now < sampled_at || now - sampled_at >= kAcousticSampleMs; }
	bool indoor() const { return valid && voice_reverb::is_indoor_environment(id); }

	void sample(const Fvector& position, u64 now, SoundEnvironmentSample& result)
	{
		sampled = true;
		sampled_at = now;
		valid = sample_sound_environment(position, result);
		id = valid ? voice_reverb::environment_id(result.id, result.name) : 0;
	}
};

struct SourceAcoustics
{
	u16 character = kNoId;
	AcousticSample environment;
	u64 occlusion_due = 0;
	float occlusion = 1.f;
	float target_occlusion = 1.f;
};

struct OutdoorReflections
{
	Fvector position{};
	u64 sampled_at = 0;
	float nearest = voice_reverb::kOutdoorReflectionRange;
	voice_reverb::Parameters parameters{};
	bool sampled = false;
};

AcousticSample g_listener_environment;
std::array<SourceAcoustics, kMaxPeerSlots> g_source_environments;
OutdoorReflections g_outdoor_reflections;
const voice_reverb::AcousticProfile* g_acoustic_profile = nullptr;
voice_reverb::Parameters g_reverb_parameters;
voice_reverb::Processor g_reverb;
float g_listener_reverb_send = 0.f;
bool g_have_indoor_parameters = false;
u32 g_audio_world_generation = 0;
u32 g_audio_world_epoch = 0;
u64 g_reverb_blocks = 0;
bool g_output_stereo = false;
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
	std::array<int16_t, kSamples * kStereoChannels> samples{};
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
	g_output_stereo = false;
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
	format.nChannels = g_reverb_enabled ? WORD(kStereoChannels) : 1;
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
	MMRESULT result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
	if (result != MMSYSERR_NOERROR && format.nChannels == kStereoChannels)
	{
		g_output_device = nullptr;
		format.nChannels = 1;
		format.nBlockAlign = format.wBitsPerSample / 8;
		format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
		result = waveOutOpen(&g_output_device, output_device_id(), &format, 0, 0, CALLBACK_NULL);
	}
	if (result != MMSYSERR_NOERROR)
	{
		g_output_device = nullptr;
		g_output_retry_at = now + kDeviceRetryMs;
		::Msg("! [coop] voice: cannot open playback device %d (MMRESULT %u)", g_output_index, u32(result));
		g_output_error = true;
		return false;
	}
	g_open_output_index = g_output_index;
	g_output_stereo = format.nChannels == kStereoChannels;
	g_output_retry_at = 0;
	g_output_error = false;
	return true;
}

void clear_reverb()
{
	if (!g_listener_environment.sampled && !g_reverb.has_tail())
		return;
	g_listener_environment = {};
	g_source_environments.fill({});
	g_outdoor_reflections = {};
	g_acoustic_profile = nullptr;
	g_reverb_parameters = {};
	g_reverb.clear();
	g_listener_reverb_send = 0.f;
	g_have_indoor_parameters = false;
}

void reset_radio_world()
{
	g_radio_tuning = {};
	g_radio_route = {};
	g_tuning_reporter.invalidate();
	g_local_radio_item = kNoId;
	g_radio_rx_quality = -1;
	g_radio_rx_until = 0;
	g_radio_steps = 0;
	g_radio_steps_item = kNoId;
	g_radio_panel_request = false;
	g_calibrating = false;
	g_mic_sample_at = 0;
	g_radio_by_peer.fill({});
	g_radio_event = rf::Event::None;
}

void observe_audio_world()
{
	const u32 generation = join::world_generation();
	const u32 epoch = mgr().session().world_epoch();
	if (generation == g_audio_world_generation && epoch == g_audio_world_epoch)
		return;
	g_audio_world_generation = generation;
	g_audio_world_epoch = epoch;
	reset_radio_world();
	g_source_environments.fill({});
	close_output();
	g_mixer.clear_audio();
	g_last_audio_at = 0;
	clear_reverb();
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
void sample_listener(const Fvector& listener, u64 now)
{
	auto& sample = g_listener_environment;
	if (!sample.due(now))
		return;

	SoundEnvironmentSample environment;
	sample.sample(listener, now, environment);
	g_listener_reverb_send = sample.gate.update(sample.indoor(), sample.valid, now);
	if (sample.valid && !g_acoustic_profile)
		g_acoustic_profile = &voice_reverb::acoustic_profile(Level().name().c_str());
	if (sample.indoor())
	{
		g_outdoor_reflections = {};
		const auto target = voice_reverb::parameters(sample.id, environment.room, environment.reverb,
			environment.decay_time, environment.room_hf, environment.decay_hf_ratio,
			environment.density, environment.diffusion, environment.reflections,
			environment.reflections_delay, environment.reverb_delay, *g_acoustic_profile);
		g_reverb_parameters = g_have_indoor_parameters ?
			voice_reverb::blend(g_reverb_parameters, target, 0.2f) : target;
		g_have_indoor_parameters = true;
	}
	else if (g_listener_reverb_send <= 0.f && !g_reverb.has_tail())
	{
		g_have_indoor_parameters = false;
		g_reverb_parameters = g_outdoor_reflections.parameters;
	}
}

bool sample_outdoor(const Fvector& listener, u64 now)
{
	if (!g_listener_environment.valid || g_listener_environment.indoor() || g_listener_reverb_send > 0.f)
		return false;

	auto& outdoor = g_outdoor_reflections;
	const bool moved = !outdoor.sampled ||
		distance_squared(&listener.x, &outdoor.position.x) >= kOutdoorMovement * kOutdoorMovement;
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
			const auto& triangle = space.GetStaticTris()[hit.element];
			const auto* material = GMLib.GetMaterialByIdx(u16(triangle.material));
			if (material && voice_reverb::outdoor_reflective_surface(
				material->Flags.test(SGameMtl::flPassable), material->fSndOcclusionFactor))
				nearest = std::min(nearest, hit.range);
		}
		outdoor.parameters = voice_reverb::outdoor_parameters(nearest, *g_acoustic_profile);
		outdoor.position = listener;
		outdoor.sampled_at = now;
		outdoor.nearest = nearest;
		outdoor.sampled = true;
	}
	if (outdoor.parameters.wet <= 0.f)
		return false;
	g_have_indoor_parameters = false;
	g_reverb_parameters = outdoor.parameters;
	return true;
}

SourceAcoustics& source_acoustics(PeerId peer, u16 speaker)
{
	auto& source = g_source_environments[peer];
	if (source.character != speaker)
	{
		source = {};
		source.character = speaker;
	}
	return source;
}

float reverb_send_for(PeerId peer, const Audio& audio, Fvector listener, u64 now)
{
	listener.y += kVoiceHeight;
	sample_listener(listener, now);
	const bool outside = sample_outdoor(listener, now);
	auto& source = source_acoustics(peer, audio.speaker);
	auto& environment = source.environment;
	if (environment.due(now))
	{
		Fvector position;
		position.set(audio.pos[0], audio.pos[1] + kVoiceHeight, audio.pos[2]);
		SoundEnvironmentSample value;
		environment.sample(position, now, value);
	}
	const float indoor = environment.gate.update(environment.indoor(), environment.valid, now);
	const float send = outside && environment.valid && !environment.indoor() ?
		1.f - indoor : indoor * g_listener_reverb_send;
	return send * kReverbSendScale;
}

float voice_occlusion(const Fvector& listener, const Fvector& source)
{
	constexpr float minimum = 0.15f;
	Fvector direction;
	direction.sub(source, listener);
	const float distance = direction.magnitude();
	if (distance < 0.05f || !Sound || !Sound->is_ready())
		return 1.f;
	const float transmission = clampr(Sound->get_occlusion_to(listener, source), minimum, 1.f);
	if (transmission < 0.9f)
		return transmission;
	direction.div(distance);
	auto& space = Level().ObjectSpace;
	collide::rq_result hit;
	if (!space.RayPick(listener, direction, distance, collide::rqtStatic, hit, nullptr) || hit.O || hit.element < 0)
		return transmission;
	const auto* material = GMLib.GetMaterialByIdx(u16(space.GetStaticTris()[hit.element].material));
	if (!material || material->Flags.test(SGameMtl::flPassable))
		return transmission;
	return std::min(transmission, clampr(material->fSndOcclusionFactor, minimum, 1.f));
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

rf::Kind device_kind(LPCSTR section)
{
	const int kind = READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_radio", 0);
	if (kind == int(rf::Kind::Rf) || kind == int(rf::Kind::Walkie))
		return rf::Kind(kind);
	return rf::Kind::None;
}

bool valid_frequency(LPCSTR section, rf::Kind kind, u16 frequency)
{
	if (!rf::frequency_valid(frequency) || kind == rf::Kind::None)
		return false;
	if (kind == rf::Kind::Walkie)
		return true;
	return frequency >= READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_rf_min", rf::kMinFrequency) &&
		frequency <= READ_IF_EXISTS(pSettings, r_s32, section, "coop_voice_rf_max", rf::kMaxFrequency);
}

rf::Kind owned_radio(u16 owner, const rf::Tuning& tuning, const CSE_ALifeInventoryItem** rf_device = nullptr)
{
	const auto* item = world::server_entity(tuning.device);
	if (!item || owner == kNoId || item->ID_Parent != owner)
		return rf::Kind::None;
	const LPCSTR section = item->s_name.c_str();
	const auto kind = device_kind(section);
	if (!valid_frequency(section, kind, tuning.frequency))
		return rf::Kind::None;
	if (kind == rf::Kind::Rf)
	{
		const auto* detector = smart_cast<const CSE_ALifeInventoryItem*>(item);
		const float minimum = READ_IF_EXISTS(pSettings, r_float, section, "power_critical", 0.f);
		if (!detector || detector->m_fCondition < minimum)
			return rf::Kind::None;
		if (rf_device)
			*rf_device = detector;
	}
	return kind;
}

rf::RfTier rf_upgrade_tier(const CSE_ALifeInventoryItem& detector)
{
	static const shared_str antenna("up_firsta_coop_rf");
	static const shared_str amplifier("up_firstc_coop_rf");
	static const shared_str calibrated("up_firste_coop_rf");
	const auto& upgrades = detector.m_upgrades;
	if (std::find(upgrades.begin(), upgrades.end(), calibrated) != upgrades.end())
		return rf::RfTier::Calibrated;
	if (std::find(upgrades.begin(), upgrades.end(), amplifier) != upgrades.end())
		return rf::RfTier::Amplifier;
	if (std::find(upgrades.begin(), upgrades.end(), antenna) != upgrades.end())
		return rf::RfTier::Antenna;
	return rf::RfTier::Stock;
}

void sample_radio_environment(RadioRecord& state, const Fvector& point)
{
	Level().ObjectSpace.GetNearest(g_nearby_zones, point, rf::kElectroRange, nullptr);
	float quality = 1.f;
	float radiation = 0.f;
	for (CObject* object : g_nearby_zones)
	{
		auto* zone = smart_cast<CCustomZone*>(object);
		if (!zone || !zone->IsEnabled())
			continue;
		if (zone->GetHitType() == ALife::eHitTypeShock)
		{
			const float pulse = zone->ZoneState() == CCustomZone::eZoneStateBlowout ? 1.3f : 1.f;
			quality *= 1.f - std::min(1.f, rf::electro(point.distance_to(zone->Position())) * pulse);
		}
		else if (zone->GetHitType() == ALife::eHitTypeRadiation)
		{
			float distance = 0.f, radius = 0.f;
			zone->CalcDistanceTo(point, distance, radius);
			if (zone->effective_radius(radius) > 0.f)
				radiation = std::max(radiation, zone->Power(distance, radius));
		}
	}
	state.interference = rf::quantize(1.f - quality);
	state.radiation = rf::radiation_level(radiation);
}

rf::Radio radio_of(RadioRecord& state, u16 owner, const Fvector& pos)
{
	const u64 now = mgr().now_ms();
	if (state.owner != owner || state.tuning.device == kNoId || now - state.seen > rf::kStateLifeMs ||
		!world::alive(world::find_owner(owner)))
		return {};
	const CSE_ALifeInventoryItem* detector = nullptr;
	const auto kind = owned_radio(owner, state.tuning, &detector);
	if (kind == rf::Kind::None)
		return {};
	if (now >= state.environment_due)
	{
		sample_radio_environment(state, pos);
		state.tier = detector ? rf_upgrade_tier(*detector) : rf::RfTier::Stock;
		state.environment_due = now + kAcousticSampleMs;
	}
	return {kind, state.hop.effective_frequency, state.hop.routing_revision,
		rf::combine_interference(state.interference, state.hop.event), state.radiation, state.tier};
}

void publish_radio_state(PeerId peer, RadioRecord& state)
{
	const rf::TuningSync snapshot{state.tuning.device, state.tuning.frequency, state.hop.effective_frequency,
		state.tuning.revision, state.hop.routing_revision, state.hop.event_epoch, state.hop.event};
	Writer packet(24);
	snapshot.write(packet);
	net::host_send(peer, Msg::VoiceRadioSync, packet);
	if (mode().decides_world())
		return;
	Fvector pos;
	const auto radio = position_of(peer, pos) ? radio_of(state, state.owner, pos) : rf::Radio{};
	Writer report(16);
	report.u8(0);
	report.u32(peer);
	radio.write(report);
	net::client_send(Msg::VoiceRadioTrunk, report);
}

void apply_radio_event(PeerId peer, RadioRecord& state, rf::Kind kind, u64 now)
{
	const u32 seed = (peer + 1) * 0x9e3779b9u ^ state.tuning.device ^ state.tuning.revision;
	rf::set_event(state.hop, g_radio_event, now, seed);
	if (kind == rf::Kind::Walkie)
		rf::advance(state.hop, now);
}

void on_radio_tuning(PeerId from, Reader& r)
{
	rf::Tuning intent;
	if (from >= kMaxPeerSlots || !world_up() || !mode().leads_level() || mode().where(from) != Where::Here ||
		!intent.read(r))
		return;
	const u16 owner = character_of(from);
	const auto kind = owned_radio(owner, intent);
	if (owner == kNoId || (intent.device != kNoId && kind == rf::Kind::None))
		return;
	auto& state = g_radio_by_peer[from];
	const u64 now = mgr().now_ms();
	const bool owner_changed = state.owner != owner || now - state.seen > rf::kStateLifeMs;
	if (!owner_changed && state.tuning.revision)
	{
		const s32 age = s32(intent.revision - state.tuning.revision);
		if (age < 0 || (age == 0 && (state.tuning.device != intent.device || state.tuning.frequency != intent.frequency)))
			return;
	}
	if (owner_changed || state.tuning.device != intent.device)
	{
		rf::reset_device(state.hop);
		state.environment_due = 0;
	}
	state.owner = owner;
	state.tuning = intent;
	state.seen = now;
	if (intent.device != kNoId)
	{
		rf::set_tuned(state.hop, intent.frequency);
		apply_radio_event(from, state, kind, now);
	}
	publish_radio_state(from, state);
}

void clear_radio_playout()
{
	g_radio_rx_quality = -1;
	g_radio_rx_until = 0;
	g_last_audio_at = 0;
	g_mixer.clear_audio();
	close_output();
}

void on_radio_sync(PeerId from, Reader& r)
{
	rf::TuningSync route;
	if (from != kHostPeer || !world_up() || !mode().actor_is_player() || !route.read(r) ||
		route.device != g_radio_tuning.device || route.intent_revision != g_radio_tuning.revision ||
		route.tuned_frequency != g_radio_tuning.frequency)
		return;
	const s32 age = s32(route.routing_revision - g_radio_route.routing_revision);
	if (g_radio_route.routing_revision && age < 0)
		return;
	if (route.routing_revision != g_radio_route.routing_revision || route.effective_frequency != g_radio_route.effective_frequency)
		clear_radio_playout();
	g_radio_route = route;
	g_tuning_reporter.acknowledge(route.intent_revision, mgr().now_ms());
}

void on_frame_from_player(PeerId from, Reader& r)
{
	// Relay does not inherit the decider machine's personal enable/mute/device settings.
	if (from >= kMaxPeerSlots || !mode().leads_level() || !world_up() || mode().where(from) != Where::Here)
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
	if (!frame.read(r) || !(frame.paths & rf::Acoustic) || frame.map != map_stamp())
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
	auto& tx_state = g_radio_by_peer[from];
	const auto tx = (frame.paths & rf::RadioPath) && tx_state.hop.routing_revision == frame.radio_revision ?
		radio_of(tx_state, audio.speaker, source) : rf::Radio{};
	const float radius = rf::range(frame.speech);
	const auto relay = [&](PeerId to)
	{
		Fvector listener;
		if (to >= kMaxPeerSlots || mode().where(to) != Where::Here || !position_of(to, listener))
			return;
		const auto rx = to != from && tx.kind != rf::Kind::None ?
			radio_of(g_radio_by_peer[to], character_of(to), listener) : rf::Radio{};
		const float distance = source.distance_to(listener);
		audio.frame.paths = rf::paths(distance, radius, true, tx, rx);
		audio.quality = (audio.frame.paths & rf::RadioPath) ? rf::quantize(rf::signal(distance, tx, rx, true)) : 0;
		if (!audio.quality)
			audio.frame.paths &= ~rf::RadioPath;
		if (!audio.frame.paths)
			return;
		const bool radio = (audio.frame.paths & rf::RadioPath) != 0;
		audio.kind = radio ? rx.kind : rf::Kind::None;
		audio.radiation = radio ? std::max(tx.radiation, rx.radiation) : 0;
		audio.frequency = radio ? rx.frequency : 0;
		audio.frame.radio_revision = radio ? rx.revision : 0;
		Writer out(kSamples + 40);
		audio.write(out);
		net::host_send(to, Msg::VoiceAudio, out, Lane::Unreliable);
	};
	mgr().session().for_each_joined([&](const PeerInfo& peer)
	{
		if (peer.id != kHostPeer && peer.plays)
			relay(peer.id);
	});
	if (mode().actor_is_player() && mgr().session().local())
		relay(kHostPeer);

	if (tx.kind == rf::Kind::Walkie && !mode().decides_world())
	{
		Writer packet(kSamples + 36);
		packet.u8(1);
		packet.u32(from);
		tx.write(packet);
		packet.u16(audio.speaker);
		frame.write(packet);
		net::client_send(Msg::VoiceRadioTrunk, packet, Lane::Unreliable);
	}
}

void receive_audio(PeerId from, Reader& r, bool cross_map)
{
	if (from != kHostPeer || !g_enabled || !net::live() || !world_up() || !mode().actor_is_player())
	{
		return;
	}
	const PeerId remote = cross_map ? r.u32() : kInvalidPeer;
	Audio audio;
	if (!audio.read(r))
	{
		++g_bad_frames;
		return;
	}
	observe_audio_world();
	const u32 map = map_stamp();
	const u16 local = cross_map ? kNoId : join::to_local(audio.speaker);
	const bool self = !cross_map && local == 0;
	const PeerId peer = cross_map ? remote : (self ? mgr().self() : world::avatar_peer(local));
	if (peer >= kMaxPeerSlots)
		return;
	if (cross_map)
	{
		if (remote == mgr().self() || mode().where(remote) != Where::Away ||
			audio.frame.paths != rf::RadioPath || audio.kind != rf::Kind::Walkie)
			return;
		audio.frame.map = map;
	}
	else if (audio.frame.map != map || mode().where(peer) != Where::Here || (!self && !world::is_player_proxy(local)))
	{
		return;
	}
	Fvector listener;
	if (!local_actor_position(listener))
	{
		return;
	}
	const u64 now = mgr().now_ms();
	const bool acoustic = (audio.frame.paths & rf::Acoustic) != 0;
	const bool radio = !self && (audio.frame.paths & rf::RadioPath) && g_radio_tuning.device != kNoId &&
		audio.frequency == g_radio_route.effective_frequency && audio.frame.radio_revision == g_radio_route.routing_revision;
	if (!acoustic && !radio)
		return;

	float proximity = 0.f, filter = 1.f;
	if (acoustic)
	{
		const float distance = std::sqrt(distance_squared(audio.pos, &listener.x));
		const float radius = rf::range(audio.frame.speech);
		float transmission = 1.f;
		if (!self && g_occlusion && distance < radius)
		{
			auto& source = source_acoustics(peer, audio.speaker);
			if (now >= source.occlusion_due)
			{
				Fvector ears = listener, mouth;
				ears.y += kVoiceHeight;
				mouth.set(audio.pos[0], audio.pos[1] + kVoiceHeight, audio.pos[2]);
				source.target_occlusion = voice_occlusion(ears, mouth);
				if (source.occlusion_due == 0)
					source.occlusion = source.target_occlusion;
				source.occlusion_due = now + kAcousticSampleMs;
			}
			source.occlusion += (source.target_occlusion - source.occlusion) * 0.3f;
			transmission = source.occlusion;
			filter = 0.08f + 0.92f * transmission;
		}
		proximity = self ? 1.f : rf::attenuation(distance, rf::occluded_range(radius, transmission)) * transmission;
	}
	const float volume = float(g_volume) / 100.f;
	const float radio_volume = radio ? volume * float(g_radio_volume) / 100.f *
		rf::radio_gain(float(audio.quality) / 255.f, proximity) : 0.f;
	float reverb_send = 0.f;
	if (g_reverb_enabled && !self && !g_mixer.muted(local))
	{
		if (proximity > 0.f)
			reverb_send = reverb_send_for(peer, audio, listener, now);
		else if (radio)
		{
			listener.y += kVoiceHeight;
			sample_listener(listener, now);
			reverb_send = (sample_outdoor(listener, now) ? 1.f : g_listener_reverb_send) * kReverbSendScale;
		}
	}
	const Mixer::RadioMix mix{radio_volume, float(g_radio_noise) / 100.f, filter};
	if (g_mixer.enqueue(audio, local, map, now, proximity * volume, self, g_self_loopback != 0, reverb_send, mix))
	{
		++g_rx_frames;
		g_last_audio_at = now;
		if (radio)
		{
			g_radio_rx_quality = int(audio.quality) * 100 / 255;
			g_radio_rx_until = now + 1000;
		}
	}
}

void on_audio(PeerId from, Reader& r) { receive_audio(from, r, false); }
void on_radio_delivery(PeerId from, Reader& r) { receive_audio(from, r, true); }

CCustomDevice* held_detector()
{
	auto* actor = world_up() ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
	auto* item = actor && actor->g_Alive() ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
	auto* device = item ? item->cast_custom_device() : nullptr;
	if (!device || !device->IsAttachedToHUD())
		return nullptr;
	const auto state = device->GetState();
	return state == CHUDState::eIdle || state == CCustomDevice::eIdleZoom ? device : nullptr;
}

bool radio_key_down()
{
	auto* device = held_detector();
	const int bound = get_action_dik(kCOOP_RADIO_TALK, -1);
	return g_radio_route.effective_frequency && device && device->ID() == g_local_radio_item && device->IsWorking() &&
		pInput && pInput->iGetAsyncKeyState(bound > 0 ? bound : DIK_INSERT);
}

void update_local_radio(u64 now)
{
	if (g_radio_tuning.device != kNoId)
	{
		const auto* actor = smart_cast<CActor*>(Level().CurrentEntity());
		const auto* equipped = actor && actor->g_Alive() ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
		if (!equipped || equipped->object_id() != g_local_radio_item)
			tune_radio(kNoId, 0);
	}
	if (g_radio_tuning.device == kNoId && g_tuning_reporter.acknowledged_revision == g_radio_tuning.revision)
		return;
	if (!g_tuning_reporter.due(g_radio_tuning.revision, now))
		return;
	Writer packet(8);
	g_radio_tuning.write(packet);
	net::client_send(Msg::VoiceRadioState, packet);
	g_tuning_reporter.sent(g_radio_tuning.revision, now);
}

void update_radio_hops(u64 now)
{
	if (!world_up() || !mode().leads_level() || g_radio_event == rf::Event::None)
		return;
	for (PeerId peer = 0; peer < kMaxPeerSlots; ++peer)
	{
		auto& state = g_radio_by_peer[peer];
		if (state.tuning.device != kNoId && now - state.seen <= rf::kStateLifeMs &&
			mode().where(peer) == Where::Here && owned_radio(state.owner, state.tuning) == rf::Kind::Walkie &&
			rf::advance(state.hop, now))
			publish_radio_state(peer, state);
	}
}

void clear_capture_state()
{
	close_capture();
	g_vad.reset();
	g_last_tx = 0;
	g_speech_envelope = 0.f;
	g_mic_db = -96;
	g_mic_sample_at = 0;
	g_radio_key_live = false;
}
void capture_frame()
{
	const bool radio_key = !g_calibrating && radio_key_down();
	const bool allowed = capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(),
										 mode().actor_is_player(), focused(), g_mode == 1,
										 bound_key_down() || radio_key || g_calibrating);
	if (!allowed)
	{
		clear_capture_state();
		return;
	}
	if (!open_capture())
	{
		return;
	}
	g_radio_key_live = radio_key;
	for (size_t count = 0; count < 3; ++count)
	{
		CaptureBuffer& b = g_capture[g_capture_next];
		if (!(b.header.dwFlags & WHDR_DONE))
		{
			break;
		}
		if (b.header.dwBytesRecorded == sizeof(b.samples))
		{
			const u64 now = mgr().now_ms();
			u64 squares = 0;
			for (const int sample : b.samples)
				squares += u64(sample * sample);
			const float rms = std::sqrt(float(squares) / float(kSamples));
			const float db = clampr(20.f * std::log10(std::max(1.f, rms) / 32768.f), -96.f, 0.f);
			g_mic_db = int(std::lround(db));
			g_speech_envelope = rf::smooth(g_speech_envelope,
				rf::speech_level(db, g_noise_floor_db, g_whisper_db, g_normal_db, g_shout_db));
			if (g_calibrating)
				g_mic_sample_at = now;
			else if (radio_key || g_mode == 0 || g_vad.accepts(b.samples, now, g_threshold))
			{
				Frame frame;
				frame.map = map_stamp();
				frame.sequence = ++g_tx_sequence;
				frame.speech = rf::quantize(g_speech_envelope);
				if (radio_key)
				{
					frame.paths |= rf::RadioPath;
					frame.radio_revision = g_radio_route.routing_revision;
				}
				for (size_t i = 0; i < kSamples; ++i)
					frame.audio[i] = encode_mulaw(b.samples[i]);
				Writer payload(kSamples + 14);
				frame.write(payload);
				net::client_send(Msg::VoiceFrame, payload, Lane::Unreliable);
				++g_tx_frames;
				g_last_tx = now;
			}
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
	if (g_last_audio_at == 0 || (now - g_last_audio_at > kStreamIdleMs && !g_reverb.has_tail()))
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
		Pcm dry;
		ReverbSend send;
		const bool has_speech = g_mixer.mix(dry, now, g_reverb_enabled ? &send : nullptr);
		if (!has_speech && !g_reverb.has_tail())
			break;

		const size_t sample_count = g_output_stereo ? b.samples.size() : kSamples;
		if (g_reverb_enabled)
		{
			std::array<int32_t, kSamples * kStereoChannels> wet{};
			if (g_reverb_parameters.wet > 0.f || g_reverb.has_tail())
			{
				std::array<int32_t, kSamples * kStereoChannels> stereo_send;
				for (size_t i = 0; i < kSamples; ++i)
					stereo_send[i * 2] = stereo_send[i * 2 + 1] = send[i];
				g_reverb.process(stereo_send.data(), wet.data(), kSamples, g_reverb_parameters);
				if (g_reverb.has_tail())
					++g_reverb_blocks;
			}

			int32_t peak = 32767;
			std::array<int32_t, kSamples * kStereoChannels> mixed;
			for (size_t i = 0; i < kSamples; ++i)
			{
				if (g_output_stereo)
				{
					mixed[i * 2] = dry[i] + wet[i * 2];
					mixed[i * 2 + 1] = dry[i] + wet[i * 2 + 1];
				}
				else
					mixed[i] = dry[i] + (wet[i * 2] + wet[i * 2 + 1]) / 2;
			}
			for (size_t i = 0; i < sample_count; ++i)
				peak = std::max(peak, std::abs(mixed[i]));
			for (size_t i = 0; i < sample_count; ++i)
				b.samples[i] = int16_t(int64_t(mixed[i]) * 32767 / peak);
		}
		else
			std::copy(dry.begin(), dry.end(), b.samples.begin());

		b.header = WAVEHDR{};
		b.header.lpData = reinterpret_cast<LPSTR>(b.samples.data());
		b.header.dwBufferLength = DWORD(sample_count * sizeof(int16_t));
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
			clear_reverb();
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
	if (g_mode == 0 && !has_ptt_binding() && !g_radio_key_live)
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
	s.on(Msg::VoiceRadioState, &on_radio_tuning);
}
void install_client(Endpoint& e)
{
	e.on(Msg::VoiceAudio, &on_audio);
	e.on(Msg::VoiceRadioDelivery, &on_radio_delivery);
	e.on(Msg::VoiceRadioSync, &on_radio_sync);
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
	CMD4(CCC_Integer, "coop_voice_reverb", &g_reverb_enabled, 0, 1);
	CMD4(CCC_Integer, "coop_voice_occlusion", &g_occlusion, 0, 1);
	CMD4(CCC_Integer, "coop_voice_radio_volume", &g_radio_volume, 0, 100);
	CMD4(CCC_Integer, "coop_voice_radio_noise", &g_radio_noise, 0, 100);
	CMD4(CCC_Integer, "coop_voice_noise_floor_db", &g_noise_floor_db, -96, -30);
	CMD4(CCC_Integer, "coop_voice_whisper_db", &g_whisper_db, -96, 0);
	CMD4(CCC_Integer, "coop_voice_normal_db", &g_normal_db, -96, 0);
	CMD4(CCC_Integer, "coop_voice_shout_db", &g_shout_db, -96, 0);
}
void frame()
{
	observe_audio_world();
	const u64 now = mgr().now_ms();
	update_radio_hops(now);
	const bool panel = pInput && pInput->iGetAsyncKeyState(DIK_HOME);
	if (panel && !g_panel_key_down && world_up() && mode().actor_is_player() && focused())
		g_radio_panel_request = true;
	g_panel_key_down = panel;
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
	if (g_previous_output != g_output_index || g_previous_volume != g_volume ||
		g_previous_loopback != g_self_loopback || g_previous_reverb != g_reverb_enabled)
	{
		close_output();
		g_mixer.clear_audio();
		clear_reverb();
		g_previous_reverb = g_reverb_enabled;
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
		clear_reverb();
	}
	else
	{
		update_local_radio(now);
		capture_frame();
		if (g_reverb.has_tail())
		{
			Fvector listener;
			if (local_actor_position(listener))
			{
				listener.y += kVoiceHeight;
				sample_listener(listener, now);
			}
		}
		g_mixer.expire(mgr().now_ms());
		playback_frame();
	}
	refresh_revision();
}
bool is_local_speaking()
{
	return g_last_tx != 0 && mgr().now_ms() - g_last_tx < 100 &&
		   capture_allowed(g_enabled != 0, g_muted != 0, net::live() && world_up(), mode().actor_is_player(), focused(),
						   g_mode == 1, bound_key_down() || g_radio_key_live);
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
	g_reverb.clear();
	refresh_revision();
}
bool muted(u16 local)
{
	return g_mixer.muted(local);
}

bool tune_radio(u16 item, u16 frequency)
{
	if (item != kNoId)
	{
		const auto* actor = world_up() ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
		const auto* device = actor ? world::object_here(item) : nullptr;
		const auto* equipped = actor && actor->g_Alive() ? actor->inventory().ItemFromSlot(DETECTOR_SLOT) : nullptr;
		if (!g_enabled || !device || device->H_Parent() != actor || !equipped || equipped->object_id() != item)
			return false;
		const LPCSTR section = device->cNameSect().c_str();
		if (!valid_frequency(section, device_kind(section), frequency))
			return false;
	}
	else if (frequency != 0)
		return false;
	const u16 host_item = item == kNoId ? kNoId : join::to_host(item);
	if (item != kNoId && host_item == kNoId)
		return false;
	if (host_item == g_radio_tuning.device && frequency == g_radio_tuning.frequency)
		return true;
	rf::bump_revision(g_tuning_sequence);
	g_radio_tuning = {host_item, frequency, g_tuning_sequence};
	g_local_radio_item = item;
	g_radio_route = {};
	g_tuning_reporter.invalidate();
	clear_radio_playout();
	return true;
}

bool set_radio_events(bool emission, bool psi_storm)
{
	if (!world_up() || !mode().leads_level())
		return false;
	const auto event = rf::strongest_event(emission, psi_storm);
	if (event == g_radio_event)
		return true;
	g_radio_event = event;
	const u64 now = mgr().now_ms();
	for (PeerId peer = 0; peer < kMaxPeerSlots; ++peer)
	{
		auto& state = g_radio_by_peer[peer];
		if (state.tuning.device == kNoId || now - state.seen > rf::kStateLifeMs || mode().where(peer) != Where::Here)
			continue;
		const auto kind = owned_radio(state.owner, state.tuning);
		if (kind != rf::Kind::None)
		{
			apply_radio_event(peer, state, kind, now);
			publish_radio_state(peer, state);
		}
	}
	return true;
}

bool radio_wheel(int direction)
{
	if (!direction || !g_enabled || !net::live() || !world_up() || !mode().actor_is_player() || !focused())
		return false;
	const auto* device = held_detector();
	if (!device || device_kind(device->cNameSect().c_str()) != rf::Kind::Walkie)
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
	const u16 item = std::exchange(g_radio_steps_item, kNoId);
	const auto* device = held_detector();
	return device && device->ID() == item ? steps : 0;
}

bool take_radio_panel_request() { return std::exchange(g_radio_panel_request, false); }
bool radio_transmitting() { return g_radio_key_live && is_local_speaking(); }
int radio_signal() { return mgr().now_ms() < g_radio_rx_until ? g_radio_rx_quality : -1; }
u16 radio_tuned_frequency() { return g_radio_tuning.frequency; }
u16 radio_effective_frequency() { return g_radio_route.effective_frequency; }
int radio_event() { return int(g_radio_route.event); }
int microphone_db() { return g_mic_db; }
bool microphone_sample_live()
{
	return g_calibrating && g_mic_sample_at && mgr().now_ms() - g_mic_sample_at <= 300;
}
int speech_range() { return int(std::lround(rf::range(rf::quantize(g_speech_envelope)))); }

void set_calibration_capture(bool active)
{
	g_calibrating = active;
	g_mic_sample_at = 0;
	g_speech_envelope = 0.f;
}

bool apply_calibration(int floor_db, int whisper_db, int normal_db, int shout_db)
{
	if (!rf::calibration_valid(floor_db, whisper_db, normal_db, shout_db))
		return false;
	g_noise_floor_db = floor_db;
	g_whisper_db = whisper_db;
	g_normal_db = normal_db;
	g_shout_db = shout_db;
	g_threshold = rf::calibrated_voice_threshold(floor_db, whisper_db);
	return true;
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
	reset_radio_world();
	close_output();
	g_mixer.reset();
	clear_reverb();
	g_audio_world_generation = g_audio_world_epoch = 0;
	g_reverb_blocks = 0;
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
	::Msg("[coop]   voice reverb: %s map %s env %u wet %.3f decay %.3f predelay %.1f ms surface %.1f m blocks %llu",
		g_reverb_enabled ? "on" : "off", g_pGameLevel ? Level().name().c_str() : "-",
		g_listener_environment.id, g_reverb_parameters.wet, g_reverb_parameters.decay_seconds,
		g_reverb_parameters.predelay_samples * (1000.f / kRate), g_outdoor_reflections.nearest, g_reverb_blocks);
}
} // namespace voice
} // namespace coop
