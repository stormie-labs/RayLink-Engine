// Anomaly Coop — what a player looks like and how a player feels.
//
// PlayerEquip (reliable, on change + every 5 s): the owner's visual, item in hands, torch.
//   Applied to the player's avatar everywhere; on the host the proxy keeps the visual in its
//   server entity, so the character looks right after a save/load.
//   A PDA in hands is drawn as an attachment of the avatar (show_pda).
//   With each one the character takes its player's nick as its name (apply_name).
//   Then the handheld flashlight on + its light section (drawn here by our own lights, see HandLight)
//   and safe mode (weapon lowered, coop.player_safemode).
// PlayerVitals (reliable, every 2 s, client -> host): health, satiety, radiation, psy, power,
//   bleeding. The host stores them in the proxy's custom data ([coop] section), i.e. inside the
//   host save. On join the client restores its actor from there.
//   Tail (xrCoop/coop_gear.h): where the owner's things sit (slots, belt, the backpack things that
//   would not stay there by themselves). The host keeps it as `gear = ...` in the same custom data; the client's items
//   are given their place while they spawn after a rejoin (on_item_spawn), as the engine does it from the client data
//   of a saved game. Without it a returning player's outfit, helmet, backpack, artefacts and detector land in the
//   backpack: the proxy on the host is a CAI_Stalker that holds none of it.
#include "stdafx.h"
#include "coop_players.h"
#include "coop_manager.h"
#include "xrCoop/coop_mode.h"
#include "coop_join.h"
#include "coop_world.h"
#include "coop_entities.h"
#include "coop_net.h"
#include "coop_alife.h"
#include "coop_survival.h"
#include "coop_requests.h"
#include "coop_health_ledger.h"
#include "coop_debug.h"
#include "xrCoop/coop_validate.h"
#include "xrCoop/coop_nametag.h"
#include "xrCoop/coop_gear.h"
#include "xrCoop/coop_checkpoint_rules.h"
#include "xrCoop/coop_arrival.h"
#include "xrCoop/coop_lua_errors.h" // lua_errors::line_allowed: the log budget
#include "xrCoop/coop_rules.h"

#include "Level.h"
#include "Actor.h"
#include "ActorCondition.h"
#include "Wound.h"
#include "ai/stalker/ai_stalker.h"
#include "Inventory.h"
#include "inventory_item.h"
#include "Torch.h"
#include "Flashlight.h"
#include "../xrEngine/LightAnimLibrary.h"
#include "../Include/xrRender/Kinematics.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../xrServerEntities/xrMessages.h"
#include "ai_monster_space.h"

namespace coop
{
namespace players
{
namespace
{
constexpr u32 kEquipCheckMs = 500;
constexpr u32 kEquipRefreshMs = 5000;
constexpr u32 kVitalsMs = 2000;
// The layout of the owner's things rides on PlayerVitals when it changes and at least this often: the host's world can
// be replaced (a loaded save has the proxy without the line), and the next report puts it back.
constexpr u32 kGearRefreshMs = 30000;

constexpr size_t kMaxLightSection = 64;
constexpr size_t kMaxVisual = 200;
u64 g_visual_bad = 0;

// A peer's visual is loaded on every machine (no file = FATAL "Can't find model file") and goes into the
// proxy's server entity, so into the host save. The name is checked first (printable ASCII, no "..", no ':'), then
// the same lookup as CModelPool::Instance_Load.
bool visual_exists(const xr_string& visual)
{
	if (!validate::resource_name_ok(visual.c_str(), kMaxVisual))
		return false;
	string_path name, fn;
	if (strext(visual.c_str()))
		xr_strcpy(name, visual.c_str());
	else
		strconcat(sizeof(name), name, visual.c_str(), ".ogf");
	return FS.exist(fn, "$level$", name) || FS.exist(fn, "$game_meshes$", name);
}

struct Equip
{
	xr_string visual;
	u16 active_item = coop::kNoId; // host numbering
	bool torch = false; // head torch (CTorch)
	// Then u8 flags (1 hand light, 2 safe mode), str light section.
	bool hand_light = false; // handheld flashlight (CFlashlight in DETECTOR_SLOT) is on
	bool safemode = false; // weapon lowered (Anomaly safe mode)
	xr_string light_section; // the flashlight's light section, as CFlashlight::Load reads it

	bool operator==(const Equip& o) const
	{
		return visual == o.visual && active_item == o.active_item && torch == o.torch && hand_light == o.hand_light &&
			safemode == o.safemode && light_section == o.light_section;
	}
	void write(Writer& w) const
	{
		w.str(visual.c_str());
		w.u16(active_item);
		w.boolean(torch);
		w.u8(u8((hand_light ? 1 : 0) | (safemode ? 2 : 0)));
		w.str(hand_light ? light_section.c_str() : "");
	}
	bool read(Reader& r)
	{
		visual = r.str().c_str();
		active_item = r.u16();
		torch = r.boolean();
		if (!r.ok())
			return false;
		if (!visual.empty() && !visual_exists(visual))
		{
			if (++g_visual_bad <= 10)
				::Msg("! [coop] player visual refused (no such model here or bad name), %u chars", (u32)visual.size());
			visual.clear(); // keep the item in hands and the lights
		}
		hand_light = safemode = false;
		light_section.clear();
		const u8 flags = r.u8();
		const std::string sect = r.str();
		if (r.ok() && sect.size() <= kMaxLightSection)
		{
			safemode = (flags & 2) != 0;
			hand_light = (flags & 1) != 0 && !sect.empty();
			if (hand_light)
				light_section = sect.c_str();
		}
		return true; // a broken flashlight part does not cost the visual and the item in hands
	}
};

struct Vitals
{
	float health = 1.f, satiety = 1.f, radiation = 0.f, psy = 1.f, power = 1.f, bleeding = 0.f;
};

Equip g_last_sent;
u64 g_last_check = 0, g_last_refresh = 0, g_last_vitals = 0;
// Equipment waiting for its avatar to come online, keyed by local avatar id.
xr_map<u16, Equip> g_pending;
xr_map<u16, Equip> g_applied;
bool g_vitals_restored = false;
// Host: a client's arrival on a new level, by peer (arrival_host_leaves / arrival_host_entered).
struct HostArrival
{
	std::string nick, level;
	float before[arrival::kVitalsCount] = {};
	bool have_before = false;
	u64 entered = 0; // his WorldLoaded; 0 until then
};
xr_map<PeerId, HostArrival> g_host_arrivals;
u32 g_host_arrival_lines = 0;
constexpr u32 kHostArrivalLines = 60;
u64 g_equip_in = 0, g_equip_out = 0, g_vitals_out = 0, g_vitals_in = 0;
// Layout of the owner's things (xrCoop/coop_gear.h). Client: what was last reported and when. Client, while its world
// loads: the host's copy, by item. Host: how many reports it took / refused.
std::vector<gear::Entry> g_gear_sent;
u64 g_gear_sent_at = 0;
gear::Table g_gear_table;
bool g_gear_table_built = false;
u32 g_gear_placed[4] = {}; // by eItemPlace: [1] slot, [2] belt, [3] backpack; [0] left to the engine (slot taken)
bool g_gear_logged = false;
u64 g_gear_out = 0, g_gear_in = 0, g_gear_bad = 0;

bool capture_equip(Equip& e)
{
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor || !actor->g_Alive())
		return false;
	e.visual = actor->cNameVisual().c_str();
	PIItem active = actor->inventory().ActiveItem();
	e.active_item = active ? join::to_host(active->object_id()) : coop::kNoId;
	e.torch = false;
	for (PIItem item : actor->inventory().m_all)
	{
		const CTorch* torch = smart_cast<const CTorch*>(item);
		if (torch && torch->torch_active())
		{
			e.torch = true;
			break;
		}
	}
	// The handheld flashlight lights only from our HUD; the others draw it themselves (hand_light_frame).
	e.safemode = actor->is_safemode();
	e.hand_light = false;
	e.light_section.clear();
	if (PIItem det = actor->inventory().ItemFromSlot(DETECTOR_SLOT))
	{
		CFlashlight* fl = det->cast_flashlight();
		if (fl && fl->torch_active())
		{
			LPCSTR sect = det->object().cNameSect().c_str();
			LPCSTR light = READ_IF_EXISTS(pSettings, r_string, sect, "light_section", "torch_definition");
			if (light && *light && xr_strlen(light) <= kMaxLightSection)
			{
				e.hand_light = true;
				e.light_section = light;
			}
		}
	}
	return true;
}

// The PDA in a player's hands is seen by the others. The object handler plans only for weapons and
// missiles (object_handler_planner.cpp add_item): a goal on any other item (a PDA, an artefact) names a world property
// it has no evaluator for, whose lookup (problem_solver_inline.h evaluator) reads past its table in Release. Such an
// item leaves the avatar's hands empty for the planner (apply_equip); a PDA is drawn the way stock stalkers draw one in
// scenes, as an attachment at its own attach_bone_name / offsets (bip01_l_hand, device_pda in items_devices.ltx). The
// engine attaches only the sections the avatar's section lists (attachment_owner.cpp can_attach): mod_system_coop.ltx
// adds the PDAs to the attachable_items of [coop_player_avatar]. enable() only adds the item to what the body draws:
// it stays where it is in the inventory and stays its owner's. Player characters only, never an NPC.
u64 g_pda_refused = 0;

void show_pda(CAI_Stalker* av, PIItem held)
{
	CInventoryOwner* owner = av->cast_inventory_owner();
	if (!owner || !world::is_player_character(av))
		return;
	IKinematics* k = av->Visual() ? av->Visual()->dcast_PKinematics() : nullptr;
	for (PIItem item : av->inventory().m_all)
	{
		if (!item || !item->cast_pda())
			continue;
		const bool want = item == held && k && k->LL_BoneID(item->bone_name()) != BI_NONE;
		if (want == (item->enabled() && owner->attached(item)))
			continue;
		item->enable(false); // also hides one the inventory detached (OnItemRuck) but left enabled
		if (owner->attached(item))
			owner->detach(item);
		if (!want)
			continue;
		item->enable(true);
		if (owner->attached(item))
			continue;
		item->enable(false); // a section this avatar may not attach (attachable_items): it stays put away
		if (++g_pda_refused <= 10)
			::Msg("! [coop] avatar %u cannot hold the PDA [%s] in its hand (not in [coop_player_avatar] attachable_items?)",
			    av->ID(), item->object().cNameSect().c_str());
	}
}

// A player's character carries its player's nick, not a random stalker name. A player's character is a stalker of the
// avatar profile, so its server entity got a random stalker name at spawn (specific_character, GENERATE_NAME_), saved
// and sent as its name string; the nick create_proxy (coop_join.cpp) puts in the display copy is gone after a load and
// on the other machines. The crosshair readout (HUDRecon.cpp), Lua character_name() (faction HUDs, HUD
// marks, kill news, the loot window) and the server entity's name (PDA rankings, character info) showed it to the
// other players. The character carries its player's nick instead, the text of the tag over its head. On each machine,
// again with every PlayerEquip: nothing new on the wire, a nick learned late is there within 5 s.
void apply_name(u16 avatar_id, CAI_Stalker* av)
{
	const xr_string nick = survival::nick_of(join::to_host(avatar_id));
	char name[nametag::kMaxCharacterName];
	if (nick == "?" || !nametag::character_name(name, sizeof(name), nick.c_str()))
		return; // not known here yet (a client has the nicks from the host's roster): the next PlayerEquip
	if (xr_strcmp(av->Name(), name))
		av->ChangeName(name); // the game object, and its own saved name string (no ':' for TranslateName to split)
	CSE_ALifeTraderAbstract* t =
	    ai().get_alife() ? smart_cast<CSE_ALifeTraderAbstract*>(ai().alife().objects().object(avatar_id, true)) : nullptr;
	if (t && xr_strcmp(t->m_character_name.c_str(), av->Name()))
		t->m_character_name = av->Name(); // the server entity's display copy; its saved name string is left as it is
}

u64 g_equip_no_entity = 0; // apply_equip met an avatar's game object without its server entity (rules::avatar_equip)
constexpr u64 kNoEntityLines = 10; // ... its lines in full, then one in a hundred

// Returns false if the avatar is not online yet (keep it pending).
bool apply_equip(u16 avatar_id, const Equip& e)
{
	CAI_Stalker* av = smart_cast<CAI_Stalker*>(Level().Objects.net_Find(avatar_id));
	const bool server_entity = av && Level().Server && Level().Server->ID_to_entity(avatar_id);
	switch (rules::avatar_equip(av != nullptr, av && av->getDestroy(), server_entity))
	{
	case rules::AvatarEquip::Apply: break;
	case rules::AvatarEquip::Wait: return false;
	case rules::AvatarEquip::WaitNoEntity:
		if (lua_errors::line_allowed(++g_equip_no_entity, kNoEntityLines))
		{
			const CSE_ALifeDynamicObject* a = ai().get_alife() ? ai().alife().objects().object(avatar_id, true) : nullptr;
			::Msg("[coop] equip: avatar %u [%s] is a game object here without its server entity (ALife: %s), spawned in frame "
			      "%u, now frame %u: its equip waits (%llu such)",
			    avatar_id, av->cName().c_str(), a ? (a->m_bOnline ? "online" : "offline") : "none", av->spawn_time(),
			    Device.dwFrame, g_equip_no_entity);
		}
		return false;
	}

	entities::ClientApply scope; // our own local events below must pass the client router
	if (!e.visual.empty() && xr_strcmp(av->cNameVisual(), e.visual.c_str()))
	{
		NET_Packet P;
		av->u_EventGen(P, GE_CHANGE_VISUAL, av->ID());
		P.w_stringZ(e.visual.c_str());
		av->u_EventSend(P); // server entity keeps the visual (saved with the host world)
		av->ChangeVisual(e.visual.c_str());
		on_avatar_visual_changed(avatar_id); // the new visual stands in a T-pose until its motions replay
	}

	CGameObject* in_hands = nullptr;
	if (e.active_item != coop::kNoId)
	{
		CObject* o = Level().Objects.net_Find(join::to_local(e.active_item));
		if (o && o->H_Parent() == av)
			in_hands = smart_cast<CGameObject*>(o);
	}
	PIItem held = in_hands ? in_hands->cast_inventory_item() : nullptr;
	const bool planned = held && (held->cast_weapon() || held->cast_missile()); // see show_pda
	av->CObjectHandler::set_goal(MonsterSpace::eObjectActionIdle, planned ? in_hands : nullptr);
	show_pda(av, held);

	// The torch items of an avatar stay dark. A lit one would shine at the ground, or, given from one player to the other,
	// from where its old holder wore it. No torch item is ever attached to an
	// avatar's head (a modded head torch is not in the stalker's attachable_items, and CAI_Stalker
	// can_attach wants enable(true), which only sr_light gives an NPC), and in the backpack its CTorch::Update does not
	// run: a lit one shone from wherever the item last was on this machine, every torch of the inventory at once. The
	// items stay dark; the owner's head torch is drawn at the head, where the player looks (head lights below).
	for (PIItem item : av->inventory().m_all)
		if (CTorch* torch = smart_cast<CTorch*>(item))
			if (torch->torch_active())
				torch->Switch(false);

	apply_name(avatar_id, av);
	g_applied[avatar_id] = e;
	return true;
}

// --- handheld flashlight of other players ---
// CFlashlight lights only from its owner's HUD (UpdateCL needs a CActor parent and HUD firedeps), so on an
// avatar it shows nothing. Each machine draws it with its own lights, set up like CFlashlight::net_Spawn from
// the owner's light section, at the avatar's left hand, pointing where the model faces (the owner's pitch is
// not available outside coop_players.cpp). Main thread only (equip_frame).
struct HandLight
{
	xr_string section;
	ref_light spot, omni;
	ref_glow glow;
	CLAItem* lanim = nullptr;
	float brightness = 1.f;
	const IRenderVisual* visual = nullptr; // `bone` belongs to this visual
	u16 bone = BI_NONE;
	bool placed = false;
	bool dynamic = false; // spot and omni on (the avatar may use dynamic lights)
	bool head = false; // the owner's head torch (PlayerEquip torch), not the handheld flashlight
	Fvector offset{}; // in the bone's space: where the lamp sits on it
};
// Heap objects: a static map destroyed at process exit must not release render lights after the renderer.
xr_map<u16, HandLight*> g_lights; // local avatar id -> its hand light
xr_map<u16, HandLight*> g_head_lights; // local avatar id -> its head torch
// Where a stalker wears device_torch on bip01_head (its attach_position_offset; modded headlamps inherit it).
const Fvector kHeadLampOffset = {0.134f, -0.007f, 0.09f};
u32 g_lights_world = 0; // join::world_generation() the lights were made in
u64 g_lights_made = 0, g_lights_bad = 0;
// Avatar lookups for hand_light_frame, sorted by id. Cache misses too so an absent avatar is looked up only once.
xr_vector<std::pair<u16, CAI_Stalker*>> g_frame_avatars;
// An avatar whose head torch has no light section here (make_head_light failed). Its inputs are the avatar's items and the
// configs: it is tried again when the items change (CInventory::ModifyFrame, set by every Take and Drop) or the id is another
// object. A failure in the frame the items changed is not kept: a later change in the same frame keeps the same ModifyFrame.
struct HeadLightMiss
{
	const CAI_Stalker* av = nullptr;
	u32 items_frame = 0;
};
xr_map<u16, HeadLightMiss> g_head_light_misses;

void destroy_light(HandLight* l)
{
	l->spot.destroy();
	l->omni.destroy();
	l->glow.destroy();
	xr_delete(l);
}

void destroy_lights()
{
	for (auto& it : g_lights)
		destroy_light(it.second);
	g_lights.clear();
	for (auto& it : g_head_lights)
		destroy_light(it.second);
	g_head_lights.clear();
	g_head_light_misses.clear();
}

// Another player's avatar here (never this machine's actor, id 0).
CAI_Stalker* avatar_here(u16 id) { return id == 0 ? nullptr : smart_cast<CAI_Stalker*>(world::object_here(id)); }

// The same keys as CFlashlight::net_Spawn (R2+ variants on R2/R3/R4); every key optional: the section
// comes from the network.
HandLight* make_light(const xr_string& section)
{
	LPCSTR s = section.c_str();
	const bool r2 = !!psDeviceFlags.test(rsR2) || !!psDeviceFlags.test(rsR3) || !!psDeviceFlags.test(rsR4);
	Fcolor white;
	white.set(1.f, 1.f, 1.f, 1.f);
	HandLight* l = xr_new<HandLight>();
	l->section = section;
	l->spot = ::Render->light_create();
	l->omni = ::Render->light_create();
	l->glow = ::Render->glow_create();

	l->lanim = LALib.FindItem(READ_IF_EXISTS(pSettings, r_string, s, "color_animator", ""));
	const Fcolor clr = READ_IF_EXISTS(pSettings, r_fcolor, s, r2 ? "color_r2" : "color", white);
	l->brightness = clr.intensity();
	l->spot->set_type((IRender_Light::LT)(READ_IF_EXISTS(pSettings, r_u8, s, "type", 2)));
	l->spot->set_color(clr);
	l->spot->set_range(READ_IF_EXISTS(pSettings, r_float, s, r2 ? "range_r2" : "range", 20.f));
	l->spot->set_hud_mode(false); // a world light here, never the HUD pass
	l->spot->set_cone(deg2rad(READ_IF_EXISTS(pSettings, r_float, s, "spot_angle", 60.f)));
	l->spot->set_texture(READ_IF_EXISTS(pSettings, r_string, s, "spot_texture", (LPCSTR)nullptr));
	l->spot->set_volumetric(!!READ_IF_EXISTS(pSettings, r_bool, s, "volumetric", FALSE));
	l->spot->set_volumetric_quality(READ_IF_EXISTS(pSettings, r_float, s, "volumetric_quality", 1.f));
	l->spot->set_volumetric_intensity(READ_IF_EXISTS(pSettings, r_float, s, "volumetric_intensity", 1.f));
	l->spot->set_volumetric_distance(READ_IF_EXISTS(pSettings, r_float, s, "volumetric_distance", 1.f));
	l->spot->set_shadow(true);
	l->spot->set_is_playerlight(false); // not this machine's player

	l->omni->set_type((IRender_Light::LT)(READ_IF_EXISTS(pSettings, r_u8, s, "omni_type", 1)));
	l->omni->set_color(READ_IF_EXISTS(pSettings, r_fcolor, s, r2 ? "omni_color_r2" : "omni_color", clr));
	l->omni->set_range(READ_IF_EXISTS(pSettings, r_float, s, r2 ? "omni_range_r2" : "omni_range", 1.f));
	l->omni->set_hud_mode(false);
	l->omni->set_shadow(false);
	l->omni->set_is_playerlight(false);

	l->glow->set_texture(READ_IF_EXISTS(pSettings, r_string, s, "glow_texture", "glow\\glow_torch_r2"));
	l->glow->set_color(clr);
	l->glow->set_radius(READ_IF_EXISTS(pSettings, r_float, s, "glow_radius", 0.2f));
	++g_lights_made;
	return l;
}

void place_light(HandLight* l, CAI_Stalker* av)
{
	IKinematics* K = av->Visual() ? smart_cast<IKinematics*>(av->Visual()) : nullptr;
	if (av->Visual() != l->visual)
	{
		l->visual = av->Visual(); // a new visual (GE_CHANGE_VISUAL) has its own bone ids
		l->bone = BI_NONE;
		if (K)
		{
			l->bone = K->LL_BoneID(l->head ? "bip01_head" : "bip01_l_hand");
			if (l->bone == BI_NONE)
				l->bone = K->LL_BoneID("bip01_head");
		}
	}
	const Fmatrix& X = av->XFORM();
	Fvector pos;
	if (K && l->bone != BI_NONE && l->bone < K->LL_BoneCount())
	{
		K->CalculateBones(FALSE); // once per frame at most
		Fmatrix M;
		M.mul_43(X, K->LL_GetTransform(l->bone));
		M.transform_tiny(pos, l->offset); // a hand light: the bone itself; a head torch: the lamp on the head
	}
	else
	{
		pos = X.c;
		pos.y += l->head ? 1.7f : 1.2f;
	}
	Fvector dir = X.k, right = X.i; // model facing (drive_avatar sets it from the owner's body yaw)
	float view_yaw = 0.f, view_pitch = 0.f;
	if (avatar_view(av->ID(), view_yaw, view_pitch)) // the beam follows where the player looks
	{
		dir.setHP(view_yaw, -view_pitch);
		right.crossproduct(Fvector().set(0.f, 1.f, 0.f), dir);
		if (right.square_magnitude() > EPS_S)
			right.normalize();
		else
			right = X.i; // looking straight up or down
	}
	pos.mad(dir, 0.1f); // just in front of the hand, not inside the model

	const bool dynamic = av->can_use_dynamic_lights();
	if (dynamic)
	{
		l->spot->set_position(pos);
		l->spot->set_rotation(dir, right);
		l->omni->set_position(pos);
		l->omni->set_rotation(dir, right);
	}
	l->glow->set_position(pos);
	l->glow->set_direction(dir);
	if (dynamic != l->dynamic || !l->placed)
	{
		l->spot->set_active(dynamic); // after the first position: activation registers it where it is
		l->omni->set_active(dynamic);
		l->dynamic = dynamic;
	}
	if (!l->placed)
	{
		l->glow->set_active(true);
		l->placed = true;
	}

	if (!l->lanim)
		return;
	int frame;
	const u32 c = l->lanim->CalculateBGR(Device.fTimeGlobal, frame);
	Fcolor f;
	f.set(float(color_get_B(c)), float(color_get_G(c)), float(color_get_R(c)), 1.f);
	f.mul_rgb(l->brightness / 255.f);
	if (dynamic)
	{
		l->spot->set_color(f);
		l->omni->set_color(f);
	}
	l->glow->set_color(f);
}

// The head torch of a player: the light section of the torch its avatar carries (modded headlamps and the stock
// device_torch: torch_definition), placed like a stalker's attached device_torch, aimed by place_light.
HandLight* make_head_light(CAI_Stalker* av)
{
	LPCSTR light = "torch_definition";
	for (PIItem item : av->inventory().m_all)
		if (smart_cast<CTorch*>(item))
		{
			light = READ_IF_EXISTS(pSettings, r_string, item->object().cNameSect().c_str(), "light_section", "torch_definition");
			break;
		}
	if (!light || !pSettings->section_exist(light))
		return nullptr;
	HandLight* l = make_light(light);
	l->head = true;
	l->offset = kHeadLampOffset;
	return l;
}

CAI_Stalker* frame_avatar(u16 id)
{
	const auto it = std::lower_bound(g_frame_avatars.begin(), g_frame_avatars.end(), id,
	    [](const std::pair<u16, CAI_Stalker*>& a, u16 key) { return a.first < key; });
	if (it != g_frame_avatars.end() && it->first == id)
	{
		return it->second;
	}
	CAI_Stalker* av = avatar_here(id);
	g_frame_avatars.emplace(it, id, av);
	return av;
}

// The head torch of `av` (avatar `id`), or nullptr while its last failure still holds (HeadLightMiss).
HandLight* make_head_light_once(u16 id, CAI_Stalker* av)
{
	const u32 items_frame = av->inventory().ModifyFrame();
	const auto miss = g_head_light_misses.find(id);
	if (miss != g_head_light_misses.end() && miss->second.av == av && miss->second.items_frame == items_frame)
		return nullptr;
	HandLight* made = make_head_light(av);
	if (made || items_frame == Device.dwFrame)
		g_head_light_misses.erase(id);
	else
		g_head_light_misses[id] = {av, items_frame};
	return made;
}

// Every frame (main thread): lights follow the avatars, appear and go with the owners' flashlights and head torches.
void hand_light_frame()
{
	PROF_EVENT("coop/coop_equip/hand_light_frame");
	const u32 world = join::world_generation();
	if (world != g_lights_world)
	{
		destroy_lights(); // a new world: the old avatars and render sectors are gone
		g_lights_world = world;
	}
	g_frame_avatars.clear();
	for (auto it = g_lights.begin(); it != g_lights.end();)
	{
		const auto e = g_applied.find(it->first);
		if (!frame_avatar(it->first) || e == g_applied.end() || !e->second.hand_light ||
			e->second.light_section != it->second->section)
		{
			destroy_light(it->second);
			it = g_lights.erase(it);
		}
		else
			++it;
	}
	for (auto it = g_head_lights.begin(); it != g_head_lights.end();)
	{
		const auto e = g_applied.find(it->first);
		if (!frame_avatar(it->first) || e == g_applied.end() || !e->second.torch)
		{
			destroy_light(it->second);
			it = g_head_lights.erase(it);
		}
		else
			++it;
	}
	if (Device.dwPrecacheFrame)
		return;
	for (const auto& it : g_applied)
	{
		CAI_Stalker* av = it.second.hand_light ? frame_avatar(it.first) : nullptr;
		if (!av)
			continue;
		auto l = g_lights.find(it.first);
		if (l == g_lights.end())
		{
			if (!pSettings->section_exist(it.second.light_section.c_str()))
			{
				if (++g_lights_bad <= 10)
					::Msg("! [coop] hand light section '%s' is unknown here (different mods?)", it.second.light_section.c_str());
				continue;
			}
			l = g_lights.emplace(it.first, make_light(it.second.light_section)).first;
		}
		place_light(l->second, av);
	}
	for (const auto& it : g_applied)
	{
		CAI_Stalker* av = it.second.torch ? frame_avatar(it.first) : nullptr;
		if (!av)
			continue;
		auto l = g_head_lights.find(it.first);
		if (l == g_head_lights.end())
		{
			HandLight* made = make_head_light_once(it.first, av);
			if (!made)
				continue;
			l = g_head_lights.emplace(it.first, made).first;
			::Msg("[coop] the head light of avatar %u is drawn here, %.1f m from the camera", it.first,
			      av->Position().distance_to(Device.vCameraPosition));
		}
		place_light(l->second, av);
	}
}

void on_equip(PeerId from, Reader& r)
{
	const u16 host_id = r.u16();
	Equip e;
	if (!e.read(r))
		return;
	++g_equip_in;
	u16 local_id;
	if (mode().decides_here())
	{
		local_id = join::proxy_of_peer(from); // never trust the id a client claims
		if (local_id == coop::kNoId)
			return;
		Writer w(128);
		w.u16(local_id);
		e.write(w);
		net::host_broadcast(Msg::PlayerEquip, w, Lane::Reliable, from);
	}
	else
	{
		local_id = join::to_local(host_id);
		if (local_id == 0)
			return;
	}
	if (!apply_equip(local_id, e))
		g_pending[local_id] = e;
	else
		g_pending.erase(local_id);
}

void send_equip(const Equip& e)
{
	Writer w(128);
	w.u16(mode().decides_world() ? u16(0) : join::my_proxy());
	e.write(w);
	if (mode().decides_world())
		net::host_broadcast(Msg::PlayerEquip, w);
	else
		net::client_send(Msg::PlayerEquip, w);
	g_last_sent = e;
	++g_equip_out;
}

// --- vitals ---

void write_vitals(Writer& w, const Vitals& v)
{
	w.f32(v.health);
	w.f32(v.satiety);
	w.f32(v.radiation);
	w.f32(v.psy);
	w.f32(v.power);
	w.f32(v.bleeding);
}

bool read_vitals(Reader& r, Vitals& v)
{
	v.health = r.f32();
	v.satiety = r.f32();
	v.radiation = r.f32();
	v.psy = r.f32();
	v.power = r.f32();
	v.bleeding = r.f32();
	return r.ok();
}

// Host: keep the player's vitals in the proxy custom data (inside the world save).
void store_vitals(u16 proxy, const Vitals& v)
{
	// A level change rebuilds the simulator while the session keeps pumping: a report that comes then is dropped (the
	// client sends its vitals again). ai().alife() here during CLevel::CLevel is an access violation.
	if (!ai().get_alife())
		return;
	CSE_ALifeDynamicObject* e = ai().alife().objects().object(proxy, true);
	if (!e || !world::is_player_proxy(proxy))
		return; // never rewrite the custom data (logic) of anything but a player character
	xr_string ini = e->m_ini_string.c_str();
	const size_t at = ini.find("vitals =");
	if (at != xr_string::npos)
	{
		const size_t end = ini.find('\n', at);
		ini.erase(at, end == xr_string::npos ? xr_string::npos : end - at + 1);
	}
	string256 line;
	xr_sprintf(line, "vitals = %.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n", v.health, v.satiety, v.radiation, v.psy, v.power,
	           v.bleeding);
	ini += line;
	e->m_ini_string = ini.c_str();
}

// --- layout of the owner's things (slots, belt) ---

// The last slot of an inventory on this machine (system.ltx lists them: a modpack may have more than stock). Host and clients
// run the same configs.
u8 last_slot_here()
{
	const u16 last = g_actor ? g_actor->inventory().LastSlot() : u16(gear::kMaxSlotId);
	return u8(last < gear::kMaxSlotId ? last : gear::kMaxSlotId);
}

// Host: the layout goes next to the vitals, as `gear = ...` of the [coop] block of the proxy's custom data.
void store_gear(u16 proxy, const std::vector<gear::Entry>& layout)
{
	if (!ai().get_alife()) // see store_vitals: the simulator is rebuilt on a level change
		return;
	CSE_ALifeDynamicObject* e = ai().alife().objects().object(proxy, true);
	if (!e || !world::is_player_proxy(proxy))
		return;
	std::string text = e->m_ini_string.size() ? e->m_ini_string.c_str() : "";
	const std::string value = gear::to_text(layout);
	std::string have;
	if (checkpoint::ini_get(text, "coop", "gear", have) && have == value)
		return; // the same layout again (the 30 s refresh): nothing to rewrite
	checkpoint::ini_set(text, "coop", "gear", value);
	e->m_ini_string = text.c_str();
}

void host_on_vitals(PeerId from, Reader& r)
{
	Vitals v;
	if (!mode().decides_here() || !read_vitals(r, v))
		return;
	const u16 proxy = join::proxy_of_peer(from);
	if (proxy == coop::kNoId)
		return;
	store_vitals(proxy, v);
	++g_vitals_in;
	auto arr = g_host_arrivals.find(from);
	if (arr != g_host_arrivals.end() && arr->second.entered && mgr().now_ms() >= arr->second.entered + arrival::kWindowMs)
	{
		const HostArrival& a = arr->second;
		if (++g_host_arrival_lines <= kHostArrivalLines)
			::Msg("[coop] arrival (host): '%s' on '%s' %.0f s after entering: hp %.3f bleed %.3f rad %.3f sat %.3f (his report); "
			      "at the go hp %.3f bleed %.3f rad %.3f sat %.3f%s",
			    a.nick.c_str(), a.level.c_str(), float(mgr().now_ms() - a.entered) / 1000.f, v.health, v.bleeding, v.radiation,
			    v.satiety, a.before[0], a.before[5], a.before[2], a.before[1], a.have_before ? "" : " (no report before the go)");
		g_host_arrivals.erase(arr);
	}
	// What follows the floats is the layout of his things; a sender without it ends here (the host keeps what it has).
	std::vector<gear::Entry> layout;
	switch (gear::read_tail(r, layout, last_slot_here()))
	{
	case gear::TailRead::Ok:
		store_gear(proxy, layout);
		++g_gear_in;
		break;
	case gear::TailRead::Bad:
		if (++g_gear_bad <= 10)
			::Msg("! [coop] the layout of the equipment from peer #%u is malformed, ignored", from);
		break;
	case gear::TailRead::Absent: break;
	}
}

// Client: slots first, then the belt, then the backpack things that would not stay there by themselves (a weapon:
// the engine puts it in its slot when it can), in host numbering.
void capture_gear(CActor& actor, std::vector<gear::Entry>& out)
{
	out.clear();
	CInventory& inv = actor.inventory();
	const auto add = [&out](PIItem item, gear::Place place, u16 slot)
	{
		if (!item || item->object().getDestroy() || out.size() >= gear::kMaxEntries)
			return;
		const u16 id = join::to_host(item->object().ID());
		if (id == coop::kNoId)
			return;
		gear::Entry e;
		e.item = id;
		e.tag = gear::tag_of(item->object().cNameSect().c_str());
		e.place = place;
		e.slot = u8(slot);
		out.push_back(e);
	};
	for (u16 slot = inv.FirstSlot(); slot <= inv.LastSlot(); ++slot)
		add(inv.ItemFromSlot(slot), gear::Place::Slot, slot);
	for (PIItem item : inv.m_belt)
		add(item, gear::Place::Belt, 0);
	for (PIItem item : inv.m_ruck)
		if (item && !item->RuckDefault())
			add(item, gear::Place::Ruck, 0);
}

// Client, with a vitals report: the layout, when it changed or is due again. A live player always has something in
// his slots; an inventory that shows none was not read (coop_death.cpp carried_of) and must not
// replace what the host keeps.
void append_gear(Writer& w, CActor& actor, u64 now)
{
	std::vector<gear::Entry> layout;
	capture_gear(actor, layout);
	bool worn = false;
	for (const gear::Entry& e : layout)
		worn = worn || e.place != gear::Place::Ruck;
	if (!worn || (layout == g_gear_sent && now - g_gear_sent_at < kGearRefreshMs))
		return;
	gear::write_tail(w, layout);
	g_gear_sent = layout;
	g_gear_sent_at = now;
	++g_gear_out;
}

// Client, while the world it came back to loads: the host's copy of the layout, read once from the custom data of its
// former proxy (now the host's avatar here), where the host keeps it.
const gear::Table& gear_table()
{
	if (g_gear_table_built || !ai().get_alife())
		return g_gear_table;
	const CSE_ALifeDynamicObject* e = ai().alife().objects().object(join::my_proxy(), true);
	if (!e)
		return g_gear_table; // not loaded yet: asked again by the next item
	g_gear_table_built = true;
	std::string value;
	if (e->m_ini_string.size() && checkpoint::ini_get(e->m_ini_string.c_str(), "coop", "gear", value))
	{
		std::vector<gear::Entry> layout;
		const size_t refused = gear::from_text(value, layout, last_slot_here());
		g_gear_table.load(layout);
		::Msg("[coop] gear: the host kept %u placement(s) of my equipment%s", (u32)g_gear_table.size(),
		      refused ? " (some entries were refused)" : "");
	}
	return g_gear_table;
}

void client_send_vitals()
{
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	if (!actor)
		return;
	CActorCondition& c = actor->conditions();
	Vitals v;
	v.health = c.GetHealth();
	v.satiety = c.GetSatiety();
	v.radiation = c.GetRadiation();
	v.psy = c.GetPsyHealth();
	v.power = c.GetPower();
	v.bleeding = c.BleedingSpeed();
	Writer w(32);
	write_vitals(w, v);
	append_gear(w, *actor, mgr().now_ms());
	net::client_send(Msg::PlayerVitals, w);
	++g_vitals_out;
}

} // namespace

void arrival_host_leaves(PeerId peer, u16 proxy, const char* nick, const char* level, float x, float y, float z)
{
	HostArrival a;
	a.nick = nick ? nick : "?";
	a.level = level ? level : "?";
	const CSE_ALifeDynamicObject* e = ai().get_alife() ? ai().alife().objects().object(proxy, true) : nullptr;
	a.have_before = e && e->m_ini_string.size() && arrival::parse_vitals(e->m_ini_string.c_str(), a.before);
	if (g_host_arrival_lines < kHostArrivalLines)
		::Msg("[coop] arrival (host): '%s' goes to '%s' with hp %.3f bleed %.3f rad %.3f sat %.3f (his last report), put beside the "
		      "exit's point [%.2f %.2f %.2f] at its height (his machine puts him on the ground)",
		    a.nick.c_str(), a.level.c_str(), a.before[0], a.before[5], a.before[2], a.before[1], x, y, z);
	g_host_arrivals[peer] = a;
}

void arrival_host_entered(PeerId peer)
{
	auto it = g_host_arrivals.find(peer);
	if (it != g_host_arrivals.end())
		it->second.entered = mgr().now_ms() ? mgr().now_ms() : 1;
}

namespace
{
// CEntityCondition::BleedingSpeed of one unit of wound size on this actor (its bleed_speed_k), measured with a wound that is
// taken away again: the wounds must be cleared before.
float bleed_speed_k(CActorCondition& c)
{
	CWound* w = c.AddWound(0.f, ALife::eHitTypeWound, 0);
	if (!w)
		return 0.f;
	w->AddHit(1.f, ALife::eHitTypeWound);
	const float k = c.BleedingSpeed();
	c.ClearWounds();
	return k;
}

// The own actor's save kept across a world load (coop_players.h condition_carry_take).
struct ConditionCarry
{
	bool have = false;
	u32 epoch = 0; // the world it is for
	float health = 1.f;
	u16 stance = 0; // mcCrouch | mcAccel of his movement state
	u16 lit_torch = coop::kNoId; // the id of his head torch if it was lit (ids of his things are the same in the next world)
	u32 from_world = 0; // join::world_generation() of the world it was taken in: it is never put back into that one
	xr_vector<u8> data; // CActor::save of the own actor: what a single player's save holds of him
};
ConditionCarry g_carry;
u32 g_vitals_world = 0; // join::world_generation() of the world the own condition was put back in (0: none)
u32 g_carried_world = 0; // ... and of the one where it came from g_carry

// What this process held goes into the new actor through the engine's own CActor::load, the way a single player's save
// does: the condition (wounds by bone and kind, alcohol, medicine at work, flags, boosters with their seconds and their
// effect), the slot in his hands, the quick slots, the PDA map filters. The host's boosters leave first with their
// effect (ClearBoosters): load would add the player's on top of them. `in_load`: called from CActor::load itself (the
// right moment: before the items come and the first update); else the first frame the world is up (a late second try).
bool restore_carried_actor(CActor& actor, bool in_load)
{
	// The world it was taken in is still up for some frames after the load is issued (the engine defers the
	// disconnect), with the new epoch already set: its actor must not take the state back
	if (!g_carry.have || g_carry.from_world == join::world_generation())
		return false;
	ConditionCarry carry;
	std::swap(carry, g_carry); // used once, and taken out before load: CActor::load asks for it again at its end
	g_carried_world = 0;
	if (carry.epoch != mgr().session().world_epoch() || carry.data.empty())
	{
		::Msg("[coop] my state kept for the world of epoch %u is not for this one (epoch %u): the host's record is used",
		    carry.epoch, mgr().session().world_epoch());
		return false;
	}
	CActorCondition& c = actor.conditions();
	c.ClearBoosters();
	IReader r(carry.data.data(), int(carry.data.size()));
	actor.load(r);
	if (!in_load)
	{
		// the role swap gave him this health already (condition_carry_health); a late try sets it again
		const float was = c.GetHealth();
		health_ledger::coop_set_health(c, clampr(carry.health, 0.05f, c.GetMaxHealth()));
		join::arrival_apply("restore", was, c.GetHealth());
	}
	g_carried_world = join::world_generation();
	g_vitals_world = g_carried_world;
	g_vitals_restored = true;
	::Msg("[coop] restored my state as I left with it (%s): health %.3f, satiety %.3f, radiation %.3f, psy %.3f, power %.3f, "
	      "bleeding %.3f, alcohol %.3f, %u wound(s), %u booster(s)",
	    in_load ? "in the load" : "first frame", in_load ? carry.health : c.GetHealth(), c.GetSatiety(), c.GetRadiation(),
	    c.GetPsyHealth(), c.GetPower(), c.BleedingSpeed(), c.GetAlcohol(), u32(c.wounds().size()),
	    u32(c.GetCurBoosterInfluences().size()));
	return true;
}

// Client, once after join: our proxy (now the host avatar here) carries our saved vitals.
void client_restore_vitals()
{
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	const u16 host_avatar = join::my_proxy();
	if (!actor || host_avatar == coop::kNoId)
		return;
	if (!ai().get_alife())
		return;
	const CSE_ALifeDynamicObject* e = ai().alife().objects().object(host_avatar, true);
	g_vitals_restored = true;
	g_vitals_world = join::world_generation();
	CActorCondition& c = actor->conditions();
	if (restore_carried_actor(*actor, false))
		return;
	// No condition of his own was held for this world (a join, a rejoin, a save the host loaded). What the
	// host's client data put here and no report brings back goes: the host's boosters with their effect (the scripts put
	// the player's own back from his record), his alcohol, his medicine at work, his once-per-game flags.
	c.DropLoadedExtras();
	// The actor's client data in the save is the host's: radiation, wounds and the rest of the
	// host's condition came with it. Only health came from our character (role swap).
	const char* at = e && e->m_ini_string.size() ? strstr(e->m_ini_string.c_str(), "vitals =") : nullptr;
	Vitals v;
	if (!at || sscanf(at, "vitals = %f,%f,%f,%f,%f,%f", &v.health, &v.satiety, &v.radiation, &v.psy, &v.power,
	                  &v.bleeding) != 6)
	{
		// A new character: nothing of the host's state, fresh values as a new game starts them
		// (CEntityCondition / CActorCondition::reinit).
		c.ClearWounds();
		c.SetRadiation(0.f);
		c.SetSatiety(1.f);
		c.SetPsyHealth(1.f);
		c.SetMaxPower(1.f);
		c.MaxPower();
		::Msg("[coop] new character: fresh condition (satiety, psy health, power)");
		return;
	}
	// The wounds of the actor's client data are the host's: they always go, and the player's own bleeding comes back as one
	// wound of its size. Kept otherwise, a bleeding client would go on bleeding with the host's wounds after every level change.
	c.ClearWounds();
	const float wound = arrival::restore_wounds(v.bleeding, bleed_speed_k(c));
	if (wound > 0.f)
	{
		if (CWound* w = c.AddWound(0.f, ALife::eHitTypeWound, 0))
			w->AddHit(wound, ALife::eHitTypeWound);
	}
	const float was = c.GetHealth();
	health_ledger::coop_set_health(c, clampr(v.health, 0.05f, c.GetMaxHealth())); // in the health ledger
	join::arrival_apply("restore", was, c.GetHealth()); // the spawn already has it (role swap): no jump
	c.SetSatiety(v.satiety);
	c.SetRadiation(v.radiation);
	c.ChangePsyHealth(v.psy - c.GetPsyHealth());
	c.ChangePower(v.power - c.GetPower());
	::Msg("[coop] restored my condition: health %.2f, satiety %.2f, radiation %.2f, bleeding %.3f (now %.3f)", v.health,
	    v.satiety, v.radiation, v.bleeding, c.BleedingSpeed());
}
} // namespace

namespace
{
// PlayerEquip, in both tables
void on_equip_msg(PeerId from, Reader& r)
{
	if (mode().decides_world() || mgr().is_live_client())
		on_equip(from, r);
}
} // namespace

void equip_install_server(Session& s)
{
	s.on(Msg::PlayerEquip, &on_equip_msg);
	s.on(Msg::PlayerVitals, &host_on_vitals);
}

void equip_install_client(Endpoint& e) { e.on(Msg::PlayerEquip, &on_equip_msg); }

void on_item_spawn(SInvItemPlace& place, const CSE_Abstract& e)
{
	// Our clone of a weapon (a scope, a kit, a detach) takes the slot its old weapon had, as
	// in single player, where the old one is released before the clone is registered (xrCoop/coop_clone_slot.h)
	u16 clone_slot = NO_ACTIVE_SLOT;
	if (e.ID_Parent == 0 && mgr().active() && !mode().decides_world() && requests::clone_spawn_slot(e.ID, clone_slot))
	{
		place.type = eItemPlaceSlot;
		place.slot_id = clone_slot;
		return;
	}
	// Only the things of a client's own character in the world it came back to: they spawn as children of its actor
	// (parent 0 after the role swap, coop_join on_alife_objects_loaded). Everything else keeps what the engine gave it.
	if (e.ID_Parent != 0 || mode().decides_world() || !join::client_loading_world())
		return;
	if (!g_gear_table_built)
	{
		g_gear_logged = false;
		for (u32& n : g_gear_placed)
			n = 0;
	}
	const gear::Entry* g = gear_table().find(e.ID, gear::tag_of(e.s_name.c_str()));
	if (!g)
		return;
	CActor* actor = smart_cast<CActor*>(Level().Objects.net_Find(0));
	if (!actor)
		return;
	switch (g->place)
	{
	case gear::Place::Slot:
	{
		// Inventory::Take with strict placement trusts the place: a slot another item took first (one the layout does not
		// know, e.g. picked up after the last report) would be overwritten and that item left with a slot it is not in.
		CInventory& inv = actor->inventory();
		if (g->slot > inv.LastSlot() || inv.ItemFromSlot(g->slot))
		{
			++g_gear_placed[0];
			return; // the engine's own default
		}
		place.type = eItemPlaceSlot;
		place.slot_id = g->slot;
		break;
	}
	case gear::Place::Belt: place.type = eItemPlaceBelt; break;
	case gear::Place::Ruck: place.type = eItemPlaceRuck; break;
	}
	++g_gear_placed[u32(place.type) & 3u];
}

bool avatar_safemode(u16 avatar_id, bool& lowered)
{
	auto it = g_applied.find(avatar_id);
	const Equip* e = it != g_applied.end() ? &it->second : nullptr;
	if (!e)
	{
		auto p = g_pending.find(avatar_id);
		e = p != g_pending.end() ? &p->second : nullptr;
	}
	if (!e)
		return false; // not reported yet
	lowered = e->safemode;
	return true;
}

bool avatar_headlamp(u16 avatar_id)
{
	auto it = g_applied.find(avatar_id);
	return it != g_applied.end() && it->second.torch;
}

void condition_carry_take(u32 to_epoch)
{
	CActor* actor = is_mirror() && g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
	// His own state is in this actor when he plays in this world, or when he was still loading it and the load had put
	// his held state into it already (a second reset during the load would lose it otherwise).
	const bool own = actor && actor->ID() == 0 &&
	                 (mgr().is_live_client() || (join::client_loading_world() && condition_carried()));
	if (!own)
	{
		// not in a world of his own now (the load before this one never let him in): what he left with is still his
		if (g_carry.have)
			g_carry.epoch = to_epoch;
		return;
	}
	CActorCondition& c = actor->conditions();
	// A player who is down, dead or watching has no standing character's state to take along. The engine's
	// save of a dead condition holds no power, radiation or wounds (CEntityCondition::save), so the host's would stay on
	// him; and a downed player's 0.01 health is not what he stands up with. He gets the host's record.
	if (survival::life_of(0) != survival::Life::Alive || c.GetHealth() <= 0.f)
	{
		::Msg("[coop] my state is not kept for the world of epoch %u: I am %s (the host's record is used)", to_epoch,
		    survival::life_name(survival::life_of(0)));
		g_carry = ConditionCarry();
		return;
	}
	NET_Packet P;
	P.write_start();
	actor->save(P); // CActor::save: what the engine writes of the actor into a single player's save
	g_carry = ConditionCarry();
	g_carry.have = true;
	g_carry.epoch = to_epoch;
	g_carry.from_world = join::world_generation();
	g_carry.health = c.GetHealth();
	g_carry.stance = u16(actor->MovingState() & (mcCrouch | mcAccel));
	for (PIItem item : actor->inventory().m_all)
	{
		CTorch* torch = smart_cast<CTorch*>(item);
		if (torch && torch->torch_active())
		{
			g_carry.lit_torch = item->object().ID();
			break;
		}
	}
	g_carry.data.assign(P.B.data, P.B.data + P.B.count);
	::Msg("[coop] my state is kept for the world of epoch %u: health %.3f, %u wound(s), %u booster(s), stance %u, torch %s, "
	      "%u byte(s)",
	    to_epoch, g_carry.health, u32(c.wounds().size()), u32(c.GetCurBoosterInfluences().size()), u32(g_carry.stance),
	    g_carry.lit_torch != coop::kNoId ? "lit" : "dark", u32(g_carry.data.size()));
}

bool condition_carry_extras(u32 epoch, u16& stance, u16& lit_torch)
{
	if (!g_carry.have || g_carry.epoch != epoch || g_carry.data.empty())
		return false;
	stance = g_carry.stance;
	lit_torch = g_carry.lit_torch;
	return true;
}

void own_actor_loaded(CActor& actor)
{
	if (!g_carry.have || !mgr().active() || !is_mirror() || !join::client_loading_world() || actor.ID() != 0)
		return;
	restore_carried_actor(actor, true);
}

void condition_carry_drop()
{
	g_carry = ConditionCarry();
}

bool condition_carry_health(u32 epoch, float& health)
{
	if (!g_carry.have || g_carry.epoch != epoch || g_carry.data.empty())
		return false;
	health = g_carry.health;
	return true;
}

bool condition_carried()
{
	return g_carried_world != 0 && g_carried_world == join::world_generation();
}

bool own_condition_held(const CEntityCondition* condition)
{
	if (!mgr().active() || mode().decides_world() || !join::client_loading_world() || !g_pGameLevel)
		return false;
	CActor* actor = smart_cast<CActor*>(Level().CurrentEntity());
	return actor && static_cast<const CEntityCondition*>(&actor->conditions()) == condition;
}

void equip_reset()
{
	destroy_lights();
	g_last_sent = Equip();
	g_pending.clear();
	g_applied.clear();
	g_last_check = g_last_refresh = g_last_vitals = 0;
	// A client going live resets this module too, and its condition is back by then (g_vitals_world): once a world
	g_vitals_restored = g_vitals_world != 0 && g_vitals_world == join::world_generation();
	g_gear_sent.clear(); // the next session reports the layout at once
	g_gear_sent_at = 0;
	g_gear_table.clear();
	g_gear_table_built = false;
	g_gear_logged = true;
	// g_host_arrivals stays: it is the host's book of arrivals that span a level change. players::reset (and this) runs at a
	// session's start and end, on a client at its group load or rejoin (sync::reset) and when it goes live; NOT at the host's
	// own world change (the other players' snapshots outlive it, coop_players.cpp on_object_spawn culls them)
}

// A client that is still loading the world (players::frame, before its live gate): a player
// without a held state (a join, a rejoin, a rolled back world) gets the condition of the host's record the first frame the
// loaded world is up, not when the screen lets him in. Otherwise the condition would be the host's, and it would run: the
// host's medkit would heal the client under the loading screen and the restore would take it back in one frame, which a
// modded HUD shows as a hit. The condition stands still while he loads (own_condition_held).
void equip_loading_frame()
{
	if (g_pGameLevel && is_mirror() && join::client_loading_world() && g_vitals_world != join::world_generation())
		client_restore_vitals();
}

void equip_frame()
{
	PROF_EVENT("coop/coop_equip/equip_frame");
	const bool live = mode().decides_world() || mgr().is_live_client();
	if (!live || !g_pGameLevel)
		return;
	const u64 now = mgr().now_ms();

	if (mgr().is_live_client() && !g_vitals_restored)
		client_restore_vitals();

	// The world loaded: the host's copy of the layout did its work (on_item_spawn), say what it did and let it go.
	if (mgr().is_live_client() && g_gear_table_built)
	{
		if (!g_gear_logged && (g_gear_table.size() || g_gear_placed[0]))
			::Msg("[coop] gear: %u thing(s) put where they were (slots %u, belt %u, backpack %u), %u left to the engine "
			      "(the slot was taken)",
			      g_gear_placed[1] + g_gear_placed[2] + g_gear_placed[3], g_gear_placed[1], g_gear_placed[2],
			      g_gear_placed[3], g_gear_placed[0]);
		g_gear_logged = true;
		g_gear_table.clear();
		g_gear_table_built = false;
	}

	if (now - g_last_check >= kEquipCheckMs)
	{
		g_last_check = now;
		Equip e;
		if (capture_equip(e) && (!(e == g_last_sent) || now - g_last_refresh >= kEquipRefreshMs))
		{
			g_last_refresh = now;
			send_equip(e);
		}
		for (auto it = g_pending.begin(); it != g_pending.end();)
		{
			if (apply_equip(it->first, it->second))
				it = g_pending.erase(it);
			else
				++it;
		}
	}

	if (mgr().is_live_client() && now - g_last_vitals >= kVitalsMs)
	{
		g_last_vitals = now;
		client_send_vitals();
	}

	hand_light_frame();
}

// Diagnostics of a player's torch, with the session debug on (debug::on): every switch of a player's torch on this machine, with
// where the item is, up to kTorchLines per process. What should light one: OnH_B_Independent puts it out, the binder lights only
// what its own actor has in the slot, apply_equip keeps an avatar's dark, the head light goes with the owner's PlayerEquip.
void on_torch_switch(const CTorch& torch, bool on)
{
	constexpr u32 kTorchLines = 200;
	static u32 lines = 0;
	if (!g_pGameLevel || !mgr().active() || !debug::on() || lines >= kTorchLines)
		return;
	const CObject* parent = torch.H_Parent();
	const CGameObject* holder = smart_cast<const CGameObject*>(parent);
	const bool mine = parent && parent == Level().CurrentEntity();
	if (holder && !mine && !world::is_player_character(holder))
		return; // an NPC's lamp at dusk
	++lines;
	const CInventoryOwner* owner = smart_cast<const CInventoryOwner*>(parent);
	const Fvector& at = torch.Position();
	::Msg("[coop] torch %u [%s] %s on this machine: %s (holder %u), place %u, slot %u, worn %d, at %.1f %.1f %.1f, %.1f m from the camera",
	      torch.ID(), torch.cNameSect().c_str(), on ? "on" : "off", mine ? "on me" : holder ? "on an avatar" : "on nobody",
	      holder ? u32(holder->ID()) : u32(coop::kNoId), u32(torch.CurrPlace()), u32(torch.CurrSlot()), owner && owner->attached(&torch) ? 1 : 0,
	      at.x, at.y, at.z, at.distance_to(Device.vCameraPosition));
}

void equip_resend()
{
	g_last_sent = Equip();
	g_last_refresh = 0;
}

void equip_print_status()
{
	::Msg("[coop]   equipment: %llu out, %llu in, %u pending (%llu waits of an avatar without its server entity), %llu visuals "
	      "refused, %llu PDAs not held (attachable_items); vitals: %llu out, %llu in",
	      g_equip_out, g_equip_in, (u32)g_pending.size(), g_equip_no_entity, g_visual_bad, g_pda_refused, g_vitals_out,
	      g_vitals_in);
	::Msg("[coop]   equipment layout: %llu out, %llu in, %llu malformed; last placed on a rejoin: slots %u, belt %u, "
	      "backpack %u, %u left to the engine",
	      g_gear_out, g_gear_in, g_gear_bad, g_gear_placed[1], g_gear_placed[2], g_gear_placed[3], g_gear_placed[0]);
	::Msg("[coop]   hand lights: %u on, head torches: %u on, %llu made, %llu unknown sections | my flashlight %s, "
	      "head torch %s, safe mode %s",
	      (u32)g_lights.size(), (u32)g_head_lights.size(), g_lights_made, g_lights_bad,
	      g_last_sent.hand_light ? g_last_sent.light_section.c_str() : "off", g_last_sent.torch ? "on" : "off",
	      g_last_sent.safemode ? "on" : "off");
}
} // namespace players
} // namespace coop
