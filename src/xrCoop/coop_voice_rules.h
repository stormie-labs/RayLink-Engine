// Proximity voice wire, capture gate, codec and bounded playback. Pure C++17, shared with native tests.
#pragma once
#include "coop_ids.h"
#include "coop_protocol.h"
#include "coop_voice_radio.h"
#include "coop_wire.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <set>

namespace coop
{
namespace voice
{
namespace rf = voice_radio;
constexpr uint32_t kRate = 16000;
constexpr size_t kSamples = 320; // 20 ms, mono
constexpr size_t kMaxQueuedFrames = 8;
using ReverbSend = std::array<int32_t, kSamples>;
constexpr uint64_t kSpeakingHoldMs = 300;
constexpr uint64_t kStreamIdleMs = 1500;
constexpr float kRadius = 28.f;
using Pcm = std::array<int16_t, kSamples>;
using Encoded = std::array<uint8_t, kSamples>;

inline uint8_t encode_mulaw(int16_t sample)
{
	int value = sample;
	const int sign = value < 0 ? 0x80 : 0;
	if (value < 0)
	{
		value = -value;
	}
	value = std::min(value, 32635) + 0x84;
	int exponent = 7;
	for (int mask = 0x4000; exponent > 0 && !(value & mask); mask >>= 1)
	{
		--exponent;
	}
	return uint8_t(~(sign | (exponent << 4) | ((value >> (exponent + 3)) & 0x0f)));
}
inline int16_t decode_mulaw(uint8_t byte)
{
	byte = uint8_t(~byte);
	int value = (((int(byte) & 0x0f) << 3) + 0x84) << ((int(byte) & 0x70) >> 4);
	value -= 0x84;
	return int16_t((byte & 0x80) ? -value : value);
}
struct Frame
{
	uint32_t map = 0, sequence = 0;
	Encoded audio{};
	uint8_t speech = 128;
	uint8_t paths = rf::Acoustic;
	uint32_t radio_revision = 0;
	void write(Writer& w) const
	{
		w.u32(map);
		w.u32(sequence);
		w.u8(speech);
		w.u8(paths);
		w.u32(radio_revision);
		w.bytes(audio.data(), audio.size());
	}
	bool read(Reader& r)
	{
		map = r.u32();
		sequence = r.u32();
		speech = r.u8();
		paths = r.u8();
		radio_revision = r.u32();
		if (!paths || (paths & ~(rf::Acoustic | rf::RadioPath)) ||
			((paths & rf::RadioPath) != 0) != (radio_revision != 0))
			return false;
		return r.bytes(audio.data(), audio.size()) && r.ok() && r.remaining() == 0;
	}
};
struct Audio
{
	uint16_t speaker = kNoId;
	float pos[3]{};
	Frame frame;
	rf::Kind kind = rf::Kind::None;
	uint8_t quality = 0;
	uint8_t radiation = 0;
	uint16_t frequency = 0;
	void write(Writer& w) const
	{
		w.u16(speaker);
		w.vec3(pos);
		w.u8(uint8_t(kind));
		w.u8(quality);
		w.u8(radiation);
		w.u16(frequency);
		frame.write(w);
	}
	bool read(Reader& r)
	{
		speaker = r.u16();
		r.vec3(pos);
		kind = rf::Kind(r.u8());
		quality = r.u8();
		radiation = r.u8();
		frequency = r.u16();
		if (!frame.read(r) || speaker == kNoId || !std::isfinite(pos[0]) || !std::isfinite(pos[1]) ||
			!std::isfinite(pos[2]))
			return false;
		return (frame.paths & rf::RadioPath) ?
			(kind == rf::Kind::Rf || kind == rf::Kind::Walkie) && quality && rf::frequency_valid(frequency) :
			kind == rf::Kind::None && !quality && !radiation && !frequency;
	}
};
inline float distance_squared(const float* a, const float* b)
{
	const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
	return x * x + y * y + z * z;
}
inline bool nearby(const float* a, const float* b)
{
	const float d = distance_squared(a, b);
	return std::isfinite(d) && d < kRadius * kRadius;
}
inline float gain_at(const float* source, const float* listener, int volume)
{
	if (!nearby(source, listener))
	{
		return 0.f;
	}
	return float(std::clamp(volume, 0, 100)) / 100.f * (1.f - std::sqrt(distance_squared(source, listener)) / kRadius);
}
inline bool capture_allowed(bool enabled, bool muted, bool live, bool player, bool focused, bool vad, bool key)
{
	return enabled && !muted && live && player && focused && (vad || key);
}

class Vad
{
  public:
	bool accepts(const Pcm& samples, uint64_t now, int threshold)
	{
		uint64_t energy = 0;
		for (int16_t sample : samples)
		{
			energy += uint64_t(sample < 0 ? -int(sample) : int(sample));
		}
		const uint64_t level = energy / kSamples;
		const uint64_t start = uint64_t(std::clamp(threshold, 1, 10000));
		const uint64_t stop = std::max(uint64_t(1), start * 6 / 10);
		if (m_blocked)
		{
			if (level >= stop)
			{
				return false;
			}
			m_blocked = false;
		}
		if (m_active && now >= m_until)
		{
			m_active = false;
		}
		if (level >= (m_active ? stop : start))
		{
			if (!m_active)
			{
				m_started = now;
			}
			m_active = true;
			m_until = now + 300;
		}
		if (m_active && now - m_started >= 30000)
		{
			m_active = false;
			m_blocked = true;
		}
		return m_active;
	}
	void reset()
	{
		m_active = false;
		m_blocked = false;
		m_started = m_until = 0;
	}

  private:
	bool m_active = false, m_blocked = false;
	uint64_t m_started = 0, m_until = 0;
};

// Identity and locality are established before enqueue. Time and capacity bound both audio and the speaking list.
class Mixer
{
	struct QueuedFrame
	{
		Pcm pcm;
		float reverb_send;
	};

	struct Stream
	{
		uint16_t local = kNoId;
		uint32_t sequence = 0;
		uint64_t received = 0;
		std::deque<QueuedFrame> frames;
		rf::Dsp radio;
		float acoustic_low = 0.f;
	};

  public:
	struct RadioMix
	{
		float gain = 0.f;
		float noise_volume = 0.f;
		float acoustic_filter = 1.f;
	};

	bool enqueue(const Audio& a, uint16_t local, uint32_t map, uint64_t now, float gain, bool self, bool loopback,
		float reverb_send = 0.f, const RadioMix& radio = {0.f, 0.f, 1.f})
	{
		if (a.frame.map != map || (local == kNoId && !(a.frame.paths & rf::RadioPath)) ||
			(self && !loopback) || muted(local) || !std::isfinite(gain) || (gain <= 0.f && radio.gain <= 0.f))
		{
			return false;
		}
		auto it = m_streams.find(a.speaker);
		if (it != m_streams.end() && now - it->second.received <= kStreamIdleMs &&
			(a.frame.sequence == it->second.sequence ||
			 uint32_t(a.frame.sequence - it->second.sequence) >= 0x80000000u))
		{
			return false;
		}
		if (it == m_streams.end() && m_streams.size() >= kMaxPeerSlots)
		{
			return false;
		}
		Stream& s = m_streams[a.speaker];
		s.local = local;
		s.sequence = a.frame.sequence;
		s.received = now;
		QueuedFrame frame;
		frame.reverb_send = std::isfinite(reverb_send) ? std::clamp(reverb_send, 0.f, 1.f) : 0.f;
		const float quality = float(a.quality) / 255.f;
		const float hiss = rf::radiation_hiss(a.radiation, radio.noise_volume);
		const bool dropout = radio.gain > 0.f && quality < 0.4f &&
			s.radio.noise() > 0.55f + quality;
		for (size_t i = 0; i < kSamples; ++i)
		{
			const float sample = float(decode_mulaw(a.frame.audio[i]));
			s.acoustic_low += (sample - s.acoustic_low) * radio.acoustic_filter;
			const float signal = radio.gain > 0.f ?
				s.radio.process(sample, a.kind, quality, radio.noise_volume, dropout, hiss) : 0.f;
			frame.pcm[i] = int16_t(std::clamp(s.acoustic_low * gain + signal * radio.gain, -32768.f, 32767.f));
		}
		s.frames.push_back(frame);
		while (s.frames.size() > kMaxQueuedFrames)
		{
			s.frames.pop_front();
		}
		return true;
	}
	bool mix(Pcm& out, uint64_t now, ReverbSend* reverb = nullptr)
	{
		expire(now);
		if (reverb)
			reverb->fill(0);
		std::array<int32_t, kSamples> sum{};
		bool any = false;
		for (auto& entry : m_streams)
		{
			auto& frames = entry.second.frames;
			if (frames.empty())
				continue;
			const auto& frame = frames.front();
			for (size_t i = 0; i < kSamples; ++i)
				sum[i] += frame.pcm[i];
			if (reverb && frame.reverb_send > 0.f)
			{
				for (size_t i = 0; i < kSamples; ++i)
					(*reverb)[i] += int32_t(float(frame.pcm[i]) * frame.reverb_send);
			}
			frames.pop_front();
			any = true;
		}
		for (size_t i = 0; i < kSamples; ++i)
		{
			out[i] = int16_t(std::clamp(sum[i], -32768, 32767));
		}
		return any;
	}
	bool speaking(uint16_t local, uint64_t now) const
	{
		if (muted(local))
		{
			return false;
		}
		for (const auto& entry : m_streams)
		{
			if (entry.second.local == local && now >= entry.second.received &&
				now - entry.second.received < kSpeakingHoldMs)
			{
				return true;
			}
		}
		return false;
	}
	template <class F> void for_each_speaking(uint64_t now, F fn) const
	{
		for (const auto& entry : m_streams)
		{
			if (!muted(entry.second.local) && now >= entry.second.received &&
				now - entry.second.received < kSpeakingHoldMs)
			{
				fn(entry.second.local);
			}
		}
	}
	void expire(uint64_t now)
	{
		for (auto it = m_streams.begin(); it != m_streams.end();)
		{
			if (now < it->second.received || now - it->second.received > kStreamIdleMs)
			{
				it = m_streams.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	void mute(uint16_t local, bool on)
	{
		if (on)
		{
			m_muted.insert(local);
		}
		else
		{
			m_muted.erase(local);
		}
		for (auto it = m_streams.begin(); it != m_streams.end();)
		{
			if (it->second.local == local)
			{
				it = m_streams.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	bool muted(uint16_t local) const { return m_muted.count(local) != 0; }
	void clear_audio() { m_streams.clear(); }
	void reset()
	{
		m_streams.clear();
		m_muted.clear();
	}

  private:
	std::map<uint16_t, Stream> m_streams;
	std::set<uint16_t> m_muted;
};
} // namespace voice
} // namespace coop
