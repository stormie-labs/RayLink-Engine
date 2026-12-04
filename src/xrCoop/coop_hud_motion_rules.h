// Anomaly Coop: what a first-person item does when its model does not fit its section (xrGame/player_hud.cpp).
//
// Rule: an item whose model lacks the motion its section asks for falls back the stock way (the model's "idle"); when that is
// missing too, the item plays the motion its section plays for anm_idle; when the model has none of these, no item motion
// starts and the item keeps its pose. A HUD visual that is a skeleton without motions is shown in its bind pose; a visual
// without bones stays refused. Each such section is written to the log once.
//
// Why: stock stops the game in all these cases. A mod update that ships a model whose motion names differ from its section, or
// a rigid model for a scope variant, then stopped every player who took the weapon, every client that met a stalker carrying
// it, and the servers that bring that stalker online. The hands still play their own motion, so the weapon stays usable; only
// the item model's own animation is lost. A model that fits its section takes exactly the stock path.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace coop
{
namespace hud_motion
{
// How a HUD item visual is used.
enum class Visual : unsigned char
{
	Animated, // an animated skeleton: the stock path
	BindPose, // a skeleton without motions: shown in its bind pose, no item motion plays
	Refused, // no bones: it cannot carry the item (stock stops)
};

constexpr Visual visual_use(bool animated, bool skeleton)
{
	return animated ? Visual::Animated : skeleton ? Visual::BindPose : Visual::Refused;
}

// The motion stock falls back to when the asked one is missing.
constexpr const char* kModelIdle = "idle";

// Which motion the item model plays.
enum class ItemMotion : unsigned char
{
	Asked, // the motion the section asks for (stock)
	ModelIdle, // the model's own "idle" (stock)
	SectionIdle, // the item motion the section plays for anm_idle
	HoldPose, // no item motion starts; the item keeps its pose
};

// has_cycle(name) answers whether the item model has the cycle `name`. Empty names are never looked up.
template <class HasCycle>
ItemMotion pick_item_motion(const char* asked, const char* section_idle, HasCycle&& has_cycle)
{
	if (asked && *asked && has_cycle(asked))
		return ItemMotion::Asked;
	if (has_cycle(kModelIdle))
		return ItemMotion::ModelIdle;
	if (section_idle && *section_idle && has_cycle(section_idle))
		return ItemMotion::SectionIdle;
	return ItemMotion::HoldPose;
}

// The name of the picked motion; null when the item keeps its pose.
inline const char* item_motion_name(ItemMotion pick, const char* asked, const char* section_idle)
{
	switch (pick)
	{
	case ItemMotion::Asked:
		return asked;
	case ItemMotion::ModelIdle:
		return kModelIdle;
	case ItemMotion::SectionIdle:
		return section_idle;
	default:
		return nullptr;
	}
}

// The sections already written to the log. first() is true once per section; the list is bounded so a broken mod pack cannot
// grow it without limit (sections past the bound are not logged again).
class Reported
{
public:
	static constexpr std::size_t kMaxReported = 256;

	bool first(const char* section)
	{
		const char* name = section ? section : "";
		for (const std::string& seen : m_sections)
			if (seen == name)
				return false;
		if (m_sections.size() >= kMaxReported)
			return false;
		m_sections.emplace_back(name);
		return true;
	}

private:
	std::vector<std::string> m_sections;
};

// The id a model gives a bone it has not (BI_NONE).
constexpr uint16_t kNoBone = 0xffff;

// Rule: a point the section places on a bone the item model has not (fire_bone, fire_bone2, fire_bone_silencer) is read from
// the model's root bone; a bone the model has is read as stock.
// Why: the section's bone ids are resolved by name when the item loads and a missing one only warns; the bone read itself is
// bounds-checked in debug builds only, so a release build would read past the model's bones every frame the item is held.
constexpr uint16_t bone_or_root(uint16_t bone, uint16_t root)
{
	return bone == kNoBone ? root : bone;
}

// A motion library as a model file carries it (Fmesh.h: OGF_S_MOTIONS, OGF_S_SMPARAMS, xrOGF_SMParamsVersion).
constexpr uint32_t kMotionsChunk = 14;
constexpr uint32_t kParamsChunk = 15;
constexpr uint16_t kParamsVersion = 4;

// Rule: a skeleton that no motion library it names fits gets a library with all its bones in one partition and no motion; the
// model loads as an animated skeleton without cycles and is shown in its bind pose.
// Why: stock refuses a library that lacks one of the skeleton's bones, and a model left without any library stops the game
// when it loads (on every process that loads it). The bytes are read by the same loader as a library from a file, so the
// skeleton gets its partition and bone tables the stock way.
inline std::vector<uint8_t> empty_motion_library(const std::vector<std::string>& bones)
{
	std::vector<uint8_t> params;
	const auto number = [&params](uint32_t value, size_t bytes) {
		for (size_t i = 0; i < bytes; ++i)
			params.push_back(uint8_t(value >> (8 * i)));
	};
	const auto name = [&params](const std::string& text) {
		params.insert(params.end(), text.begin(), text.end());
		params.push_back(0);
	};
	number(kParamsVersion, 2);
	number(1, 2); // one partition
	name("default");
	number(uint32_t(bones.size()), 2);
	for (size_t i = 0; i < bones.size(); ++i)
	{
		name(bones[i]);
		number(uint32_t(i), 4); // the library's index of the bone
	}
	number(0, 2); // no motion definitions

	std::vector<uint8_t> library;
	const auto chunk_head = [&library](uint32_t id, uint32_t size) {
		for (uint32_t value : {id, size})
			for (size_t i = 0; i < 4; ++i)
				library.push_back(uint8_t(value >> (8 * i)));
	};
	chunk_head(kParamsChunk, uint32_t(params.size()));
	library.insert(library.end(), params.begin(), params.end());
	chunk_head(kMotionsChunk, 12); // one inner chunk: the motion count
	chunk_head(0, 4);
	for (size_t i = 0; i < 4; ++i)
		library.push_back(0);
	return library;
}

// Rule: a motion library that lists fewer bones than the skeleton loads when each bone it lists is a distinct skeleton bone
// among the skeleton's first `listed` bones (the skeleton appends its other bones after the ones the library was made for):
// the loader reads the library's tracks for those bones and the skeleton's other bones hold their bind pose. Every other
// mismatch keeps stock: the loader reads a track for every skeleton bone and refuses the library where one is missing.
// remap[i] is the skeleton bone the library's bone i keys (kNoBone when none), `model` the skeleton's bone count and `listed`
// the bones the library's partitions list. The result is the number of tracks the loader reads per motion.
// Why: a mod pack's model that adds a bone (a scope mount) after the bones of a weapon whose animation library predates it
// lost every animation: stock refused the library, and stopped the game when it was the model's only one.
inline uint32_t keyed_bones(const uint16_t* remap, uint32_t model, uint32_t listed)
{
	if (listed == 0 || listed >= model)
		return model;
	std::vector<bool> keyed(listed, false);
	for (uint32_t i = 0; i < listed; ++i)
	{
		const uint16_t bone = remap[i];
		if (bone >= listed || keyed[bone])
			return model;
		keyed[bone] = true;
	}
	for (uint32_t i = listed; i < model; ++i)
		if (remap[i] != kNoBone)
			return model;
	return listed;
}

// One component of a rotation key as a library stores it: the component times `scale` (SkeletonMotionDefs.h KEY_Quant),
// rounded to the nearest step and kept within +-32767 (the range KEY_Quant maps a unit component to).
inline int16_t quantized(float value, float scale)
{
	const float scaled = value * scale;
	if (scaled > -32767.f && scaled < 32767.f)
		return int16_t(scaled < 0.f ? scaled - 0.5f : scaled + 0.5f);
	return scaled >= 32767.f ? int16_t(32767) : scaled <= -32767.f ? int16_t(-32767) : int16_t(0); // 0: not a number
}

// Rule: a bone the first-person hands hook (a finger callback, the bone an item is held by) that the hands model has not is
// skipped (the callback) or read from the model's root bone (the item's anchor); a bone the model has is used as stock.
// Why: the ids are looked up by name when the hands load and a missing one is kNoBone; the callback is set and the anchor is
// read every frame through accessors bounds-checked in debug builds only, so a release build wrote and read past the bones.
// An anchor is also asked for a slot the hands section names no anchor for, and keeps the id the first hands model gave when
// the hands change (the list is appended to, never cleared).
constexpr bool model_has_bone(uint16_t bone, uint16_t bones)
{
	return bone < bones;
}

inline uint16_t anchor_or_root(const uint16_t* anchors, size_t count, size_t slot, uint16_t bones, uint16_t root)
{
	return slot < count && model_has_bone(anchors[slot], bones) ? anchors[slot] : root;
}
} // namespace hud_motion
} // namespace coop
