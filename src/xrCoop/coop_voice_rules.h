// Proximity voice wire, capture gate, codec, bounded playback, the refusal counters and the world it belongs to.
// Pure C++17, shared with native tests.
#pragma once
#include "coop_ids.h"
#include "coop_protocol.h"
#include "coop_voice_radio_rules.h"
#include "coop_wire.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>

namespace coop
{
namespace voice
{
constexpr uint32_t kRate = 16000;
constexpr size_t kSamples = 320; // 20 ms, mono
constexpr size_t kMaxQueuedSamples = kSamples * 8;
constexpr uint64_t kSpeakingHoldMs = 300;
constexpr uint64_t kStreamIdleMs = 1500;
using Pcm = std::array<int16_t, kSamples>;
// The noise suppressor (RNNoise) takes 10 ms frames at 48 kHz: with it the microphone is opened at 48 kHz, one capture buffer is
// two of its frames, and those go down to one wire frame at kRate.
constexpr uint32_t kDenoiseRate = 48000;
constexpr size_t kDenoiseFrame = 480;
constexpr size_t kDenoiseCapture = kDenoiseFrame * 2;
static_assert(kDenoiseCapture == kSamples * kDenoiseRate / kRate, "one capture buffer at 48 kHz is one wire frame");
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
// VoiceFrame: player -> the decider of his level. talk: his radio's key is held (he speaks into the set in his hands).
struct Frame
{
	uint32_t map = 0, sequence = 0;
	uint8_t talk = 0;
	Encoded audio{};
	void write(Writer& w) const
	{
		w.u32(map);
		w.u32(sequence);
		w.u8(talk);
		w.bytes(audio.data(), audio.size());
	}
	bool read(Reader& r)
	{
		map = r.u32();
		sequence = r.u32();
		talk = r.u8();
		return talk <= 1 && r.bytes(audio.data(), audio.size()) && r.ok() && r.remaining() == 0;
	}
};
// The part of a VoiceAudio its relay sets for each listener: the paths and the radio he hears it through. The rest (the speaker,
// his place and reach, the frame) is one for every listener of the frame.
struct Route
{
	uint8_t paths = 0;
	voice_radio::Kind kind = voice_radio::Kind::None;
	uint8_t quality = 0;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	bool operator==(const Route& o) const
	{
		return paths == o.paths && kind == o.kind && quality == o.quality && frequency == o.frequency && revision == o.revision;
	}
};
// VoiceAudio: the decider -> a listener. paths (voice_radio::Path): through the air from pos within reach metres (Legacy: the
// fixed radius, a linear fade), and/or through a radio of `kind` on `frequency` (the listener's tuning of `revision`) with this
// quality. A frame that comes by radio alone has no position.
struct Audio
{
	static constexpr size_t kRouteAt = 14; // the bytes of paths .. revision follow u16 speaker and vec3 pos
	uint16_t speaker = kNoId;
	float pos[3]{};
	uint8_t paths = voice_radio::Acoustic;
	uint8_t reach = 0;
	voice_radio::Kind kind = voice_radio::Kind::None;
	uint8_t quality = 0;
	uint16_t frequency = 0;
	uint32_t revision = 0;
	Frame frame;
	void write(Writer& w) const
	{
		w.u16(speaker);
		w.vec3(pos);
		w.u8(paths);
		w.u8(reach);
		w.u8(uint8_t(kind));
		w.u8(quality);
		w.u16(frequency);
		w.u32(revision);
		frame.write(w);
	}
	Route route() const { return {paths, kind, quality, frequency, revision}; }
	void set_route(const Route& r)
	{
		paths = r.paths;
		kind = r.kind;
		quality = r.quality;
		frequency = r.frequency;
		revision = r.revision;
	}
	// Puts this Audio's route into a packet that write() of the same speaker, place, reach and frame made at byte `at`: the bytes
	// are those write() would make now, and the frame's audio is not written again.
	void rewrite_route(Writer& w, size_t at) const
	{
		w.patch_u16(at + kRouteAt, uint16_t(paths | (reach << 8)));
		w.patch_u16(at + kRouteAt + 2, uint16_t(uint8_t(kind) | (quality << 8)));
		w.patch_u16(at + kRouteAt + 4, frequency);
		w.patch_u32(at + kRouteAt + 6, revision);
	}
	bool read(Reader& r)
	{
		using namespace voice_radio;
		speaker = r.u16();
		r.vec3(pos);
		paths = r.u8();
		reach = r.u8();
		kind = Kind(r.u8());
		quality = r.u8();
		frequency = r.u16();
		revision = r.u32();
		if (!frame.read(r) || speaker == kNoId || !(paths & (Acoustic | RadioPath)) || (paths & ~(Acoustic | RadioPath | Legacy)) ||
			((paths & Legacy) && !(paths & Acoustic)))
		{
			return false;
		}
		if ((paths & Acoustic) && (reach == 0 || !std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])))
		{
			return false;
		}
		return (paths & RadioPath) ? (kind == Kind::Rf || kind == Kind::Walkie) && quality && frequency_valid(frequency) && revision
								   : kind == Kind::None && !quality && !frequency && !revision;
	}
};
// The listeners of one frame by the route it takes to each: the relay delivers one packet per route. Its room is fixed and nothing
// is allocated: a frame has one listener per seat at most.
class Fanout
{
  public:
	void clear() { m_count = 0; }
	// False: no room for him (more listeners than seats); he is not added.
	bool add(const Route& route, PeerId to)
	{
		for (size_t i = 0; i < m_count; ++i)
		{
			Group& g = m_groups[i];
			if (g.route == route)
			{
				if (g.size >= g.to.size())
				{
					return false;
				}
				g.to[g.size++] = to;
				return true;
			}
		}
		if (m_count >= m_groups.size())
		{
			return false;
		}
		Group& g = m_groups[m_count++];
		g.route = route;
		g.to[0] = to;
		g.size = 1;
		return true;
	}
	size_t size() const { return m_count; }
	const Route& route(size_t i) const { return m_groups[i].route; }
	bool has(size_t i, PeerId to) const
	{
		const Group& g = m_groups[i];
		return std::find(g.to.begin(), g.to.begin() + g.size, to) != g.to.begin() + g.size;
	}

  private:
	struct Group
	{
		Route route;
		std::array<PeerId, kMaxPeerSlots> to{};
		size_t size = 0;
	};
	std::array<Group, kMaxPeerSlots> m_groups{};
	size_t m_count = 0;
};
// VoiceRadioUp (a map server -> the world server) and VoiceRadioDown (the world server -> the other map servers): a frame said
// into a walkie, for the walkies of the other maps on that frequency. speaker: his character (host numbering).
struct Walkie
{
	PeerId peer = kInvalidPeer;
	uint16_t speaker = kNoId;
	uint16_t frequency = 0;
	uint8_t interference = 0;
	uint8_t speech = 0;
	uint32_t sequence = 0;
	Encoded audio{};
	void write(Writer& w) const
	{
		w.u32(peer);
		w.u16(speaker);
		w.u16(frequency);
		w.u8(interference);
		w.u8(speech);
		w.u32(sequence);
		w.bytes(audio.data(), audio.size());
	}
	bool read(Reader& r)
	{
		peer = r.u32();
		speaker = r.u16();
		frequency = r.u16();
		interference = r.u8();
		speech = r.u8();
		sequence = r.u32();
		return r.bytes(audio.data(), audio.size()) && r.ok() && r.remaining() == 0 && peer < kMaxPeerSlots && speaker != kNoId &&
			   voice_radio::frequency_valid(frequency);
	}
};
// The root mean square of a frame, as the listener will hear it.
inline float rms_of(const Encoded& audio)
{
	double sum = 0.0;
	for (uint8_t byte : audio)
	{
		const double v = decode_mulaw(byte);
		sum += v * v;
	}
	return float(std::sqrt(sum / double(audio.size())));
}
// 48 kHz down to kRate: a second-order Butterworth low-pass at 7.5 kHz, then every third sample. The filter's state runs on from
// buffer to buffer of one capture; a new capture starts it at rest.
class Decimator
{
  public:
	static constexpr size_t kStep = kDenoiseRate / kRate;
	// `in` holds kSamples * kStep samples at 48 kHz.
	void run(const float* in, Pcm& out)
	{
		constexpr float b0 = 0.13994f, b1 = 0.27988f, b2 = 0.13994f, a1 = -0.699995f, a2 = 0.25950f;
		for (size_t i = 0, o = 0; i < kSamples * kStep; ++i)
		{
			const float x = in[i];
			const float y = b0 * x + m_z1;
			m_z1 = b1 * x - a1 * y + m_z2;
			m_z2 = b2 * x - a2 * y;
			if (i % kStep == kStep - 1)
			{
				out[o++] = int16_t(std::clamp(std::lround(y), -32768L, 32767L));
			}
		}
	}
	void reset() { m_z1 = m_z2 = 0.f; }

  private:
	float m_z1 = 0.f, m_z2 = 0.f;
};

// The values of configs\coop_voice.ltx [coop_voice]; the defaults stand when a line is missing or out of its bounds.
struct Settings
{
	float radius = 28.f; // m: who hears a speaker, and how the voice fades to the edge
	uint64_t position_fresh_ms = 500; // a relay takes a speaker's or a listener's reported position this old at most
	uint32_t prebuffer_frames = 2; // a stream starts to play with this many frames queued...
	uint64_t prebuffer_wait_ms = 40; // ...or this long after its first frame came
	uint64_t trace_interval_ms = 1000; // coop_voice_trace: one block of lines this often
	uint32_t capture_gain = 200; // percent: the microphone's samples before coop_voice_mic_volume
	// The reach of a voice by its loudness (immersive 1), decided by the relay from the audio itself: a frame below floor_db is a
	// whisper, the speaker's normal speech (normal_db, after his own calibration coop_voice_normal_db) the normal reach.
	bool immersive = true;
	float speech_normal_db = -30.f, speech_floor_db = -58.f;
	voice_radio::Reach reach;
	float mouth_height = 1.55f; // m above the feet: where a voice comes from
	float rf_range = 300.f; // m: an Rf set hears another of its map this far at most
	float electro_range = 50.f; // m: an electric anomaly disturbs a radio this far at most
	uint64_t interference_sample_ms = 250; // the decider looks for electric anomalies around a radio this often

	static constexpr float kMinReach = 1.f, kMaxReach = 255.f; // Audio::reach is one byte of metres

	static constexpr float kMinRadius = 1.f, kMaxRadius = 200.f;
	static constexpr uint64_t kMaxFreshMs = 5000;
	static constexpr uint32_t kMaxPrebufferFrames = uint32_t(kMaxQueuedSamples / kSamples);
	static constexpr uint64_t kMaxPrebufferWaitMs = 500;
	static constexpr uint64_t kMinTraceMs = 250, kMaxTraceMs = 60000;
	static constexpr uint32_t kMinCaptureGain = 25, kMaxCaptureGain = 800;

	// One line of the file: the value replaces the default when it is a number inside the bounds; false: the default stays.
	bool set(const char* key, double value)
	{
		if (!key || !std::isfinite(value))
		{
			return false;
		}
		const auto inside = [&](double lo, double hi) { return value >= lo && value <= hi; };
		if (std::strcmp(key, "radius") == 0 && inside(kMinRadius, kMaxRadius))
		{
			radius = float(value);
			return true;
		}
		if (std::strcmp(key, "position_fresh_ms") == 0 && inside(1, double(kMaxFreshMs)))
		{
			position_fresh_ms = uint64_t(value);
			return true;
		}
		if (std::strcmp(key, "prebuffer_frames") == 0 && inside(1, kMaxPrebufferFrames))
		{
			prebuffer_frames = uint32_t(value);
			return true;
		}
		if (std::strcmp(key, "prebuffer_wait_ms") == 0 && inside(0, double(kMaxPrebufferWaitMs)))
		{
			prebuffer_wait_ms = uint64_t(value);
			return true;
		}
		if (std::strcmp(key, "trace_interval_ms") == 0 && inside(double(kMinTraceMs), double(kMaxTraceMs)))
		{
			trace_interval_ms = uint64_t(value);
			return true;
		}
		if (std::strcmp(key, "capture_gain") == 0 && inside(kMinCaptureGain, kMaxCaptureGain))
		{
			capture_gain = uint32_t(value);
			return true;
		}
		if (std::strcmp(key, "immersive") == 0 && (value == 0 || value == 1))
		{
			immersive = value != 0;
			return true;
		}
		if (std::strcmp(key, "speech_normal_db") == 0 && inside(-55, -5))
		{
			speech_normal_db = float(value);
			return true;
		}
		if (std::strcmp(key, "speech_floor_db") == 0 && inside(-90, -30))
		{
			speech_floor_db = float(value);
			return true;
		}
		float* const reach_of[] = {&reach.whisper, &reach.quiet, &reach.normal, &reach.raised, &reach.shout};
		const char* const reach_keys[] = {"reach_whisper", "reach_quiet", "reach_normal", "reach_raised", "reach_shout"};
		for (size_t i = 0; i < 5; ++i)
		{
			if (std::strcmp(key, reach_keys[i]) == 0 && inside(kMinReach, kMaxReach))
			{
				*reach_of[i] = float(value);
				return true;
			}
		}
		if (std::strcmp(key, "mouth_height") == 0 && inside(0, 3))
		{
			mouth_height = float(value);
			return true;
		}
		if (std::strcmp(key, "rf_range") == 0 && inside(10, 2000))
		{
			rf_range = float(value);
			return true;
		}
		if (std::strcmp(key, "electro_range") == 0 && inside(1, 200))
		{
			electro_range = float(value);
			return true;
		}
		if (std::strcmp(key, "interference_sample_ms") == 0 && inside(50, 5000))
		{
			interference_sample_ms = uint64_t(value);
			return true;
		}
		return false;
	}
};

// The microphone's samples times the player's volume (percent) and the file's gain (percent), held inside 16 bits.
inline void apply_gain(Pcm& samples, int volume, uint32_t gain)
{
	const int64_t factor = int64_t(std::clamp(volume, 0, 200)) * int64_t(gain);
	if (factor == 10000)
	{
		return;
	}
	for (int16_t& v : samples)
	{
		v = int16_t(std::clamp<int64_t>(int64_t(v) * factor / 10000, -32768, 32767));
	}
}

inline float distance_squared(const float* a, const float* b)
{
	const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
	return x * x + y * y + z * z;
}
inline bool nearby(const float* a, const float* b, float radius)
{
	const float d = distance_squared(a, b);
	return std::isfinite(d) && std::isfinite(radius) && radius > 0.f && d < radius * radius;
}
inline float gain_at(const float* source, const float* listener, int volume, float radius)
{
	if (!nearby(source, listener, radius))
	{
		return 0.f;
	}
	return float(std::clamp(volume, 0, 100)) / 100.f * (1.f - std::sqrt(distance_squared(source, listener)) / radius);
}

// Why a frame went no further. A speaker's frame passes the relay of his level and then each listener; every refusal on the way
// is counted by its reason (coop_status prints the counts, coop_voice_trace the changes of each interval).
enum class Drop : uint8_t
{
	None,
	// --- the relay: the process that leads the speaker's level
	NotRelay, // this process leads no level, or its level is not up
	SpeakerAway, // the speaker's character is not on this level (another map, or still joining)
	NotPlaying, // the sender is no joined player
	Malformed, // the frame does not read
	OtherMap, // made on another map: its stamp is not the stamp of the level here
	NoCharacter, // the speaker has no character here
	NoPosition, // no fresh position of the speaker
	// --- a listener
	Off, // voice off here, no live session, no level, or no player of this process
	NotFromHost, // not from the relay of this player
	UnknownSpeaker, // no player of this world speaks with that character (the owners' table may not have come yet)
	NoListener, // no position of the local actor
	Echo, // the own voice, loopback off
	Muted,
	Silent, // out of reach: no gain
	Order, // not newer than the last frame of its stream: a duplicate or a late one
	Full, // every stream slot is taken
	Detuned, // by radio on a frequency or a tuning this listener is no longer on
	Count
};

inline const char* drop_name(Drop d)
{
	switch (d)
	{
	case Drop::None: return "none";
	case Drop::NotRelay: return "not_relay";
	case Drop::SpeakerAway: return "speaker_away";
	case Drop::NotPlaying: return "not_playing";
	case Drop::Malformed: return "malformed";
	case Drop::OtherMap: return "other_map";
	case Drop::NoCharacter: return "no_character";
	case Drop::NoPosition: return "no_position";
	case Drop::Off: return "off";
	case Drop::NotFromHost: return "not_from_host";
	case Drop::UnknownSpeaker: return "unknown_speaker";
	case Drop::NoListener: return "no_listener";
	case Drop::Echo: return "echo";
	case Drop::Muted: return "muted";
	case Drop::Silent: return "silent";
	case Drop::Order: return "order";
	case Drop::Full: return "full";
	case Drop::Detuned: return "detuned";
	case Drop::Count: break;
	}
	return "?";
}

// The counts of one station. Indexed by Drop; None counts the frames that went on.
class Drops
{
  public:
	void add(Drop d)
	{
		if (d < Drop::Count)
		{
			++m_n[size_t(d)];
		}
	}
	uint64_t of(Drop d) const { return d < Drop::Count ? m_n[size_t(d)] : 0; }
	uint64_t passed() const { return m_n[size_t(Drop::None)]; }
	uint64_t refused() const
	{
		uint64_t sum = 0;
		for (size_t i = 1; i < m_n.size(); ++i)
		{
			sum += m_n[i];
		}
		return sum;
	}
	// What changed since `before` (a copy taken at the last trace), each reason.
	Drops since(const Drops& before) const
	{
		Drops out;
		for (size_t i = 0; i < m_n.size(); ++i)
		{
			out.m_n[i] = m_n[i] >= before.m_n[i] ? m_n[i] - before.m_n[i] : m_n[i];
		}
		return out;
	}
	// " reason=count" for each reason with a count, into `out` (capacity bytes, always terminated).
	void describe(char* out, size_t capacity) const
	{
		if (!out || !capacity)
		{
			return;
		}
		out[0] = 0;
		size_t used = 0;
		for (size_t i = 1; i < m_n.size() && used + 1 < capacity; ++i)
		{
			if (!m_n[i])
			{
				continue;
			}
			const int n = std::snprintf(out + used, capacity - used, " %s=%llu", drop_name(Drop(i)),
										static_cast<unsigned long long>(m_n[i]));
			if (n < 0)
			{
				break;
			}
			used = std::min(capacity - 1, used + size_t(n));
		}
	}
	void clear() { m_n.fill(0); }

  private:
	std::array<uint64_t, size_t(Drop::Count)> m_n{};
};

// The world this process's voice belongs to: the session's world epoch and the simulator generation of this process. A level
// change, a load or a rejoin moves one of them, and then the capture, the queued audio and the order of every stream are of a
// world that is gone. Observed once a frame; the first observation only learns the world.
class WorldWatch
{
  public:
	bool changed(uint32_t epoch, uint32_t generation)
	{
		const bool moved = m_known && (epoch != m_epoch || generation != m_generation);
		m_known = true;
		m_epoch = epoch;
		m_generation = generation;
		return moved;
	}
	void clear() { *this = WorldWatch(); }

  private:
	bool m_known = false;
	uint32_t m_epoch = 0, m_generation = 0;
};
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

// Identity and locality are established before enqueue. Time and capacity bound both audio and the speaking list. A stream
// starts to play once it holds `prebuffer_frames` frames or `prebuffer_wait_ms` passed since its first one (network jitter of a
// few frames does not cut the first syllable into pieces); once it plays, it plays every frame it gets until it goes idle.
// What this listener chose for each speaker: a mute and a volume. They are kept by the speaker's peer, which stays the same
// through every world of a session, while his character is a new object in each world. A choice at its default is no entry;
// the table holds kMaxPeerSlots speakers at most.
class Choices
{
  public:
	static constexpr uint32_t kDefaultVolume = 100, kMaxVolume = 200; // percent of the voice as the distance leaves it

	bool mute(PeerId peer, bool on) { return change(peer, [&](Choice& c) { c.muted = on; }); }
	bool muted(PeerId peer) const
	{
		const auto it = m_choices.find(peer);
		return it != m_choices.end() && it->second.muted;
	}
	bool set_volume(PeerId peer, uint32_t percent)
	{
		return change(peer, [&](Choice& c) { c.volume = std::min(percent, kMaxVolume); });
	}
	uint32_t volume(PeerId peer) const
	{
		const auto it = m_choices.find(peer);
		return it == m_choices.end() ? kDefaultVolume : it->second.volume;
	}
	void forget(PeerId peer) { m_choices.erase(peer); }
	void clear() { m_choices.clear(); }
	size_t size() const { return m_choices.size(); }

  private:
	struct Choice
	{
		bool muted = false;
		uint32_t volume = kDefaultVolume;
	};
	template <class F> bool change(PeerId peer, F fn)
	{
		if (peer == kInvalidPeer)
		{
			return false;
		}
		auto it = m_choices.find(peer);
		if (it == m_choices.end())
		{
			if (m_choices.size() >= kMaxPeerSlots)
			{
				return false;
			}
			it = m_choices.emplace(peer, Choice()).first;
		}
		fn(it->second);
		if (!it->second.muted && it->second.volume == kDefaultVolume)
		{
			m_choices.erase(it);
		}
		return true;
	}
	std::map<PeerId, Choice> m_choices;
};

// How one frame of a speaker sounds to this listener. Through the air: the gain of each ear (distance, volumes, place between the
// ears already in), the send into the room's reverberation, and the walls between them (lowpass 1: none, smaller: muffled).
// Through a radio: its gain, its kind and quality (the colour, coop_voice_radio_rules.h Dsp) and its send. A plain gain is a voice
// in the middle, as before the radios.
struct Shape
{
	float left = 0.f, right = 0.f, send = 0.f, lowpass = 1.f;
	float radio_hiss = 0.f;
	float radio = 0.f, radio_send = 0.f, radio_quality = 1.f, radio_noise = 1.f;
	voice_radio::Kind kind = voice_radio::Kind::None;
	Shape() = default;
	Shape(float gain) : left(gain), right(gain) {} // implicit: a plain gain is a voice in the middle
	bool audible() const
	{
		const auto positive = [](float v) { return std::isfinite(v) && v > 0.f; };
		return positive(left) || positive(right) || (kind != voice_radio::Kind::None && positive(radio));
	}
};
// One 20 ms block of the mix: the two ears interleaved (left, right), and what goes into the reverberation.
struct Stereo
{
	std::array<int16_t, kSamples * 2> pcm{};
	std::array<int32_t, kSamples * 2> send{};
	int16_t left(size_t i) const { return pcm[i * 2]; }
	int16_t right(size_t i) const { return pcm[i * 2 + 1]; }
};

class Mixer
{
	struct Sample
	{
		int16_t left, right, send;
	};
	struct Stream
	{
		uint16_t local = kNoId;
		uint32_t sequence = 0;
		uint64_t received = 0;
		uint64_t first = 0; // when the stream (re)started
		bool playing = false;
		Shape last; // the shape of the last frame: the next one glides from it, no click at a change
		bool shaped = false;
		float muffled = 0.f; // the walls' filter
		voice_radio::Dsp dsp;
		std::deque<Sample> pcm;
	};
	static int16_t clamp16(float v) { return int16_t(std::clamp(v, -32768.f, 32767.f)); }

  public:
	void configure(uint32_t prebuffer_frames, uint64_t prebuffer_wait_ms)
	{
		m_prebuffer_samples = size_t(std::clamp<uint32_t>(prebuffer_frames, 1, uint32_t(kMaxQueuedSamples / kSamples))) * kSamples;
		m_prebuffer_wait_ms = prebuffer_wait_ms;
	}
	Drop enqueue(const Audio& a, uint16_t local, uint32_t map, uint64_t now, const Shape& shape, bool self, bool loopback)
	{
		if (a.frame.map != map)
		{
			return Drop::OtherMap;
		}
		if (local == kNoId)
		{
			return Drop::NoCharacter;
		}
		if (self && !loopback)
		{
			return Drop::Echo;
		}
		if (!shape.audible())
		{
			return Drop::Silent;
		}
		auto it = m_streams.find(a.speaker);
		const bool live = it != m_streams.end() && now >= it->second.received && now - it->second.received <= kStreamIdleMs;
		if (live && (a.frame.sequence == it->second.sequence ||
					 uint32_t(a.frame.sequence - it->second.sequence) >= 0x80000000u))
		{
			return Drop::Order;
		}
		if (it == m_streams.end() && m_streams.size() >= kMaxPeerSlots)
		{
			return Drop::Full;
		}
		Stream& s = m_streams[a.speaker];
		if (!live)
		{
			s = Stream(); // a new stream: its order, its queue and its start are its own
			s.first = now;
			s.dsp.random = uint32_t(a.speaker) * 2654435761u + 1u;
		}
		s.local = local;
		s.sequence = a.frame.sequence;
		s.received = now;
		const Shape from = s.shaped ? s.last : shape;
		const bool radio = shape.kind != voice_radio::Kind::None && shape.radio > 0.f;
		const bool dropout = radio && shape.radio_quality < 0.4f && s.dsp.noise() > 0.55f + shape.radio_quality;
		const float lowpass = std::clamp(shape.lowpass, 0.01f, 1.f);
		for (size_t i = 0; i < kSamples; ++i)
		{
			const float t = float(i + 1) / float(kSamples);
			const auto glide = [t](float a0, float b0) { return a0 + (b0 - a0) * t; };
			const float x = float(decode_mulaw(a.frame.audio[i]));
			s.muffled += lowpass * (x - s.muffled);
			const float air = lowpass >= 1.f ? x : s.muffled;
			const float set = radio ? s.dsp.process(x, shape.kind, shape.radio_quality, shape.radio_noise, dropout, shape.radio_hiss) : 0.f;
			const float radio_gain = glide(from.radio, shape.radio), radio_send = glide(from.radio_send, shape.radio_send);
			const float left = air * glide(from.left, shape.left) + set * radio_gain;
			const float right = air * glide(from.right, shape.right) + set * radio_gain;
			const float send = air * glide(from.send, shape.send) + set * radio_send;
			s.pcm.push_back({clamp16(left), clamp16(right), clamp16(send)}); // the room hears one voice
		}
		s.last = shape;
		s.shaped = true;
		while (s.pcm.size() > kMaxQueuedSamples)
		{
			s.pcm.pop_front(); // a listener that plays slower than the speaker talks hears the newest audio
			++m_trimmed;
		}
		return Drop::None;
	}
	bool mix(Stereo& out, uint64_t now)
	{
		expire(now);
		std::array<int32_t, kSamples * 2> sum{};
		out.send.fill(0);
		bool any = false;
		for (auto& entry : m_streams)
		{
			Stream& s = entry.second;
			if (!s.playing && s.pcm.size() < m_prebuffer_samples && now - s.first < m_prebuffer_wait_ms)
			{
				continue;
			}
			s.playing = s.playing || !s.pcm.empty();
			auto& q = s.pcm;
			for (size_t i = 0; i < kSamples && !q.empty(); ++i)
			{
				sum[i * 2] += q.front().left;
				sum[i * 2 + 1] += q.front().right;
				out.send[i * 2] += q.front().send;
				out.send[i * 2 + 1] += q.front().send;
				q.pop_front();
				any = true;
			}
		}
		for (size_t i = 0; i < sum.size(); ++i)
		{
			out.pcm[i] = int16_t(std::clamp(sum[i], -32768, 32767));
		}
		return any;
	}
	// Samples dropped at the front of a full queue since the last reset.
	uint64_t trimmed() const { return m_trimmed; }
	bool speaking(uint16_t local, uint64_t now) const
	{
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
			if (now >= entry.second.received &&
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
	// The stream of this character goes: its audio, its order, its start.
	void forget(uint16_t local)
	{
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
	// The streams go: their audio, their order, their start.
	void clear_audio() { m_streams.clear(); }
	void reset()
	{
		m_streams.clear();
		m_trimmed = 0;
	}

  private:
	std::map<uint16_t, Stream> m_streams;
	size_t m_prebuffer_samples = 2 * kSamples;
	uint64_t m_prebuffer_wait_ms = 40;
	uint64_t m_trimmed = 0;
};
} // namespace voice
} // namespace coop
