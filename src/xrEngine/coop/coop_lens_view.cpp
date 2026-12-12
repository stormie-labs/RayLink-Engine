// See coop_lens_view.h. Main thread only: the game's frame writes, the render that follows reads.
#include "stdafx.h"
#include "coop_lens_view.h"
#include "../../xrCoop/coop_lens_rules.h"

namespace coop
{
namespace lens_view
{
namespace
{
Request g_asked;
bool g_drawing = false;
bool g_renderer_draws = false; // the renderer is one process-long: once said, it stays
bool g_scope_lens_drawn = false;
bool g_lens_materials = false;
} // namespace

void ask(const Request& request)
{
	g_asked = request;
}

Request asked()
{
	return g_asked;
}

bool drawing()
{
	return g_drawing;
}

void set_drawing(bool on)
{
	g_drawing = on;
}

void set_renderer_draws_pass()
{
	g_renderer_draws = true;
}

bool renderer_draws_pass()
{
	return g_renderer_draws;
}

void set_scope_lens_drawn(bool drawn)
{
	g_scope_lens_drawn = drawn;
}

bool scope_lens_drawn()
{
	return g_scope_lens_drawn;
}

void set_lens_materials(bool on)
{
	g_lens_materials = on;
}

float material_fov(float device_fov)
{
	return material_fov(g_lens_materials, device_fov, g_asked.fov_deg);
}

bool frames_alternate(bool svp_active)
{
	return frames_alternate(svp_active, g_asked.wanted, g_renderer_draws);
}

bool second_view_frame(bool svp_active, u32 frame, u32 delay)
{
	return second_view_frame(g_drawing, svp_active, g_asked.wanted, g_renderer_draws, frame, delay);
}
} // namespace lens_view
} // namespace coop
