// Anomaly Coop — a first-person item whose model does not fit its section stays usable. See coop_hud_motion.h; the rule is
// xrCoop/coop_hud_motion_rules.h. HUD motions may start on the scheduler's worker as well as on the main thread, so the list of
// logged sections is under g_lock; it is taken only on these rare paths and never held across a call out.
#include "stdafx.h"
#include "coop_hud_motion.h"
#include "xrCoop/coop_hud_motion_rules.h"

#include "player_hud.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"

namespace coop
{
namespace hud_models
{
namespace
{
xrCriticalSection g_lock;
hud_motion::Reported g_reported;
hud_motion::Reported g_reported_bones; // apart from the motions, so a section that misses both writes both lines once
hud_motion::Reported g_reported_hands; // the hands sections, apart from the items' sections

static_assert(BI_NONE == hud_motion::kNoBone, "the rule's missing bone is the model's");

// True the first time a section's model is found not to fit it.
bool first_report(const char* section)
{
	xrCriticalSectionGuard guard(g_lock);
	return g_reported.first(section);
}

// True the first time a section's model is found to lack a bone the section names. Asked every frame such an item is held, so
// after the first time this is one short lookup under the lock.
bool first_bone_report(const char* section)
{
	xrCriticalSectionGuard guard(g_lock);
	return g_reported_bones.first(section);
}

// True the first time a hands section's model is found to lack a bone the hands hook. Asked every frame an item is held by
// a missing anchor, so after the first time this is one short lookup under the lock.
bool first_hands_report(const char* section)
{
	xrCriticalSectionGuard guard(g_lock);
	return g_reported_hands.first(section);
}

// The model's file name for the log.
shared_str model_name(IKinematics* model)
{
	const shared_str name = model->getDebugName();
	return name.size() ? name : shared_str("<unknown>");
}
} // namespace

IKinematics* item_model(IRenderVisual* created, const char* visual_name, const char* section)
{
	if (IKinematicsAnimated* animated = created->dcast_PKinematicsAnimated())
		return smart_cast<IKinematics*>(animated);
	IKinematics* skeleton = created->dcast_PKinematics();
	if (hud_motion::visual_use(false, skeleton != nullptr) != hud_motion::Visual::BindPose)
		return nullptr;
	if (first_report(section))
		::Msg("! [coop] hud: section %s model %s is not an animated model: shown in its bind pose, no item motion plays", section,
			visual_name);
	return skeleton;
}

MotionID item_motion(IKinematicsAnimated* model, const char* asked, player_hud_motion_container* motions, const char* section,
	const char* visual_name)
{
	const char* asked_name = asked ? asked : "";
	const player_hud_motion* idle = motions ? motions->find_motion("anm_idle") : nullptr;
	const char* section_idle = idle ? idle->m_additional_name.c_str() : nullptr;
	const hud_motion::ItemMotion pick = hud_motion::pick_item_motion(asked_name, section_idle,
		[model](const char* name) { return model->ID_Cycle_Safe(name).valid(); });
	const char* name = hud_motion::item_motion_name(pick, asked_name, section_idle);
	if (first_report(section))
		::Msg("! [coop] hud: section %s model %s has no motion %s: %s%s", section, visual_name, asked_name,
			name ? "plays " : "holds its pose", name ? name : "");
	return name ? model->ID_Cycle_Safe(name) : MotionID();
}

u16 missing_item_bone(IKinematics* model, const char* section, const char* role)
{
	if (first_bone_report(section))
		::Msg("! [coop] hud: section %s model %s has no %s bone: the point is read from its root bone", section,
			model_name(model).c_str(), role);
	return hud_motion::bone_or_root(hud_motion::kNoBone, model->LL_GetBoneRoot());
}

void missing_bone_visibility(IKinematics* model, const char* section, const char* bone)
{
	if (first_bone_report(section))
		::Msg("! [coop] hud: section %s model %s has no bone %s: it is not shown or hidden", section, model_name(model).c_str(),
			bone);
}

bool hands_bone(IKinematics* model, u16 bone, const char* section, const char* name)
{
	if (hud_motion::model_has_bone(bone, model->LL_BoneCount()))
		return true;
	if (first_hands_report(section))
		::Msg("! [coop] hud: hands section %s model %s has no bone %s: it takes no callback", section, model_name(model).c_str(),
			name);
	return false;
}

u16 hands_anchor(IKinematics* model, const xr_vector<u16>& anchors, u32 slot, const char* section)
{
	const u16 bone = hud_motion::anchor_or_root(anchors.data(), anchors.size(), slot, model->LL_BoneCount(), model->LL_GetBoneRoot());
	if (slot < anchors.size() && anchors[slot] == bone)
		return bone;
	if (first_hands_report(section))
		::Msg("! [coop] hud: hands section %s model %s has no anchor bone for slot %u: the item is held by its root bone", section,
			model_name(model).c_str(), slot);
	return bone;
}

void bind_pose_bones(IKinematics* model)
{
	model->CalculateBones_Invalidate();
	model->CalculateBones(TRUE);
}
} // namespace hud_models
} // namespace coop
