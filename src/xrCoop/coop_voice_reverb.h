#pragma once

#include "coop_voice_acoustics.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace coop
{
namespace voice_reverb
{
constexpr std::size_t kSampleRate = 16000;
constexpr std::size_t kFrameSamples = 320;
constexpr std::size_t kMaxTailSamples = kSampleRate * 2;
constexpr std::uint32_t kEaxEnvironmentGeneric = 0;
constexpr std::uint32_t kEaxEnvironmentRoom = 2;
constexpr std::uint32_t kEaxEnvironmentStoneCorridor = 13;
constexpr std::uint32_t kEaxEnvironmentAlley = 14;
constexpr std::uint32_t kEaxEnvironmentForest = 15;
constexpr std::uint32_t kEaxEnvironmentCity = 16;
constexpr std::uint32_t kEaxEnvironmentParkingLot = 20;
constexpr std::uint32_t kEaxEnvironmentSewerPipe = 21;
constexpr std::size_t kShortestCombDelaySamples = 149;
constexpr std::size_t kLargestCombDelaySamples = 307;
constexpr std::size_t kMaxDiffuseOnsetSamples = kSampleRate / 20;
constexpr std::size_t kPredelayBufferFrames = 1024;
constexpr float kMaxWetGain = 0.36f;
constexpr float kMaxDecaySeconds = 1.6f;
constexpr float kOutdoorReflectionRange = 8.f;
constexpr float kMaxOutdoorTransmission = 0.9f;
static_assert(kMaxDiffuseOnsetSamples - kShortestCombDelaySamples < kPredelayBufferFrames);
static_assert((kPredelayBufferFrames & (kPredelayBufferFrames - 1)) == 0);

inline std::uint32_t environment_id(std::uint32_t id, const char* name) noexcept
{
	// The shipped room preset uses the generic ID, which is also used outdoors.
	return id == kEaxEnvironmentGeneric && name && std::string_view{name} == "room" ?
		kEaxEnvironmentRoom : id;
}

inline bool is_indoor_environment(std::uint32_t environment) noexcept
{
	return (environment >= 1 && environment <= kEaxEnvironmentStoneCorridor) ||
		environment == kEaxEnvironmentSewerPipe;
}

struct Parameters
{
	float wet = 0.f;
	float feedback = 0.f;
	float decay_seconds = 0.f;
	float damping = 0.f;
	float diffusion = 0.f;
	float density = 0.f;
	float injection = 0.f;
	float predelay_samples = 0.f;
	float crossfeed = kDefaultAcousticProfile.crossfeed;
};

struct PlaybackWork
{
	bool sample_environment = true;
	bool process_audio = false;
};

inline PlaybackWork playback_work(std::size_t queued_samples, bool has_tail) noexcept
{
	return {true, queued_samples != 0 || has_tail};
}

inline float feedback_for(float decay_seconds) noexcept
{
	const float longest_delay = float(kLargestCombDelaySamples) / float(kSampleRate);
	return std::min(std::pow(0.001f, longest_delay / decay_seconds), 0.92f);
}

inline float predelay_for(float onset_seconds) noexcept
{
	const float onset = onset_seconds * float(kSampleRate);
	return std::clamp(onset, float(kShortestCombDelaySamples), float(kMaxDiffuseOnsetSamples)) -
		float(kShortestCombDelaySamples);
}

inline Parameters parameters(std::uint32_t environment, float room_gain, float reverb_gain,
	float decay_seconds, float room_hf_gain = 1.f, float decay_hf_ratio = 1.f, float density = 1.f,
	float diffusion = 1.f, float reflections_gain = 0.f, float reflections_delay = 0.f,
	float late_reverb_delay = 0.f, const AcousticProfile& profile = kDefaultAcousticProfile) noexcept
{
	if (!is_indoor_environment(environment) || !std::isfinite(room_gain) ||
		!std::isfinite(reverb_gain) || !std::isfinite(decay_seconds) || !std::isfinite(room_hf_gain) ||
		!std::isfinite(decay_hf_ratio) || !std::isfinite(density) || !std::isfinite(diffusion) ||
		!std::isfinite(reflections_gain) || !std::isfinite(reflections_delay) ||
		!std::isfinite(late_reverb_delay))
		return {};

	room_gain = std::clamp(room_gain, 0.f, 1.f);
	reverb_gain = std::clamp(reverb_gain, 0.f, 1.f);
	room_hf_gain = std::clamp(room_hf_gain, 0.f, 1.f);
	decay_hf_ratio = std::clamp(decay_hf_ratio, 0.f, 2.f);
	density = std::clamp(density, 0.f, 1.f);
	diffusion = std::clamp(diffusion, 0.f, 1.f);
	reflections_gain = std::clamp(reflections_gain, 0.f, 3.f);
	reflections_delay = std::clamp(reflections_delay, 0.f, 0.3f);
	late_reverb_delay = std::clamp(late_reverb_delay, 0.f, 0.1f);
	const float early = room_gain * reflections_gain * 0.04f;
	const float late = room_gain * reverb_gain * 1.05f;
	const float wet = std::min((early + late) * profile.gain, kMaxWetGain);
	if (wet <= 0.002f)
		return {};

	const float decay = std::clamp(std::clamp(decay_seconds, 0.2f, 1.2f) * profile.decay, 0.15f, kMaxDecaySeconds);
	const float spectral_gain = 0.83f * room_hf_gain * std::sqrt(decay_hf_ratio);
	const float damping = std::clamp(0.15f + spectral_gain * profile.damping, 0.15f, 0.98f);
	const float injection = std::clamp(0.5f + 0.5f * density + 0.05f * reflections_gain, 0.25f, 1.f);
	// The network already has an onset delay. A bounded predelay moves the diffuse response.
	const float predelay = predelay_for(reflections_delay + late_reverb_delay + profile.predelay_ms / 1000.f);
	return {wet, feedback_for(decay), decay, damping, diffusion, density, injection, predelay, profile.crossfeed};
}

inline bool outdoor_reflective_surface(bool passable, float sound_transmission) noexcept
{
	return !passable && sound_transmission >= 0.f && sound_transmission < kMaxOutdoorTransmission;
}

inline Parameters outdoor_parameters(float nearest, const AcousticProfile& profile) noexcept
{
	if (!(nearest >= 0.f && nearest < kOutdoorReflectionRange))
		return {};

	const float proximity = 1.f - nearest / kOutdoorReflectionRange;
	const float wet = 0.085f * proximity * profile.gain;
	const float decay = std::clamp(0.18f * profile.decay, 0.12f, 0.26f);
	const float damping = 0.6f * profile.damping;
	// Reflections travel to the surface and back.
	constexpr float sound_speed = 343.f;
	const float predelay = predelay_for(2.f * nearest / sound_speed);
	return {wet, feedback_for(decay), decay, damping, 0.62f, 0.52f, 0.72f, predelay, profile.crossfeed};
}

inline Parameters blend(const Parameters& from, const Parameters& to, float amount) noexcept
{
	amount = std::clamp(amount, 0.f, 1.f);
	const auto lerp = [amount](float a, float b) { return a + (b - a) * amount; };
	return {lerp(from.wet, to.wet), lerp(from.feedback, to.feedback),
		lerp(from.decay_seconds, to.decay_seconds), lerp(from.damping, to.damping),
		lerp(from.diffusion, to.diffusion), lerp(from.density, to.density),
		lerp(from.injection, to.injection), lerp(from.predelay_samples, to.predelay_samples),
		lerp(from.crossfeed, to.crossfeed)};
}

class EnvironmentGate
{
public:
	float update(bool indoor, bool valid, std::uint64_t now_ms) noexcept
	{
		const std::uint64_t elapsed = m_has_update && now_ms >= m_last_update ? now_ms - m_last_update : 0;
		m_last_update = now_ms;
		m_has_update = true;
		if (valid)
		{
			// Start fresh speech with the current room. Use hysteresis while updates are continuous.
			if (!m_has_valid_sample || elapsed >= kEnvironmentFadeMs)
			{
				m_indoor = indoor;
				m_send = indoor ? 1.f : 0.f;
			}
			m_has_valid_sample = true;
			m_last_valid_sample = now_ms;
			set_candidate(indoor, now_ms);
		}
		else if (!m_has_valid_sample ||
			(now_ms >= m_last_valid_sample && now_ms - m_last_valid_sample >= kInvalidHoldMs))
		{
			set_candidate(false, now_ms);
		}

		if (m_candidate != m_indoor && now_ms >= m_candidate_since &&
			now_ms - m_candidate_since >= kEnvironmentConfirmMs)
			m_indoor = m_candidate;

		const float step = std::clamp(float(elapsed) / float(kEnvironmentFadeMs), 0.f, 1.f);
		m_send = std::clamp(m_send + (m_indoor ? step : -step), 0.f, 1.f);
		return m_send;
	}

	void clear() noexcept { *this = {}; }

private:
	static constexpr std::uint64_t kEnvironmentConfirmMs = 350;
	static constexpr std::uint64_t kEnvironmentFadeMs = 600;
	static constexpr std::uint64_t kInvalidHoldMs = 500;

	void set_candidate(bool indoor, std::uint64_t now_ms) noexcept
	{
		if (indoor == m_candidate)
			return;
		m_candidate = indoor;
		m_candidate_since = now_ms;
	}

	bool m_has_valid_sample = false;
	bool m_has_update = false;
	bool m_candidate = false;
	bool m_indoor = false;
	std::uint64_t m_candidate_since = 0;
	std::uint64_t m_last_valid_sample = 0;
	std::uint64_t m_last_update = 0;
	float m_send = 0.f;
};

template <std::size_t Delay>
class Comb
{
public:
	float read() const noexcept { return m_buffer[m_cursor]; }

	void write(float input) noexcept
	{
		m_buffer[m_cursor] = input;
		if (++m_cursor == Delay)
			m_cursor = 0;
	}

	void clear() noexcept
	{
		m_buffer.fill(0.f);
		m_cursor = 0;
	}

private:
	std::array<float, Delay> m_buffer{};
	std::size_t m_cursor = 0;
};

template <std::size_t Delay>
class Allpass
{
public:
	float process(float input, float gain) noexcept
	{
		const float delayed = m_buffer[m_cursor];
		const float output = delayed - input * gain;
		m_buffer[m_cursor] = input + output * gain;
		if (++m_cursor == Delay)
			m_cursor = 0;
		return output;
	}

	void clear() noexcept
	{
		m_buffer.fill(0.f);
		m_cursor = 0;
	}

private:
	std::array<float, Delay> m_buffer{};
	std::size_t m_cursor = 0;
};

template <std::size_t D0, std::size_t D1, std::size_t D2, std::size_t D3, std::size_t A0,
	std::size_t A1>
class Channel
{
public:
	float process(float input, const Parameters& settings) noexcept
	{
		const float delayed[4] = {m_comb0.read(), m_comb1.read(), m_comb2.read(), m_comb3.read()};
		const float sum = delayed[0] + delayed[1] + delayed[2] + delayed[3];
		const float mixed[4] = {sum * 0.5f - delayed[0], sum * 0.5f - delayed[1],
			sum * 0.5f - delayed[2], sum * 0.5f - delayed[3]};
		for (std::size_t i = 0; i < 4; ++i)
			m_damped[i] += settings.damping * (mixed[i] - m_damped[i]);
		const float injection = input * settings.injection;
		m_comb0.write(injection + m_damped[0] * settings.feedback);
		m_comb1.write(injection + m_damped[1] * settings.feedback);
		m_comb2.write(injection + m_damped[2] * settings.feedback);
		m_comb3.write(injection + m_damped[3] * settings.feedback);
		const float late = sum * 0.25f;
		const float first = m_diffuser0.process(late, 0.2f + 0.55f * settings.diffusion);
		return m_diffuser1.process(first, 0.2f + 0.55f * settings.density);
	}

	void clear() noexcept
	{
		m_comb0.clear();
		m_comb1.clear();
		m_comb2.clear();
		m_comb3.clear();
		m_damped.fill(0.f);
		m_diffuser0.clear();
		m_diffuser1.clear();
	}

private:
	Comb<D0> m_comb0;
	Comb<D1> m_comb1;
	Comb<D2> m_comb2;
	Comb<D3> m_comb3;
	std::array<float, 4> m_damped{};
	Allpass<A0> m_diffuser0;
	Allpass<A1> m_diffuser1;
};

class Processor
{
public:
	void clear() noexcept
	{
		if (!has_tail())
			return;
		m_left.clear();
		m_right.clear();
		m_predelay_input.fill({});
		m_predelay_cursor = 0;
		m_predelay = 0;
		m_tail_samples = 0;
		m_wet = 0.f;
		m_feedback = 0.f;
	}

	bool has_tail() const noexcept { return m_tail_samples != 0; }

	void process(const std::int32_t* send, std::int32_t* wet, std::size_t frames,
		const Parameters& settings) noexcept
	{
		if (!wet || frames == 0)
			return;
		if (!std::isfinite(settings.wet) || !std::isfinite(settings.feedback) ||
			!std::isfinite(settings.decay_seconds) || !std::isfinite(settings.damping) ||
			!std::isfinite(settings.diffusion) || !std::isfinite(settings.density) ||
			!std::isfinite(settings.injection) || !std::isfinite(settings.predelay_samples) ||
			!std::isfinite(settings.crossfeed) || settings.wet < 0.f ||
			settings.feedback < 0.f || settings.feedback >= 1.f)
		{
			clear();
			std::fill_n(wet, frames * 2, 0);
			return;
		}

		const float target_wet = std::min(settings.wet, kMaxWetGain);
		const bool can_inject = send && target_wet > 0.f;
		const bool has_input = can_inject &&
			std::any_of(send, send + frames * 2, [](std::int32_t sample) { return sample != 0; });
		const std::size_t target_delay = target_wet > 0.f ? std::size_t(std::clamp(settings.predelay_samples,
			0.f, float(kMaxDiffuseOnsetSamples - kShortestCombDelaySamples)) + 0.5f) : m_predelay;
		if (has_input)
		{
			if (!has_tail())
				m_predelay = target_delay;
			const std::size_t decay_samples =
				std::min(kMaxTailSamples,
					std::size_t(std::clamp(settings.decay_seconds, 0.12f, kMaxDecaySeconds) * float(kSampleRate)));
			const std::size_t tail = kLargestCombDelaySamples + std::max(m_predelay, target_delay) + decay_samples;
			m_tail_samples = std::max(m_tail_samples, tail);
		}
		else if (!has_tail())
		{
			std::fill_n(wet, frames * 2, 0);
			return;
		}

		const float feedback_target = target_wet > 0.f ? settings.feedback : m_feedback;
		const float wet_step = (target_wet - m_wet) / float(frames);
		const float feedback_step = (feedback_target - m_feedback) / float(frames);
		const float delay_mix_step = 1.f / float(frames);
		const float crossfeed = std::clamp(settings.crossfeed, 0.f, 0.35f);
		const float separation = 1.f - crossfeed;
		float delay_mix = 0.f;
		Parameters current = settings;
		current.feedback = m_feedback;
		constexpr std::size_t delay_mask = kPredelayBufferFrames - 1;
		for (std::size_t i = 0; i < frames; ++i)
		{
			const float input_left = can_inject ? float(send[i * 2]) : 0.f;
			const float input_right = can_inject ? float(send[i * 2 + 1]) : 0.f;
			m_predelay_input[m_predelay_cursor] = {input_left, input_right};
			auto delayed = m_predelay_input[(m_predelay_cursor - m_predelay) & delay_mask];
			if (m_predelay != target_delay)
			{
				const auto& next = m_predelay_input[(m_predelay_cursor - target_delay) & delay_mask];
				delay_mix += delay_mix_step;
				delayed[0] += (next[0] - delayed[0]) * delay_mix;
				delayed[1] += (next[1] - delayed[1]) * delay_mix;
			}
			m_predelay_cursor = (m_predelay_cursor + 1) & delay_mask;
			current.feedback += feedback_step;
			const float late_left = m_left.process(delayed[0], current);
			const float late_right = m_right.process(delayed[1], current);
			const float wet_left = late_left * separation + late_right * crossfeed;
			const float wet_right = late_right * separation + late_left * crossfeed;

			m_wet += wet_step;
			wet[i * 2] = std::int32_t(std::lround(wet_left * m_wet));
			wet[i * 2 + 1] = std::int32_t(std::lround(wet_right * m_wet));
		}
		m_wet = target_wet;
		m_feedback = feedback_target;
		m_predelay = target_delay;

		if (m_tail_samples > frames)
			m_tail_samples -= frames;
		else
			clear();
	}

private:
	Channel<kShortestCombDelaySamples, 211, 263, 293, 53, 97> m_left;
	Channel<163, 223, 277, kLargestCombDelaySamples, 61, 103> m_right;
	std::array<std::array<float, 2>, kPredelayBufferFrames> m_predelay_input{};
	std::size_t m_predelay_cursor = 0;
	std::size_t m_predelay = 0;
	std::size_t m_tail_samples = 0;
	float m_wet = 0.f;
	float m_feedback = 0.f;
};
} // namespace voice_reverb
} // namespace coop
