// Anomaly Coop — the ground of this process's AI map: the vertex under a point and the height of its plane, the probe the
// pure placement rules of xrCoop/coop_arrival.h take (arrival::Ground), a vertex's centre (arrival::Centre) and the size of
// the map's cell. Main thread; nothing is kept.
#pragma once

#include "xrCoop/coop_arrival.h"
#include "ai_space.h"
#include "level_graph.h"

namespace coop
{
namespace ground
{
// The vertex under (x, probe_y, z) as CLevelGraph::vertex_id finds it (the nearest at or below probe_y, else the nearest
// above) and its plane's height there. False: no AI map, the point is outside its box, or no vertex in that cell.
inline bool under(float x, float probe_y, float z, float& ground_y, u32& vertex)
{
	const CLevelGraph* lg = ai().get_level_graph();
	if (!lg)
		return false;
	const Fvector probe = {x, probe_y, z};
	if (!lg->valid_vertex_position(probe))
		return false;
	const u32 id = lg->vertex_id(probe);
	if (!lg->valid_vertex_id(id))
		return false;
	ground_y = lg->vertex_plane_y(id, x, z);
	vertex = id;
	return true;
}

// The centre of `vertex` on its plane (CLevelGraph::vertex_position), where a placement rule that takes a vertex stands a
// player. False: no AI map, or no such vertex on it.
inline bool centre(u32 vertex, arrival::Point& at)
{
	const CLevelGraph* lg = ai().get_level_graph();
	if (!lg || !lg->valid_vertex_id(vertex))
		return false;
	const Fvector c = lg->vertex_position(vertex);
	at = arrival::Point{c.x, c.y, c.z};
	return true;
}

// The side of this AI map's cell: the step from a vertex to the one next to it (arrival::floor_around). 0: no AI map.
inline float cell_size()
{
	const CLevelGraph* lg = ai().get_level_graph();
	return lg ? lg->header().cell_size() : 0.f;
}
} // namespace ground
} // namespace coop
