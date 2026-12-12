// The lens view of the local actor's weapon; see coop_pip.h. frame() and the mouse look run on the main thread; the Lua calls may
// come from the game thread while the frame renders, so they change only the kept data (g_lens) and frame() alone applies it to
// the renderer and the shader lanes, before the next frame renders.
#include "stdafx.h"
#include "pch_script.h"
#include "coop_pip.h"
#include "coop_lua.h"
#include "xrCoop/coop_ids.h"
#include "xrCoop/coop_lens_rules.h"
#include "xrCoop/coop_pip_rules.h"

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/shader_bus.h"
#include "../../xrEngine/coop/coop_lens_view.h"
#include "Actor.h"
#include "Inventory.h"
#include "Level.h" // g_fov
#include "Weapon.h"

extern float g_ironsights_factor; // xrEngine's console: the stock iron sights zoom

namespace coop
{
namespace pip
{
namespace
{
constexpr const char* kLaneView = "pip_view";
constexpr const char* kLaneEyeBox = "pip_eyebox";
constexpr const char* kLaneOwner = "engine";
constexpr const char* kKeyMagnification = "pip_magnification"; // "4" or "1.5, 6": the section has an optic
constexpr const char* kKeyObjective = "pip_objective_mm";
constexpr const char* kKeyEyeRelief = "pip_eye_relief_mm";
constexpr float kDefaultZoomRate = 12.f; // per second: a zoom change is mostly done in a quarter second
constexpr float kMaxZoomRate = 60.f;
constexpr float kMinLookScale = 0.1f;
constexpr float kMaxLookScale = 4.f;
constexpr float kStockFovRate = 10.f; // per second: the stock camera's ease of its angle (CCameraManager::Update)
constexpr float kAimedRotation = 0.05f; // the weapon is this far into its aim: the stock second view's threshold
constexpr float kSettledAim = 0.99f; // the weapon has turned into its aim: its lens sits in front of the eye

float g_zoom_rate = kDefaultZoomRate; // pip_zoom_rate: 0 jumps to the new magnification
float g_look_scale = 1.f; // pip_look_scale: the player's own factor on the look behind the lens

// One shader lane the engine owns: registered with its first value that is not zero (a lane nobody registered reads zero, so a game
// that never gives an optic leaves the ids free), written only when its value changes.
struct Lane
{
	const char* id;
	const char* description;
	u32 token = 0;
	bool tried = false;
	Fvector4 written = {0.f, 0.f, 0.f, 0.f};

	void write(float x, float y, float z, float w)
	{
		if (!tried && x == 0.f && y == 0.f && z == 0.f && w == 0.f)
			return;
		if (!tried)
		{
			tried = true;
			token = ShaderBus::try_register(id, kLaneOwner, description, kLaneOwner);
			if (!token)
			{
				const char* holder = ShaderBus::owner_of(id);
				::Msg("! [pip] shader lane %s was refused (held by '%s'): lens shaders do not get the lens view", id,
					holder ? holder : "?");
			}
		}
		if (!token || (written.x == x && written.y == y && written.z == z && written.w == w))
			return;
		written.set(x, y, z, w);
		ShaderBus::set(token, x, y, z, w);
	}
};

Lane g_view{kLaneView, "lens view: up (1/0), view angle deg, magnification, base angle deg"};
Lane g_eye{kLaneEyeBox, "lens eye box: shadow 0..1, eye offset direction right, up, exit pupil mm"};

// The optic kept (a section's or a script's), and what the frames made of it. Lua writes only these data; frame() alone applies
// them to the renderer and the shader lanes.
struct Lens
{
	u16 weapon = kNoId; // the weapon the optic belongs to; kNoId: no optic
	shared_str section; // that weapon's section; empty for a script's optic until its first frame in the hands
	u16 checked = kNoId; // the last weapon in the hands whose section was read: once per weapon, not per frame
	shared_str checked_section; // an id comes back for another object: the section tells them apart
	Optic optic{};
	float target = kMinMagnification;
	float magnification = kMinMagnification;
	float fov = 0.f;
	bool up = false; // the lens view is asked for: look_scale answers the lens look
	Drift base{0.f, 0.f};
	bool based = false; // the first frame of the optic seeds the baseline: the eye starts centred
	EyeBox eye{0.f, 0.f, 0.f, 0.f};
};

Lens g_lens;

// A weapon without an optic of its own whose lens the renderer can draw (xrCoop/coop_lens_rules.h stock_lens): the lens view takes
// the stock zoom's angle and the main camera keeps g_fov. frame() rebuilds it every frame.
struct StockLens
{
	bool leads = false; // the player zooms through it: look_scale answers the stock zoomed look
	float fov = 0.f; // the lens view's angle, moving toward the zoom's as the stock camera does (kStockFovRate)
	float look_fov = 0.f; // the angle the stock zoom gave the main camera: the look speed behind the lens
};

StockLens g_stock;
bool g_leads = false; // a lens takes the zoom from the main camera this frame (CActor::currentFOV keeps g_fov)

// True when the optic kept is `weapon`'s (its section's or a script's).
bool has_optic(const CWeapon& weapon)
{
	return g_lens.weapon != kNoId &&
		optic_belongs(g_lens.weapon, g_lens.section.c_str(), weapon.ID(), weapon.cNameSect().c_str());
}

// The optic the weapon's section declares (kKeyMagnification and the two optional keys). A line that makes no optic is said in
// the log: the data is wrong, the weapon keeps the stock lens path.
bool section_optic(const CWeapon& weapon, Optic& out)
{
	const shared_str& sect = weapon.cNameSect();
	if (!pSettings->line_exist(sect, kKeyMagnification))
		return false;
	float lo = 0.f;
	float hi = 0.f;
	const bool parsed = parse_magnification(pSettings->r_string(sect, kKeyMagnification), lo, hi);
	out = {lo, hi, READ_IF_EXISTS(pSettings, r_float, sect, kKeyObjective, kDefaultObjectiveMm),
		READ_IF_EXISTS(pSettings, r_float, sect, kKeyEyeRelief, kDefaultEyeReliefMm)};
	if (parsed && valid(out))
		return true;
	::Msg("! [pip] [%s] %s, %s, %s make no optic: the weapon keeps the stock lens", sect.c_str(), kKeyMagnification,
		kKeyObjective, kKeyEyeRelief);
	return false;
}

// A weapon came into the hands: it takes its section's optic, unless the optic kept is already its own (a script's or the
// section's). A weapon without one leaves the kept optic alone.
void adopt(const CWeapon& weapon)
{
	const u16 id = weapon.ID();
	const shared_str& sect = weapon.cNameSect();
	if (g_lens.weapon == id)
	{
		if (!g_lens.section.size())
			g_lens.section = sect; // a script's optic meets its weapon
		return;
	}
	if (g_lens.checked == id && g_lens.checked_section == sect)
		return;
	g_lens.checked = id;
	g_lens.checked_section = sect;
	Optic optic{};
	if (!section_optic(weapon, optic))
		return;
	g_lens = Lens{};
	g_lens.weapon = id;
	g_lens.section = sect;
	g_lens.checked = id;
	g_lens.checked_section = sect;
	g_lens.optic = optic;
	g_lens.target = optic.mag_min;
	g_lens.magnification = optic.mag_min;
}

void off()
{
	g_lens.up = false;
	g_leads = false;
	g_stock = StockLens{};
	lens_view::ask({});
	g_view.write(0.f, 0.f, 0.f, 0.f);
	g_eye.write(0.f, 0.f, 0.f, 0.f);
}

// The optic is dropped as data; the next frame() takes the lens view and the lanes off.
void forget()
{
	g_lens = Lens{};
}

// The weapon in the hands of the actor this machine plays and looks through, and whether the player aims down its sight from the
// first-person camera (the conditions of the stock second view, without its lens angle). `zoomed`: the player zooms the sight from
// that camera (the stock zoom's condition on the main camera), also while the weapon is still turning into its aim. Null: no
// level, no actor of its own, dead, another camera's entity or no weapon in the hands.
CWeapon* weapon_in_hands(bool& aimed, bool& zoomed)
{
	aimed = false;
	zoomed = false;
	// The pump runs this before the stock frame's own ready check: a loading level's actor has no conditions or inventory yet.
	CActor* actor = g_pGameLevel && g_pGameLevel->bReady ? Actor() : nullptr;
	if (!actor || actor->getDestroy() || Level().CurrentEntity() != actor || !actor->g_Alive())
		return nullptr;
	CWeapon* weapon = smart_cast<CWeapon*>(actor->inventory().ActiveItem());
	if (!weapon)
		return nullptr;
	const bool sight = weapon->GetZoomType() == 0 && actor->cam_Active() == actor->cam_FirstEye();
	aimed = sight && weapon->GetZRotatingFactor() > kAimedRotation;
	zoomed = sight && weapon->IsZoomed();
	return weapon;
}

// The weapon has a stock lens the renderer draws: the stock second view, or a scope-lens material its scope drew last frame.
// ZoomTexture() is asked only while the player zooms, as the stock zoom asks it: it also resets the 2D scope flag as it answers.
bool stock_lens_weapon(CWeapon& weapon, bool zoomed)
{
	const bool overlay = zoomed && weapon.ZoomTexture() != nullptr;
	return lens_view::stock_lens(weapon.IsSecondVPZoomPresent() != 0.f, lens_view::scope_lens_drawn(), overlay);
}

// One frame of a stock lens (after off()): the lens view at the angle its lens samples, drawn when the stock path showed it; the
// main camera at g_fov while the player zooms; the look speed of the stock zoom. The optic lanes stay off: they describe an optic,
// a stock lens has none.
void stock_frame(CWeapon& weapon, bool aimed, bool zoomed)
{
	const bool second_view = weapon.IsSecondVPZoomPresent() != 0.f;
	g_stock.look_fov = stock_zoom_fov(g_fov, weapon.GetZoomFactor(), g_ironsights_factor);
	const float target = stock_lens_fov(second_view, weapon.GetSecondVPFov(), g_stock.look_fov);
	const bool up = lens_view::stock_lens_up(second_view, aimed, zoomed);
	// The stock camera eases its angle toward the zoom's (CCameraManager::Update): the lens view eases the same way from the
	// player's own angle, so the zoom grows into the lens instead of jumping to it.
	g_stock.fov = up ? approach(g_stock.fov > 0.f ? g_stock.fov : g_fov, target, kStockFovRate, Device.fTimeDelta) : 0.f;
	g_stock.leads = zoomed;
	g_leads = zoomed;
	// A lens material samples the lens view at its own screen position; a second-view lens samples it whole.
	const bool screen_lens = !second_view && weapon.GetZRotatingFactor() >= kSettledAim;
	lens_view::ask({up, up ? g_stock.fov : target, up && screen_lens});
}

// ---------------------------------------------------------------- Lua: coop.pip

// coop.pip.set_optic(id, mag_min, mag_max, objective_mm, eye_relief_mm) -> true | false, why. The optic of the weapon `id`, over its
// section's; one optic is kept at a time. A new weapon starts at its lowest magnification, the same weapon keeps its zoom inside
// the new range.
int l_set_optic(lua_State* L)
{
	u16 id = kNoId;
	double v[4] = {};
	bool ok = lua_api::arg_object_id(L, 1, id);
	for (int i = 0; ok && i < 4; ++i)
		ok = lua_api::arg_number(L, 2 + i, v[i]);
	const Optic optic{float(v[0]), float(v[1]), float(v[2]), float(v[3])};
	if (!ok || !valid(optic))
	{
		lua_pushboolean(L, 0);
		lua_pushstring(L, "bad arguments");
		return 2;
	}
	if (g_lens.weapon != id)
	{
		g_lens = Lens{};
		g_lens.weapon = id;
		g_lens.target = optic.mag_min;
		g_lens.magnification = optic.mag_min;
	}
	g_lens.optic = optic;
	g_lens.target = clamp_magnification(optic, g_lens.target);
	lua_pushboolean(L, 1);
	return 1;
}

// coop.pip.set_magnification(mag) -> true | false, why. The zoom the lens moves to, kept inside the optic's range.
int l_set_magnification(lua_State* L)
{
	double mag = 0.0;
	if (!lua_api::arg_number(L, 1, mag))
	{
		lua_pushboolean(L, 0);
		lua_pushstring(L, "bad arguments");
		return 2;
	}
	if (g_lens.weapon == kNoId)
	{
		lua_pushboolean(L, 0);
		lua_pushstring(L, "no optic");
		return 2;
	}
	g_lens.target = clamp_magnification(g_lens.optic, float(mag));
	lua_pushboolean(L, 1);
	return 1;
}

// coop.pip.clear(): the optic is dropped; the weapon in the hands takes its section's again (or the stock lens path).
int l_clear(lua_State*)
{
	forget();
	return 0;
}

// coop.pip.state() -> nil without an optic, else {weapon, up, magnification, target, fov, shadow}.
int l_state(lua_State* L)
{
	if (g_lens.weapon == kNoId)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_createtable(L, 0, 6);
	lua_api::set_num(L, "weapon", g_lens.weapon);
	lua_api::set_bool(L, "up", g_lens.up);
	lua_api::set_num(L, "magnification", g_lens.magnification);
	lua_api::set_num(L, "target", g_lens.target);
	lua_api::set_num(L, "fov", g_lens.fov);
	lua_api::set_num(L, "shadow", g_lens.eye.shadow);
	return 1;
}
} // namespace

void frame()
{
	bool aimed = false;
	bool zoomed = false;
	CWeapon* weapon = weapon_in_hands(aimed, zoomed);
	if (weapon && g_lens.weapon == weapon->ID() && !has_optic(*weapon))
		forget(); // the id names another object now: the optic went with its weapon
	if (weapon)
		adopt(*weapon);
	const bool renderer_draws = lens_view::renderer_draws_pass();
	if (!weapon || !lens_view::lens_ready(has_optic(*weapon), renderer_draws))
	{
		const float eased = g_stock.fov; // the stock lens's eased angle lives across frames
		off(); // stock: nothing asked, look scale 1, lanes left as they are (zero, or never registered)
		if (weapon && renderer_draws && stock_lens_weapon(*weapon, zoomed))
		{
			g_stock.fov = eased;
			stock_frame(*weapon, aimed, zoomed);
		}
		return;
	}
	g_stock = StockLens{};
	const float dt = Device.fTimeDelta;
	g_lens.magnification = step_magnification(g_lens.magnification, g_lens.target, g_zoom_rate, dt);
	g_lens.fov = fov_for_magnification(g_fov, g_lens.magnification);
	g_lens.up = aimed;
	g_leads = zoomed;
	lens_view::ask({aimed, g_lens.fov});

	const Fvector& barrel = weapon->get_LastFD();
	const Drift now{barrel.dotproduct(Device.vCameraRight), barrel.dotproduct(Device.vCameraTop)};
	g_lens.base = g_lens.based ? follow(g_lens.base, now, kDriftRate, dt) : now;
	g_lens.based = true;
	const Drift offset = eye_offset_mm(g_lens.base, now, g_lens.optic.eye_relief_mm);
	g_lens.eye = eye_box(g_lens.optic, g_lens.magnification, offset.x, offset.y);

	g_view.write(aimed ? 1.f : 0.f, g_lens.fov, g_lens.magnification, g_fov);
	g_eye.write(g_lens.eye.shadow, g_lens.eye.dir_x, g_lens.eye.dir_y, g_lens.eye.exit_pupil_mm);
}

bool lens_leads()
{
	return g_leads;
}

float look_scale(float camera_fov)
{
	if (g_lens.up)
		return pip::look_scale(camera_fov, g_lens.fov, g_look_scale);
	if (g_stock.leads)
		return stock_look_scale(camera_fov, g_stock.look_fov);
	return 1.f;
}

void register_lua(lua_State* L)
{
	forget(); // a new Lua state is a new level: the old level's weapon ids mean nothing in it
	static const luaL_Reg fns[] = {
		{"set_optic", &l_set_optic},
		{"set_magnification", &l_set_magnification},
		{"clear", &l_clear},
		{"state", &l_state},
		{nullptr, nullptr},
	};
	lua_api::fill(L, "pip", fns); // without the table coop: coop_script logs it
}

void register_console()
{
	CMD4(CCC_Float, "pip_zoom_rate", &g_zoom_rate, 0.f, kMaxZoomRate);
	CMD4(CCC_Float, "pip_look_scale", &g_look_scale, kMinLookScale, kMaxLookScale);
}
} // namespace pip
} // namespace coop
