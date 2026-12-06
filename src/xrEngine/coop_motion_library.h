// Anomaly Coop: a motion library that keys only the first bones of a skeleton (motions_value::load, SkeletonMotions.cpp).
//
// Rule: when each bone a library lists is a distinct skeleton bone among the skeleton's first bones and the skeleton's other
// bones come after them (a model that appends bones after the ones its animations were made for), the library loads: its
// motions key the bones it lists as stock, and every bone it does not list gets, in every motion, a constant track of its
// bind pose. Any other mismatch is refused as stock (coop::hud_motion::keyed_bones). The library, the first bone it does
// not key and the count are written to the log when the library loads (the motions container keeps it, so once).
//
// Why: stock refused such a library, the model lost its animations, and stock stopped the game when it was the model's only
// library. The library's partitions stay as listed, so their bone ids stay below the library's bone count and a skeleton the
// library fits exactly can share the cached library as stock. The bones it does not list are in no partition of it: no cycle
// of this library moves them and stock renders a bone without motion at its parent (CKinematicsAnimated::LL_BoneMatrixBuild).
// A motion that does reach one (a cycle of another library's partition, an effect started on a parent bone) reads its
// bind-pose track, so no bone ever reads a track that is not there.
#pragma once

#include "SkeletonMotions.h"
#include "../xrCoop/coop_hud_motion_rules.h"

// The tracks the library's motion stream holds per motion: the skeleton's bone count on the stock path. `listed` is the
// number of bones the library's partitions list; remap[i] the skeleton bone its bone i keys.
inline u32 coop_keyed_bones(LPCSTR library, const U16Vec& remap, u16 listed, vecBones* bones)
{
	const u32 keyed = coop::hud_motion::keyed_bones(remap.data(), u32(remap.size()), listed);
	if (keyed < remap.size())
		Msg("! [coop] motion library %s keys %u of the model's %u bones (the first it does not key: %s): those hold their bind pose",
			library, keyed, u32(remap.size()), bones->at(keyed)->name.c_str());
	return keyed;
}

// Gives the skeleton's bones from `from` on, in motion `motion` (`frames` long), a constant track of their bind pose: the
// rotation and the offset from the parent the bone has in the model file.
inline void coop_hold_bind_pose(BoneMotionMap& motions, vecBones* bones, u32 from, u16 motion, u32 frames)
{
	for (u32 i = from; i < bones->size(); ++i)
	{
		const CBoneData* bone = bones->at(i);
		Fquaternion rotation;
		rotation.set(bone->bind_transform);
		CKeyQR key;
		key.x = coop::hud_motion::quantized(rotation.x, KEY_Quant);
		key.y = coop::hud_motion::quantized(rotation.y, KEY_Quant);
		key.z = coop::hud_motion::quantized(rotation.z, KEY_Quant);
		key.w = coop::hud_motion::quantized(rotation.w, KEY_Quant);

		CMotion& M = motions[bone->name][motion];
		M.set_count(frames);
		M.set_flags(flRKeyAbsent);
		M._keysR.create(crc32(&key, sizeof(key)), 1, &key);
		M._initT.set(bone->bind_transform.c);
	}
}
