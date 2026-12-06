// Anomaly Coop: a skeleton that no motion library it names fits (CKinematicsAnimated::Load).
//
// Rule: when every library the model names is refused (a library that lacks one of the skeleton's bones is refused by
// motions_value::load), the model gets one library with all its bones in one partition and no motion. It is shown in its bind
// pose; nothing plays on it. The model's name and the item section that was loading are written to the log.
//
// Why: stock stopped the game when the model was left without a library, on every process that loads the model (a weapon that
// a mod pack ships with an extra bone its animations do not carry stopped every player who met it and the servers that bring
// its owner online). A model that a library fits takes exactly the stock path; this runs only where stock stopped.
#pragma once

#include "SkeletonAnimated.h"
#include "../../xrEngine/fmesh.h"
#include "../../xrCoop/coop_hud_motion_rules.h"

#include <string>
#include <vector>

static_assert(coop::hud_motion::kParamsChunk == OGF_S_SMPARAMS, "the library is read as a model's motion parameters");
static_assert(coop::hud_motion::kMotionsChunk == OGF_S_MOTIONS, "the library is read as a model's motions");
static_assert(coop::hud_motion::kParamsVersion == xrOGF_SMParamsVersion, "the library is written in the current version");

// Docks the library into `motions` (the motions container keeps it under the model's name). False when it is refused too; the
// caller then keeps the stock stop.
inline bool coop_library_without_motions(shared_motions& motions, LPCSTR model, LPCSTR section, vecBones* bones)
{
	std::vector<std::string> names;
	names.reserve(bones->size());
	for (CBoneData* bone : *bones)
		names.emplace_back(bone->name.c_str());
	std::vector<uint8_t> bytes = coop::hud_motion::empty_motion_library(names);

	IReader data(bytes.data(), int(bytes.size()));
	string_path key;
	xr_sprintf(key, sizeof(key), "%s|no motions", model);
	if (!motions.create(key, &data, bones))
		return false;
	Msg("! [coop] model %s, section %s: no motion library fits its skeleton: shown in its bind pose, no motion plays", model,
		section && *section ? section : "<none>");
	return true;
}
