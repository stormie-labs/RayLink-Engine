#pragma once

namespace dx12
{
// Resolve the vertex stage once. A constant with the same name in another
// stage can have a different offset, size or buffer.
class GrassArray
{
	R_constant* constant;
	dx10ConstantBuffer* buffer = nullptr;

public:
	enum Layout { Vectors, InstanceRows };

	explicit GrassArray(R_constant* value, Layout layout = Vectors) : constant(value)
	{
		if (!value || !(value->destination & RC_dest_vertex) || value->type != RC_float)
			return;
		// Four consecutive instance rows can also be declared as row_major float4x4.
		if (value->vs.cls != RC_1x4 && !(layout == InstanceRows && value->vs.cls == RC_4x4))
			return;
		const u32 slot = (value->destination & RC_dest_vertex_cb_index_mask) >> RC_dest_vertex_cb_index_shift;
		if (slot >= CBackend::MaxCBuffers)
			return;
		buffer = RCache.m_aVertexConstants[slot]._get();
	}

	u32 Count() const
	{
		return buffer ? buffer->MemberSize(constant->vs.index) / sizeof(Fvector4) : 0;
	}

	void SetBanks(u32 stride, u32 active, const Fvector4* first, const Fvector4* second) const
	{
		if (buffer)
			buffer->SetVectorBanks(constant->vs, stride, active, first, second);
	}

	u32 BatchSize(u32 limit, const GrassArray& extra) const
	{
		const u32 extras = extra.Count();
		if (extras && extras < limit)
			limit = extras;
		const u32 instances = Count() / 4;
		return instances < limit ? instances : limit;
	}

	Fvector4* Map(u32 vectors) const
	{
		if (!buffer || vectors > u32(-1) / sizeof(Fvector4))
			return nullptr;
		return static_cast<Fvector4*>(buffer->AccessDirect(constant->vs, vectors * sizeof(Fvector4)));
	}
};

inline void SetGrassBenders(R_constant* current, R_constant* previous, int count,
	const Fvector4& player, const IGame_Persistent::grass_data& data)
{
	// The second bank starts at slot 16 even when only the player is active.
	constexpr int directions = 16;
	if (count <= 0 || count > directions)
		return;

	// Keep these writes scoped so unchanged values can share the existing
	// snapshot. Returning a writable pointer would disable that comparison.
	const GrassArray now(current);
	if (now.Count() >= u32(directions + count))
	{
		Fvector4 positions[directions], vectors[directions];
		positions[0] = player;
		vectors[0].set(0, -99, 0, 1);
		for (int i = 1; i < count; ++i)
		{
			positions[i].set(data.pos[i].x, data.pos[i].y, data.pos[i].z, data.radius_curr[i]);
			vectors[i].set(data.dir[i].x, data.dir[i].y, data.dir[i].z, data.str[i]);
		}
		now.SetBanks(directions, count, positions, vectors);
	}

	GrassArray(previous).SetBanks(directions, count, data.prev_pos, data.prev_dir);
}
}
