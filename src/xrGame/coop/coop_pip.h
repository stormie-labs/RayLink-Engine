// The lens view (picture in picture) of the local actor's weapon. A weapon's section (pip_magnification, pip_objective_mm,
// pip_eye_relief_mm) or a script (coop.pip) gives it an optic; the engine turns the optic into the lens camera's angle, the look
// speed behind the lens and two shader lanes any lens shader can read (bus_pip_view, bus_pip_eyebox). The optics are
// xrCoop/coop_pip_rules.h; the renderer draws the lens view inside the frame (xrEngine/coop/coop_lens_view.h). A weapon without
// an optic whose lens the renderer draws (the stock second view, a scope-lens material that samples the frame) gets the lens view
// at the stock zoom's angle while the main camera keeps g_fov; any other weapon keeps the stock zoom.
#pragma once

struct lua_State;

namespace coop
{
namespace pip
{
// Once per frame, before the level's objects update (coop's frame hook): the weapon in the local actor's hands and its optic. With
// an optic the zoom moves toward its target, the eye box follows the aim, the lanes are written and the lens view is asked for
// while the player aims; without one the lens state and the lanes go off and nothing is asked.
void frame();

// The factor on the mouse look of a camera of `camera_fov` degrees: 1 unless a lens takes the zoom (an optic's lens view while it is
// up; a stock lens gives back the stock zoomed look).
float look_scale(float camera_fov);

// A lens takes the zoom from the main camera this frame: the player zooms through an optic or a stock lens (the stock second view,
// a scope-lens material) the renderer draws. The view around the scope keeps the player's own field of view; only the lens
// magnifies.
bool lens_leads();

void register_lua(lua_State* L);
void register_console();
} // namespace pip
} // namespace coop
