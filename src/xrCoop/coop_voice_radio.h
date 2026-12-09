#pragma once

#include "coop_protocol.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace coop::voice_radio
{
constexpr uint32_t kSampleRate = 16000;
constexpr size_t kFrameSamples = kSampleRate / 50;
constexpr float kLegacyRange = 28.f;
constexpr float kRfRange = 300.f;
constexpr float kElectroRange = 50.f;
constexpr float kRfElectroSensitivity = 1.f;
constexpr float kWalkieElectroSensitivity = 0.8f;
constexpr uint16_t kMinFrequency = 1;
constexpr uint16_t kMaxFrequency = 999;
constexpr uint64_t kStateHeartbeatMs = 750;
constexpr uint64_t kStateRetryMs = 125;
constexpr uint64_t kStateLifeMs = 2000;
enum Path : uint8_t { Acoustic = 1, RadioPath = 2, Legacy = 4 };
enum class Kind : uint8_t { None, Rf, Walkie };

struct Point { float x, y; };

struct LocalSpeaker
{
	float left = 0.70710678f;
	float right = 0.70710678f;
	float distance_gain = 1.f;
};

inline LocalSpeaker local_speaker(float dx, float dz, float right_x, float right_z, float distance)
{
	if (!std::isfinite(dx) || !std::isfinite(dz) || !std::isfinite(right_x) ||
		!std::isfinite(right_z) || !std::isfinite(distance))
		return {};

	const float horizontal = std::sqrt(dx * dx + dz * dz);
	const float pan = horizontal > 1e-4f ?
		std::clamp((dx * right_x + dz * right_z) / horizontal, -1.f, 1.f) : 0.f;
	const float angle = (pan + 1.f) * 0.78539816339f;
	const float near_distance = std::max(0.5f, distance);
	return {std::cos(angle), std::sin(angle), std::clamp(0.5f / near_distance, 0.7f, 1.f)};
}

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

inline uint8_t level(float rms, float normal_db)
{
	if (rms <= 0.f)
		return 0;
	const float db = 20.f * std::log10(rms / 32768.f);
	return uint8_t(std::lround(std::clamp((db - normal_db + 20.f) / 40.f, 0.f, 1.f) * 255.f));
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

	void write(Writer& w) const
	{
		w.u8(uint8_t(kind)); w.u16(frequency); w.u32(revision); w.u8(interference);
	}
	bool read(Reader& r)
	{
		kind = Kind(r.u8());
		frequency = r.u16();
		revision = r.u32();
		interference = r.u8();
		return r.ok() && (kind == Kind::None ? frequency == 0 :
			(kind == Kind::Walkie || kind == Kind::Rf) && frequency_valid(frequency) && revision != 0);
	}
};

inline uint8_t paths(float distance, float voice_range, bool same_map, const Radio& tx, const Radio& rx)
{
	uint8_t result = same_map && distance < voice_range ? Acoustic : 0;
	if (tx.kind != Kind::None && rx.kind != Kind::None && tx.frequency == rx.frequency &&
		((tx.kind == Kind::Walkie && rx.kind == Kind::Walkie) || (same_map && distance < kRfRange)))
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
	const float base = analog ? (same_map ? distance_quality(distance) : 0.f) : 1.f;
	return base * interference_gain(tx.kind, tx.interference) * interference_gain(rx.kind, rx.interference);
}

inline float radio_gain(float quality, float voice_gain)
{
	return std::sqrt(quality) * (1.f - 0.9f * std::clamp(voice_gain, 0.f, 1.f));
}

using Samples = std::array<uint8_t, kFrameSamples>;

struct Input
{
	uint16_t sequence = 0;
	uint8_t paths = Acoustic;
	uint8_t speech = 0;
	uint32_t revision = 0;
	Samples samples{};

	void write(Writer& w) const
	{
		w.u16(sequence); w.u8(paths); w.u8(speech); w.u32(revision); w.bytes(samples.data(), samples.size());
	}
	bool read(Reader& r)
	{
		sequence = r.u16();
		paths = r.u8();
		speech = r.u8();
		revision = r.u32();
		return (paths == Acoustic || paths == (Acoustic | RadioPath)) &&
			bool(paths & RadioPath) == (revision != 0) && r.bytes(samples.data(), samples.size()) && r.remaining() == 0;
	}
};

struct Output
{
	PeerId speaker = kInvalidPeer;
	uint16_t sequence = 0;
	uint8_t paths = 0;
	uint8_t speech = 0;
	float position[3]{};
	Kind kind = Kind::None;
	uint8_t quality = 0;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	Samples samples{};

	void write(Writer& w) const
	{
		w.u32(speaker); w.u16(sequence); w.u8(paths); w.u8(speech); w.vec3(position);
		w.u8(uint8_t(kind)); w.u8(quality); w.u16(frequency); w.u32(revision);
		w.bytes(samples.data(), samples.size());
	}
	bool read(Reader& r)
	{
		speaker = r.u32();
		sequence = r.u16();
		paths = r.u8();
		speech = r.u8();
		r.vec3(position);
		kind = Kind(r.u8());
		quality = r.u8();
		frequency = r.u16();
		revision = r.u32();
		if (speaker >= kMaxPeerSlots || !(paths & (Acoustic | RadioPath)) || (paths & ~(Acoustic | RadioPath | Legacy)) ||
			((paths & Legacy) && paths != (Legacy | Acoustic)))
			return false;
		if ((paths & Acoustic) && (!std::isfinite(position[0]) || !std::isfinite(position[1]) || !std::isfinite(position[2])))
			return false;
		if ((paths & RadioPath) ? (kind != Kind::Rf && kind != Kind::Walkie) || !quality ||
			!frequency_valid(frequency) || !revision : kind != Kind::None || quality || frequency || revision)
			return false;
		return r.bytes(samples.data(), samples.size()) && r.remaining() == 0;
	}
};

struct Dsp
{
	float low = 0.f;
	float band = 0.f;
	uint32_t random = 1;

	float noise()
	{
		random = random * 1664525u + 1013904223u;
		return float(random >> 16) / 32768.f - 1.f;
	}

	float process(float pcm, Kind kind, float quality, float interference_volume, bool dropout)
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
		return colored;
	}
};
} // namespace coop::voice_radio
