#pragma once

#include "coop_protocol.h"

#include <algorithm>
#include <cmath>

namespace coop::voice_radio
{
constexpr float kRfRange = 300.f;
constexpr float kElectroRange = 50.f;
constexpr float kRfElectroSensitivity = 1.f;
constexpr float kWalkieElectroSensitivity = 0.8f;
constexpr uint16_t kMinFrequency = 1;
constexpr uint16_t kMaxFrequency = 999;
constexpr uint64_t kStateHeartbeatMs = 750;
constexpr uint64_t kStateRetryMs = 125;
constexpr uint64_t kStateLifeMs = 2000;
enum Path : uint8_t { Acoustic = 1, RadioPath = 2 };
enum class Kind : uint8_t { None, Rf, Walkie };
enum class RfTier : uint8_t { Stock, Antenna, Amplifier, Calibrated };

constexpr float rf_range(RfTier tier)
{
	switch (tier)
	{
	case RfTier::Antenna: return 160.f;
	case RfTier::Amplifier: return 230.f;
	case RfTier::Calibrated: return kRfRange;
	default: return 90.f;
	}
}

struct Point { float x, y; };

template <size_t N>
float curve(float x, const Point (&points)[N])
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

inline float smooth(float previous, float value)
{
	return previous + (value - previous) * (value > previous ? 0.25f : 0.06f);
}

inline float range(uint8_t speech)
{
	constexpr Point points[] = {{0, 3}, {64, 8}, {128, 25}, {192, 60}, {255, 100}};
	return curve(speech, points);
}

inline float attenuation(float distance, float radius)
{
	constexpr float near_distance = 1.f;
	const float gain = 1.f - std::clamp((distance - near_distance) / (radius - near_distance), 0.f, 1.f);
	return gain * gain;
}

inline float occluded_range(float radius, float transmission)
{
	return radius * (0.4f + 0.6f * std::clamp(transmission, 0.f, 1.f));
}

inline float distance_quality(float distance)
{
	constexpr Point points[] = {{50, 1}, {100, 0.85f}, {150, 0.65f}, {200, 0.45f},
		{250, 0.25f}, {290, 0.1f}, {kRfRange, 0}};
	return curve(distance, points);
}

inline float electro(float distance)
{
	constexpr Point points[] = {{5, 0.9f}, {15, 0.6f}, {30, 0.3f}, {kElectroRange, 0}};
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

inline bool frequency_valid(uint16_t value) { return value >= kMinFrequency && value <= kMaxFrequency; }

struct TuningReporter
{
	bool due(uint32_t revision, uint64_t now_ms) const
	{
		if (!revision)
			return false;
		return revision != acknowledged_revision ? now_ms >= next_send_at : now_ms >= heartbeat_at;
	}

	void sent(uint32_t revision, uint64_t now_ms)
	{
		next_send_at = now_ms + kStateRetryMs;
		if (revision == acknowledged_revision)
			heartbeat_at = now_ms + kStateHeartbeatMs;
	}

	void acknowledge(uint32_t revision, uint64_t now_ms)
	{
		if (!revision)
			return;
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

enum class Event : uint8_t { None, Emission, PsiStorm };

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
		++revision;
}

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

inline bool set_tuned(HopState& state, uint16_t frequency)
{
	if (!frequency_valid(frequency) || state.tuned_frequency == frequency)
		return false;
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
		return false;
	state.event = event;
	bump_revision(state.event_epoch);
	bump_revision(state.routing_revision);
	if (event == Event::None)
	{
		state.hop_pending = false;
		state.next_hop_at = 0;
		if (frequency_valid(state.tuned_frequency))
			state.effective_frequency = state.tuned_frequency;
	}
	else
	{
		state.random_state = seed ? seed : 1;
		state.next_hop_at = now_ms;
		state.hop_pending = true;
	}
	return true;
}

inline bool advance(HopState& state, uint64_t now_ms)
{
	if (state.event == Event::None || !state.hop_pending || now_ms < state.next_hop_at ||
		!frequency_valid(state.effective_frequency))
		return false;

	const uint16_t previous = state.effective_frequency;
	const uint32_t choices = uint32_t(kMaxFrequency - kMinFrequency);
	uint16_t next = previous;
	if (choices != 0)
	{
		const uint16_t offset = uint16_t(next_random(state) % choices);
		next = uint16_t(kMinFrequency + offset);
		if (next >= previous)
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

struct Tuning
{
	uint16_t device = kNoId;
	uint16_t frequency = 0;
	uint32_t revision = 0;

	void write(Writer& w) const { w.u16(device); w.u16(frequency); w.u32(revision); }
	bool read(Reader& r)
	{
		device = r.u16();
		frequency = r.u16();
		revision = r.u32();
		return r.ok() && r.remaining() == 0 && revision != 0 &&
			(device == kNoId ? frequency == 0 : frequency_valid(frequency));
	}
};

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
			(device == kNoId ? tuned_frequency == 0 && effective_frequency == 0 :
				frequency_valid(tuned_frequency) && frequency_valid(effective_frequency) && routing_revision != 0);
	}
};

struct Radio
{
	Kind kind = Kind::None;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	uint8_t interference = 0;
	uint8_t radiation = 0;
	// RF upgrades are needed only on the owning map, where the item is validated.
	RfTier rf_tier = RfTier::Stock;

	void write(Writer& w) const
	{
		w.u8(uint8_t(kind)); w.u16(frequency); w.u32(revision); w.u8(interference); w.u8(radiation);
	}
	bool read(Reader& r)
	{
		kind = Kind(r.u8());
		frequency = r.u16();
		revision = r.u32();
		interference = r.u8();
		radiation = r.u8();
		rf_tier = RfTier::Stock;
		return r.ok() && (kind == Kind::None ? frequency == 0 && radiation == 0 :
			(kind == Kind::Walkie || kind == Kind::Rf) && frequency_valid(frequency) && revision != 0);
	}
};

inline float rf_link_range(const Radio& tx, const Radio& rx)
{
	const float tx_range = tx.kind == Kind::Rf ? rf_range(tx.rf_tier) : kRfRange;
	const float rx_range = rx.kind == Kind::Rf ? rf_range(rx.rf_tier) : kRfRange;
	return std::min(tx_range, rx_range);
}

inline uint8_t paths(float distance, float voice_range, bool same_map, const Radio& tx, const Radio& rx)
{
	uint8_t result = same_map && distance < voice_range ? Acoustic : 0;
	if (tx.kind != Kind::None && rx.kind != Kind::None && tx.frequency == rx.frequency &&
		((tx.kind == Kind::Walkie && rx.kind == Kind::Walkie) ||
			(rx.kind == Kind::Rf && same_map && distance < rf_link_range(tx, rx))))
		result |= RadioPath;
	return result;
}

inline float interference_gain(Kind kind, uint8_t interference)
{
	const float sensitivity = kind == Kind::Rf ? kRfElectroSensitivity :
		(kind == Kind::Walkie ? kWalkieElectroSensitivity : 0.f);
	return 1.f - float(interference) / 255.f * sensitivity;
}

inline float signal(float distance, const Radio& tx, const Radio& rx, bool same_map)
{
	const bool analog = tx.kind == Kind::Rf || rx.kind == Kind::Rf;
	const float base = analog ? (same_map ? distance_quality(distance * (kRfRange / rf_link_range(tx, rx))) : 0.f) : 1.f;
	return base * interference_gain(tx.kind, tx.interference) * interference_gain(rx.kind, rx.interference);
}

inline float radio_gain(float quality, float voice_gain)
{
	return std::sqrt(quality) * (1.f - 0.9f * std::clamp(voice_gain, 0.f, 1.f));
}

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

	float process(float pcm, Kind kind, float quality, float interference_volume, bool dropout, float hiss = 0.f)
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
} // namespace coop::voice_radio
