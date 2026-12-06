// Anomaly Coop — a first-person item whose model does not fit its section stays usable (player_hud.cpp). The rule and its unit
// tests are xrCoop/coop_hud_motion_rules.h; this applies it to the render models and writes each such section to the log once.
#pragma once

#include "xrCoop/coop_hud_motion_rules.h"

class IRenderVisual;
class IKinematics;
class IKinematicsAnimated;
struct player_hud_motion_container;
struct MotionID;

namespace coop
{
namespace hud_models
{
// The HUD item model made of `created`: an animated skeleton as stock; a skeleton without motions, shown in its bind pose; null
// for a visual without bones (the stock stop follows, nothing could carry the item).
IKinematics* item_model(IRenderVisual* created, const char* visual_name, const char* section);

// The item motion when `model` has neither `asked` nor "idle": the item motion `motions` plays for anm_idle, else an invalid
// MotionID (no item motion starts, the item keeps its pose). `motions` is null for a script motion's section.
MotionID item_motion(IKinematicsAnimated* model, const char* asked, player_hud_motion_container* motions, const char* section,
	const char* visual_name);

// The root bone of `model`, standing in for the `role` bone (fire_bone, ...) that `section` names and the model has not.
u16 missing_item_bone(IKinematics* model, const char* section, const char* role);

// The bone that `section` places its `role` point on: `bone` when the model has it (the stock path, no call out), else its
// root bone (hud_motion::bone_or_root).
inline u16 item_bone(IKinematics* model, u16 bone, const char* section, const char* role)
{
	return bone != hud_motion::kNoBone ? bone : missing_item_bone(model, section, role);
}

// A bone that `section`'s item is asked to show or hide and its model has not: nothing is shown or hidden.
void missing_bone_visibility(IKinematics* model, const char* section, const char* bone);

// True when the hands model `model` (hands section `section`) has `bone`, the id it gave the bone `name`. A missing one is
// written to the log once per section and the caller skips the hook the bone would take (a finger callback).
bool hands_bone(IKinematics* model, u16 bone, const char* section, const char* name);

// The bone the item in `slot` is held by: the hands section's anchor for the slot when the hands model has it (the stock
// path), else the model's root bone (written to the log once per section).
u16 hands_anchor(IKinematics* model, const xr_vector<u16>& anchors, u32 slot, const char* section);

// Calculates the bones of a rigid item model (a skeleton without motions) in its bind pose, as the animated path calculates
// an animated model's: nothing else calculates a first-person item's bones.
void bind_pose_bones(IKinematics* model);
} // namespace hud_models
} // namespace coop
