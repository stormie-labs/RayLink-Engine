// Radios of the voice and the reach of a voice by its loudness: the kinds of radio a player can hold, the frequency hops of an
// emission or a psi storm, who hears whom on which path (through the air, through the radio, or both), the quality of a radio's
// signal, the wire of a radio's tuning, the colour of a radio voice and the place of a voice between the two ears.
// Pure C++17, shared with native tests.
#pragma once
#include "coop_ids.h"
#include "coop_wire.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace coop
{
namespace voice_radio
{
constexpr uint16_t kMinFrequency = 1;
constexpr uint16_t kMaxFrequency = 999;
// A player says what he holds again this often while nothing changes, and sooner while the decider has not confirmed a change.
constexpr uint64_t kStateHeartbeatMs = 750;
constexpr uint64_t kStateRetryMs = 125;
// The decider forgets a radio it heard nothing of for this long (the player's game stalled or he dropped it unseen).
constexpr uint64_t kStateLifeMs = 2000;
constexpr float kRfElectroSensitivity = 1.f;
constexpr float kWalkieElectroSensitivity = 0.8f;

// The paths of one frame to one listener. Legacy: the acoustic reach is the fixed radius with a linear fade (immersive off).
enum Path : uint8_t
{
	Acoustic = 1,
	RadioPath = 2,
	Legacy = 4
};
// Rf: an analog receiver of the level, its signal fades with the distance; Walkie: a digital set, it reaches every map.
enum class Kind : uint8_t
{
	None,
	Rf,
	Walkie
};

struct Point
{
	float x, y;
};
template <size_t N> float curve(float x, const Point (&points)[N])
{
	for (size_t i = 1; i < N; ++i)
	{
		if (x <= points[i].x)
		{
			const Point a = points[i - 1], b = points[i];
			const float t = std::clamp((x - a.x) / (b.x - a.x), 0.f, 1.f);
			return a.y + (b.y - a.y) * t;
		}
	}
	return points[N - 1].y;
}

// Where a voice stands between the ears: a constant-power pan by the listener's right vector, and a lift of a voice that is very
// near.
struct LocalSpeaker
{
	float left = 0.70710678f;
	float right = 0.70710678f;
	float distance_gain = 1.f;
};
inline LocalSpeaker local_speaker(float dx, float dz, float right_x, float right_z, float distance)
{
	if (!std::isfinite(dx) || !std::isfinite(dz) || !std::isfinite(right_x) || !std::isfinite(right_z) || !std::isfinite(distance))
	{
		return {};
	}
	const float horizontal = std::sqrt(dx * dx + dz * dz);
	const float pan = horizontal > 1e-4f ? std::clamp((dx * right_x + dz * right_z) / horizontal, -1.f, 1.f) : 0.f;
	const float angle = (pan + 1.f) * 0.78539816339f;
	const float near_distance = std::max(0.5f, distance);
	return {std::cos(angle), std::sin(angle), std::clamp(0.5f / near_distance, 0.7f, 1.f)};
}

// The loudness of a frame, 0..255: the normal speech of the speaker (normal_db) lies in the middle; below floor_db it is silence.
inline uint8_t level(float rms, float normal_db, float floor_db)
{
	if (!std::isfinite(rms) || rms <= 0.f)
	{
		return 0;
	}
	const float db = 20.f * std::log10(rms / 32768.f);
	if (db < floor_db)
	{
		return 0;
	}
	return uint8_t(std::lround(std::clamp((db - normal_db + 20.f) / 40.f, 0.f, 1.f) * 255.f));
}
inline bool calibration_valid(int floor_db, int whisper_db, int normal_db, int shout_db)
{
	constexpr int min_step_db = 4;
	return floor_db >= -96 && floor_db <= -30 && shout_db <= 0 &&
		whisper_db >= floor_db + min_step_db && whisper_db <= -2 * min_step_db &&
		normal_db >= whisper_db + min_step_db && normal_db <= -min_step_db &&
		shout_db >= normal_db + min_step_db;
}

inline float speech_level(float db, int floor_db, int whisper_db, int normal_db, int shout_db)
{
	if (db <= float(floor_db))
		return 0.f;
	if (!calibration_valid(floor_db, whisper_db, normal_db, shout_db))
		return std::clamp((db - float(normal_db) + 20.f) / 40.f, 0.f, 1.f);
	const Point points[] = {{float(floor_db), 0.f}, {float(whisper_db), 0.25f},
		{float(normal_db), 0.5f}, {float(shout_db), 1.f}};
	return curve(db, points);
}

inline int calibrated_voice_threshold(int floor_db, int whisper_db)
{
	const float threshold_db = (float(floor_db) + float(whisper_db)) * 0.5f;
	// VAD compares the mean absolute sample level, which is lower than the RMS meter.
	const float average = 0.75f * 32768.f * std::pow(10.f, threshold_db / 20.f);
	return std::clamp(int(std::lround(average)), 2, 10000);
}

// A loudness rises fast and falls slowly, so a pause between two words does not shrink the reach.
inline float smooth(float previous, float value)
{
	return previous + (value - previous) * (value > previous ? 0.25f : 0.06f);
}
// The reach of a voice by its loudness: whisper, quiet, normal, raised, shout (metres at 0, 64, 128, 192, 255).
struct Reach
{
	float whisper = 3.f, quiet = 8.f, normal = 25.f, raised = 60.f, shout = 100.f;
};
inline float range(uint8_t speech, const Reach& reach)
{
	const Point points[] = {{0, reach.whisper}, {64, reach.quiet}, {128, reach.normal}, {192, reach.raised}, {255, reach.shout}};
	return curve(float(speech), points);
}
inline float attenuation(float distance, float radius)
{
	constexpr float near_distance = 1.f;
	if (!std::isfinite(distance) || !std::isfinite(radius) || radius <= near_distance)
	{
		return 0.f;
	}
	const float gain = 1.f - std::clamp((distance - near_distance) / (radius - near_distance), 0.f, 1.f);
	return gain * gain;
}
inline float occluded_range(float radius, float transmission)
{
	return radius * (0.4f + 0.6f * std::clamp(transmission, 0.f, 1.f));
}

// An analog radio's signal by the distance between the two sets; none at rf_range.
inline float distance_quality(float distance, float rf_range)
{
	const float k = rf_range / 300.f;
	const Point points[] = {{50 * k, 1}, {100 * k, 0.85f}, {150 * k, 0.65f}, {200 * k, 0.45f},
							{250 * k, 0.25f}, {290 * k, 0.1f}, {rf_range, 0}};
	return curve(distance, points);
}
// What an electric anomaly at this distance takes of a radio's signal; nothing at electro_range.
inline float electro(float distance, float electro_range)
{
	const float k = electro_range / 50.f;
	const Point points[] = {{5 * k, 0.9f}, {15 * k, 0.6f}, {30 * k, 0.3f}, {electro_range, 0}};
	return curve(distance, points);
}
inline uint8_t quantize(float normalized)
{
	return uint8_t(std::lround(std::clamp(normalized, 0.f, 1.f) * 255.f));
}
constexpr float kRadiationFullPower = 0.05f;
constexpr float kRadiationHissPeak = 1400.f;

inline uint8_t radiation_level(float zone_power)
{
	return std::isfinite(zone_power) ? quantize(zone_power / kRadiationFullPower) : 0;
}

inline float radiation_hiss(uint8_t level, float volume)
{
	return float(level) / 255.f * std::clamp(volume, 0.f, 1.f) * kRadiationHissPeak;
}

inline bool frequency_valid(uint16_t value)
{
	return value >= kMinFrequency && value <= kMaxFrequency;
}

// When a player says what he holds: a change at once and again every kStateRetryMs until the decider confirms it, then a
// heartbeat.
struct TuningReporter
{
	bool due(uint32_t revision, uint64_t now_ms) const
	{
		if (!revision)
		{
			return false;
		}
		return revision != acknowledged_revision ? now_ms >= next_send_at : now_ms >= heartbeat_at;
	}
	void sent(uint32_t revision, uint64_t now_ms)
	{
		next_send_at = now_ms + kStateRetryMs;
		if (revision == acknowledged_revision)
		{
			heartbeat_at = now_ms + kStateHeartbeatMs;
		}
	}
	void acknowledge(uint32_t revision, uint64_t now_ms)
	{
		if (!revision)
		{
			return;
		}
		acknowledged_revision = revision;
		heartbeat_at = now_ms + kStateHeartbeatMs;
	}
	void invalidate()
	{
		acknowledged_revision = 0;
		next_send_at = 0;
		heartbeat_at = 0;
	}
	uint32_t acknowledged_revision = 0;
	uint64_t next_send_at = 0;
	uint64_t heartbeat_at = 0;
};

// An emission or a psi storm makes every radio of the level hop between frequencies at random; the strongest event wins.
enum class Event : uint8_t
{
	None,
	Emission,
	PsiStorm
};
struct HopInterval
{
	uint16_t minimum_ms = 0;
	uint16_t maximum_ms = 0;
};
inline Event strongest_event(bool emission, bool psi_storm)
{
	return emission ? Event::Emission : (psi_storm ? Event::PsiStorm : Event::None);
}
inline HopInterval hop_interval(Event event)
{
	switch (event)
	{
	case Event::Emission: return {350, 900};
	case Event::PsiStorm: return {600, 1400};
	default: return {};
	}
}
inline float event_quality(Event event)
{
	switch (event)
	{
	case Event::Emission: return 0.78f;
	case Event::PsiStorm: return 0.62f;
	default: return 1.f;
	}
}
inline uint8_t combine_interference(uint8_t local, Event event)
{
	const float local_quality = 1.f - float(local) / 255.f;
	return quantize(1.f - local_quality * event_quality(event));
}

// One radio as its decider keeps it: the frequency the player chose, the one it is on now (a hop moves it), the revision of each.
struct HopState
{
	uint16_t tuned_frequency = 0;
	uint16_t effective_frequency = 0;
	uint32_t routing_revision = 0;
	uint32_t event_epoch = 0;
	uint32_t random_state = 1;
	uint64_t next_hop_at = 0;
	Event event = Event::None;
	bool hop_pending = false;
};
inline void bump_revision(uint32_t& revision)
{
	if (++revision == 0)
	{
		++revision;
	}
}
// Another set in the hands: its state starts again, its revisions go on (a frame of the old set is told apart).
inline void reset_device(HopState& state)
{
	const uint32_t routing_revision = state.routing_revision;
	const uint32_t event_epoch = state.event_epoch;
	state = {};
	state.routing_revision = routing_revision;
	state.event_epoch = event_epoch;
	bump_revision(state.routing_revision);
	bump_revision(state.event_epoch);
}
inline uint32_t next_random(HopState& state)
{
	state.random_state = state.random_state * 1664525u + 1013904223u;
	return state.random_state;
}
// The order of a player's words on what he holds: `revision` lies behind `known` on the circle of bump_revision (it skips 0 and
// wraps). His decider takes no word older than the one it keeps: a word sent again after a newer one would undo the newer.
inline bool older_revision(uint32_t revision, uint32_t known)
{
	return int32_t(revision - known) < 0;
}
inline bool set_tuned(HopState& state, uint16_t frequency)
{
	if (!frequency_valid(frequency) || state.tuned_frequency == frequency)
	{
		return false;
	}
	state.tuned_frequency = frequency;
	if (state.event == Event::None || state.effective_frequency == 0)
	{
		state.effective_frequency = frequency;
		bump_revision(state.routing_revision);
	}
	return true;
}
inline bool set_event(HopState& state, Event event, uint64_t now_ms, uint32_t seed)
{
	if (event > Event::PsiStorm || state.event == event)
	{
		return false;
	}
	state.event = event;
	bump_revision(state.event_epoch);
	bump_revision(state.routing_revision);
	if (event == Event::None)
	{
		state.hop_pending = false;
		state.next_hop_at = 0;
		if (frequency_valid(state.tuned_frequency))
		{
			state.effective_frequency = state.tuned_frequency;
		}
	}
	else
	{
		state.random_state = seed ? seed : 1;
		state.next_hop_at = now_ms;
		state.hop_pending = true;
	}
	return true;
}
// The next hop when it is due: true when the frequency moved.
inline bool advance(HopState& state, uint64_t now_ms)
{
	if (state.event == Event::None || !state.hop_pending || now_ms < state.next_hop_at || !frequency_valid(state.effective_frequency))
	{
		return false;
	}
	const uint16_t previous = state.effective_frequency;
	constexpr uint32_t choices = uint32_t(kMaxFrequency - kMinFrequency); // every frequency but the one it is on
	uint16_t next = uint16_t(kMinFrequency + next_random(state) % choices);
	if (next >= previous)
	{
		++next;
	}
	if (next != previous)
	{
		state.effective_frequency = next;
		bump_revision(state.routing_revision);
	}
	const HopInterval interval = hop_interval(state.event);
	const uint32_t width = uint32_t(interval.maximum_ms - interval.minimum_ms) + 1;
	state.next_hop_at = now_ms + interval.minimum_ms + next_random(state) % width;
	return next != previous;
}

// VoiceRadioState: player -> the decider of his level. device: the set in his hands (host numbering), kNoId: none.
struct Tuning
{
	uint16_t device = kNoId;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	void write(Writer& w) const
	{
		w.u16(device);
		w.u16(frequency);
		w.u32(revision);
	}
	bool read(Reader& r)
	{
		device = r.u16();
		frequency = r.u16();
		revision = r.u32();
		return r.ok() && r.remaining() == 0 && revision != 0 && (device == kNoId ? frequency == 0 : frequency_valid(frequency));
	}
};

// VoiceRadioSync: the decider -> the player: the set it took (kNoId: none), the frequency he chose and the one it is on now.
struct TuningSync
{
	uint16_t device = kNoId;
	uint16_t tuned_frequency = 0;
	uint16_t effective_frequency = 0;
	uint32_t intent_revision = 0;
	uint32_t routing_revision = 0;
	uint32_t event_epoch = 0;
	Event event = Event::None;
	void write(Writer& w) const
	{
		w.u16(device);
		w.u16(tuned_frequency);
		w.u16(effective_frequency);
		w.u32(intent_revision);
		w.u32(routing_revision);
		w.u32(event_epoch);
		w.u8(uint8_t(event));
	}
	bool read(Reader& r)
	{
		device = r.u16();
		tuned_frequency = r.u16();
		effective_frequency = r.u16();
		intent_revision = r.u32();
		routing_revision = r.u32();
		event_epoch = r.u32();
		const uint8_t event_value = r.u8();
		event = Event(event_value);
		return r.ok() && r.remaining() == 0 && intent_revision != 0 && event_value <= uint8_t(Event::PsiStorm) &&
			   (device == kNoId ? tuned_frequency == 0 && effective_frequency == 0
								: frequency_valid(tuned_frequency) && frequency_valid(effective_frequency) && routing_revision != 0);
	}
};

// A radio as its decider sees it at the moment of a frame.
struct Radio
{
	Kind kind = Kind::None;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	uint8_t interference = 0;
	float rf_limit = 0.f; // nonzero for the receiver with range upgrades, from the decider's item
};
inline float link_range(const Radio& tx, const Radio& rx, float maximum)
{
	if (tx.kind == Kind::Rf && tx.rf_limit > 0.f)
	{
		maximum = std::min(maximum, tx.rf_limit);
	}
	return rx.kind == Kind::Rf && rx.rf_limit > 0.f ? std::min(maximum, rx.rf_limit) : maximum;
}
// The paths of a frame from tx to rx. An Rf set reaches rf_range on its own map; two walkies on one frequency reach each other on
// every map.
inline uint8_t paths(float distance, float voice_range, bool same_map, const Radio& tx, const Radio& rx, float rf_range)
{
	uint8_t result = same_map && distance < voice_range ? Acoustic : 0;
	if (tx.kind != Kind::None && rx.kind != Kind::None && tx.frequency == rx.frequency &&
		((tx.kind == Kind::Walkie && rx.kind == Kind::Walkie) || (same_map && !(tx.kind == Kind::Rf && tx.rf_limit > 0.f && rx.kind == Kind::Walkie) &&
			distance < link_range(tx, rx, rf_range))))
	{
		result |= RadioPath;
	}
	return result;
}
inline float interference_gain(Kind kind, uint8_t interference)
{
	const float sensitivity = kind == Kind::Rf ? kRfElectroSensitivity : (kind == Kind::Walkie ? kWalkieElectroSensitivity : 0.f);
	return 1.f - float(interference) / 255.f * sensitivity;
}
inline float signal(float distance, const Radio& tx, const Radio& rx, bool same_map, float rf_range)
{
	const bool analog = tx.kind == Kind::Rf || rx.kind == Kind::Rf;
	const float base = analog ? (same_map ? distance_quality(distance, link_range(tx, rx, rf_range)) : 0.f) : 1.f;
	return base * interference_gain(tx.kind, tx.interference) * interference_gain(rx.kind, rx.interference);
}
// The radio's loudness at the listener: its signal, ducked while the same voice is heard through the air.
inline float radio_gain(float quality, float voice_gain)
{
	return std::sqrt(std::clamp(quality, 0.f, 1.f)) * (1.f - 0.9f * std::clamp(voice_gain, 0.f, 1.f));
}

// The colour of a radio voice: noise by the lack of signal, a band of the voice, a soft compression; a walkie is digital (coarse
// steps), an Rf set analog.
struct Dsp
{
	float low = 0.f;
	float band = 0.f;
	uint32_t random = 1;
	uint32_t radiation_random = 2;

	static float next_noise(uint32_t& state)
	{
		state = state * 1664525u + 1013904223u;
		return float(state >> 16) / 32768.f - 1.f;
	}

	float noise() { return next_noise(random); }

	float process(float pcm, Kind kind, float quality, float interference_volume, bool dropout = false, float hiss = 0.f)
	{
		const bool analog = kind == Kind::Rf;
		const float quality_level = std::clamp(quality, 0.f, 1.f);
		const float interference = std::clamp(interference_volume, 0.f, 1.f) *
			(1.f - quality_level) * (analog ? 1.f : 0.35f);
		const float voice_noise = interference > 0.f ? noise() * interference * 0.42f : 0.f;
		const float damaged_pcm = pcm * (1.f + voice_noise);
		low += 0.11f * (damaged_pcm - low);
		band += (analog ? 0.72f : 0.54f) * (damaged_pcm - low - band);
		const float compressed = band / (1.f + std::abs(band) / (analog ? 19000.f : 26000.f));
		const float colored = dropout ? 0.f :
			(analog ? compressed * 1.5f : std::round(compressed / 128.f) * 160.f);
		return colored + (hiss > 0.f ? next_noise(radiation_random) * hiss : 0.f);
	}
};
} // namespace voice_radio
} // namespace coop
