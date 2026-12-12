#pragma once

// Pure C++17, header-only: the optics of the lens view (picture in picture). The engine renders the scene a second time through a
// narrow camera for the lens; these rules turn an optic's numbers into that camera, the look speed behind the lens and the
// eye-box shading a lens shader reads. No state: the caller keeps the values between frames.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace coop::pip
{
constexpr float kMinMagnification = 1.f;
constexpr float kMaxMagnification = 64.f;
constexpr float kMinFovDeg = 0.1f; // the narrowest lens view
constexpr float kMaxFovDeg = 170.f;
constexpr float kMaxObjectiveMm = 120.f;
constexpr float kMinEyeReliefMm = 10.f;
constexpr float kMaxEyeReliefMm = 1000.f; // a long eye relief pistol scope stays inside
constexpr float kEyePupilMm = 4.f; // a daylight eye pupil
constexpr float kDefaultObjectiveMm = 40.f; // a section that names only the magnification
constexpr float kDefaultEyeReliefMm = 80.f;
constexpr float kDriftRate = 2.f; // per second: a steady misalignment of the aim leaves the eye box in about half a second
constexpr float kPi = 3.14159265358979f;

// One optic as a script declares it: the magnification range, the objective lens diameter and the eye relief.
struct Optic
{
	float mag_min;
	float mag_max;
	float objective_mm;
	float eye_relief_mm;
};

inline float deg_to_rad(float deg)
{
	return deg * (kPi / 180.f);
}

inline float rad_to_deg(float rad)
{
	return rad * (180.f / kPi);
}

inline bool finite_all(float a, float b, float c, float d)
{
	return std::isfinite(a) && std::isfinite(b) && std::isfinite(c) && std::isfinite(d);
}

inline bool valid(const Optic& o)
{
	return finite_all(o.mag_min, o.mag_max, o.objective_mm, o.eye_relief_mm) && o.mag_min >= kMinMagnification &&
		o.mag_max >= o.mag_min && o.mag_max <= kMaxMagnification && o.objective_mm > 0.f &&
		o.objective_mm <= kMaxObjectiveMm && o.eye_relief_mm >= kMinEyeReliefMm && o.eye_relief_mm <= kMaxEyeReliefMm;
}

// Whether the optic kept for object `kept_id` of section `kept_section` is the optic of object `id` of `section`. An object id is
// reused after the object goes, so the section is checked too; an empty `kept_section` (a script's optic, bound at its first frame
// in the hands) checks the id alone.
inline bool optic_belongs(uint16_t kept_id, const char* kept_section, uint16_t id, const char* section)
{
	if (kept_id != id || !section)
		return false;
	return !kept_section || !*kept_section || std::strcmp(kept_section, section) == 0;
}

// A section's magnification line: one number ("4") or a range ("1.5, 6"), spaces allowed around them. False, `lo` and `hi`
// untouched, for anything else; whether the numbers make an optic is valid()'s question.
inline bool parse_magnification(const char* text, float& lo, float& hi)
{
	if (!text)
		return false;
	auto number = [](const char*& p, float& out) {
		while (*p == ' ' || *p == '\t')
			++p;
		char* end = nullptr;
		out = std::strtof(p, &end);
		if (end == p)
			return false;
		p = end;
		while (*p == ' ' || *p == '\t')
			++p;
		return true;
	};
	const char* p = text;
	float a = 0.f;
	float b = 0.f;
	if (!number(p, a))
		return false;
	b = a;
	if (*p == ',')
	{
		++p;
		if (!number(p, b))
			return false;
	}
	if (*p)
		return false;
	lo = a;
	hi = b;
	return true;
}

// The magnification the optic can show nearest to `mag`; a NaN asks for the lowest.
inline float clamp_magnification(const Optic& o, float mag)
{
	if (!std::isfinite(mag))
		return o.mag_min;
	return std::clamp(mag, o.mag_min, o.mag_max);
}

// The view angle that shows the scene `mag` times larger than a view of `base_fov_deg`: the tangent of the half angle shrinks by
// the magnification (a plain ratio of angles is wrong for a wide base view). Below 1x or not a number, the base view is kept.
inline float fov_for_magnification(float base_fov_deg, float mag)
{
	const float base = std::isfinite(base_fov_deg) ? std::clamp(base_fov_deg, kMinFovDeg, kMaxFovDeg) : kMaxFovDeg;
	if (!std::isfinite(mag) || mag <= kMinMagnification)
		return base;
	const float fov = rad_to_deg(2.f * std::atan(std::tan(deg_to_rad(base) * 0.5f) / mag));
	return std::clamp(fov, kMinFovDeg, base);
}

// How much narrower a view of `view_fov_deg` is than one of `main_fov_deg`: the ratio of the half-angle tangents, the factor on
// both axes of the main projection that gives the lens view (near, far and aspect stay). Anything not a sane angle keeps 1.
inline bool sane_fov(float deg)
{
	return std::isfinite(deg) && deg >= kMinFovDeg && deg <= kMaxFovDeg;
}

inline float projection_scale(float main_fov_deg, float view_fov_deg)
{
	if (!sane_fov(main_fov_deg) || !sane_fov(view_fov_deg))
		return 1.f;
	return std::tan(deg_to_rad(main_fov_deg) * 0.5f) / std::tan(deg_to_rad(view_fov_deg) * 0.5f);
}

// The part of the screen about its centre (of the half height) that a settled scope lens and the image it samples stay inside.
constexpr float kScreenLensCover = 0.6f;

// The part of the lens angle the lens pass draws about the centre, as a share of the half-angle tangent. A scene drawn at
// `render_px` of the `display_px` the lenses sample (an upscaler) spends its pixels on the lens part of the screen, but never
// on less than one scene pixel per display pixel. A lens view another reader samples whole (`screen_lens` false), a scene at
// the display's size or a broken size: the whole angle (1).
inline float lens_cover(bool screen_lens, uint32_t render_px, uint32_t display_px)
{
	if (!screen_lens || render_px == 0 || render_px >= display_px)
		return 1.f;
	return std::max(float(render_px) / float(display_px), kScreenLensCover);
}

// The angle that holds `cover` of `fov_deg` about the centre: the half-angle tangent times the cover. Anything not a sane angle
// or a cover outside (0, 1] keeps the angle.
inline float cover_fov(float fov_deg, float cover)
{
	if (!sane_fov(fov_deg) || !(cover > 0.f && cover <= 1.f))
		return fov_deg;
	return rad_to_deg(2.f * std::atan(cover * std::tan(deg_to_rad(fov_deg) * 0.5f)));
}

// The factor on the mouse look while the eye is behind the lens: the scene moves across the lens as it would across a view of
// `view_fov_deg`, times the player's own `user_scale`. Anything not a sane angle or scale keeps the stock look (1).
inline float look_scale(float main_fov_deg, float view_fov_deg, float user_scale)
{
	if (!std::isfinite(user_scale) || user_scale <= 0.f || !sane_fov(main_fov_deg) || !sane_fov(view_fov_deg))
		return 1.f;
	return user_scale / projection_scale(main_fov_deg, view_fov_deg);
}

// The angle the stock zoom gives the main camera (CActor::currentFOV) for a weapon of `zoom_factor` aimed from a view of
// `base_fov_deg`: a scope takes 0.75 of its factor, iron sights (factor 0) shrink the half-angle tangent by
// `ironsights_factor`. A stock lens is drawn at this angle, so it shows what the stock zoom showed.
inline float stock_zoom_fov(float base_fov_deg, float zoom_factor, float ironsights_factor)
{
	if (zoom_factor == 0.f)
		return rad_to_deg(std::atan(std::tan(deg_to_rad(base_fov_deg) * 0.5f) / ironsights_factor)) * 2.f;
	return zoom_factor * 0.75f;
}

// The lens view's angle for a stock lens: a lens that samples the stock second view keeps that view's angle; a lens material
// that samples the frame shows the stock zoomed angle.
inline float stock_lens_fov(bool second_view, float second_view_fov_deg, float zoom_fov_deg)
{
	return second_view ? second_view_fov_deg : zoom_fov_deg;
}

// The factor on the mouse look of a camera of `camera_fov_deg` behind a stock lens: the stock look scaled by the zoomed camera's
// angle over g_fov, and the camera now keeps its own angle, so the factor gives back `stock_fov_deg` over the camera's. Anything
// not a sane angle keeps 1.
inline float stock_look_scale(float camera_fov_deg, float stock_fov_deg)
{
	if (!sane_fov(camera_fov_deg) || !sane_fov(stock_fov_deg))
		return 1.f;
	return stock_fov_deg / camera_fov_deg;
}

// One frame of an exponential approach toward `target`: the same path at any frame rate. A rate of 0 or less, an endless step or a
// current value that is not a number lands on the target.
inline float approach(float current, float target, float rate_per_s, float dt_s)
{
	if (!std::isfinite(current) || rate_per_s <= 0.f || !std::isfinite(dt_s))
		return target;
	if (dt_s <= 0.f)
		return current;
	return current + (target - current) * (1.f - std::exp(-rate_per_s * dt_s));
}

// A zoom moves evenly in ratio (2x to 4x takes as long as 4x to 8x), so the approach runs on the logarithm.
inline float step_magnification(float current, float target, float rate_per_s, float dt_s)
{
	const float from = std::log(std::max(current, kMinMagnification));
	const float to = std::log(std::max(target, kMinMagnification));
	return std::exp(approach(from, to, rate_per_s, dt_s));
}

// The shared area of two circles `d` apart, as a share of the smaller one.
inline float circle_overlap(float r1, float r2, float d)
{
	const float lesser = std::min(r1, r2);
	const float greater = std::max(r1, r2);
	if (!(lesser > 0.f))
		return 0.f;
	d = std::abs(d);
	if (d >= r1 + r2)
		return 0.f;
	if (d <= greater - lesser)
		return 1.f;
	const float a1 = r1 * r1 * std::acos(std::clamp((d * d + r1 * r1 - r2 * r2) / (2.f * d * r1), -1.f, 1.f));
	const float a2 = r2 * r2 * std::acos(std::clamp((d * d + r2 * r2 - r1 * r1) / (2.f * d * r2), -1.f, 1.f));
	const float k = (-d + r1 + r2) * (d + r1 - r2) * (d - r1 + r2) * (d + r1 + r2);
	const float area = a1 + a2 - 0.5f * std::sqrt(std::max(k, 0.f));
	return std::clamp(area / (kPi * lesser * lesser), 0.f, 1.f);
}

// What the eye gets through the optic: the dark share of the eye pupil outside the exit pupil, the direction the eye sits off
// the axis (unit, screen right and up; zero when centred) and the exit pupil diameter.
struct EyeBox
{
	float shadow;
	float dir_x;
	float dir_y;
	float exit_pupil_mm;
};

inline EyeBox eye_box(const Optic& o, float mag, float offset_x_mm, float offset_y_mm)
{
	const float exit_pupil = o.objective_mm / clamp_magnification(o, mag);
	const float d = std::hypot(offset_x_mm, offset_y_mm);
	const float shadow = 1.f - circle_overlap(kEyePupilMm * 0.5f, exit_pupil * 0.5f, d);
	if (!(d > 1e-6f))
		return {shadow, 0.f, 0.f, exit_pupil};
	return {shadow, offset_x_mm / d, offset_y_mm / d, exit_pupil};
}

// The aim misalignment: the barrel direction along the camera's right and up axes (sines of the small angles).
struct Drift
{
	float x;
	float y;
};

// The slow baseline of the misalignment: a weapon whose model is not aimed exactly along the camera keeps its eye centred.
inline Drift follow(Drift base, Drift now, float rate_per_s, float dt_s)
{
	return {approach(base.x, now.x, rate_per_s, dt_s), approach(base.y, now.y, rate_per_s, dt_s)};
}

// The eye's place off the exit pupil: a change of aim by an angle moves the exit pupil by about that angle times the eye relief.
inline Drift eye_offset_mm(Drift base, Drift now, float eye_relief_mm)
{
	return {(now.x - base.x) * eye_relief_mm, (now.y - base.y) * eye_relief_mm};
}
} // namespace coop::pip
